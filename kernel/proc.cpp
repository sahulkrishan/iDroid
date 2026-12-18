// SPDX-License-Identifier: GPL-3.0-or-later

#include "proc.h"

#include "battery.h"
#include "bluetooth.h"
#include "bluetooth_audio.h"
#include "bsd_aio.h"
#include "fileport.h"
#include "gpu.h"
#include "hostlink.h"
#include "identity.h"
#include "panel_clients.h"
#include "iokit.h"
#include "iosurface.h"
#include "torch.h"
#include "wifi.h"

#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <sched.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/sysinfo.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include "commpage.h"
#include "diskimage.h"
#include "cred.h"
#include "darwin.h"
#include "ipc.h"
#include "kevent.h"
#include "loader.h"
#include "log.h"
#include "maps_reader.h"
#include "path.h"
#include "sandbox.h"
#include "shm.h"
#include "signals.h"
#include "threads.h"
#include "vm.h"

namespace idroid {
extern char g_exe_path[1024];
}

namespace idroid::proc {
// A knote lives in its owner's private address space. Keep its last status
// in shared memory so collection in another process can precede delivery.
struct ExitWatch {
  ExitWatch* next;
  int32_t owner, target, status;
};
const char* g_guest_env[16];
bool g_guest_env_all[16];
int g_nguest_env = 0;
bool g_sileo_enabled = false;
bool g_tweaks_enabled = false;
const char* g_panel_env = nullptr;
namespace {

namespace d = idroid::darwin;
enum : uint32_t { kIdle, kStarting, kStarted };
std::atomic<uint32_t> g_reaper{kIdle};

pid_t fork_guest() {
  battery::before_fork();
  hostlink::battery_before_fork();
  hostlink::volume_before_fork();
  torch::before_fork();
  hostlink::torch_before_fork();
  wifi::before_fork();
  hostlink::wifi_before_fork();
  fileport::before_fork();
  trap::necp_before_fork();
  // IOSurface attach acquires its local lock before the GPU RAM lock.
  iosurface::before_fork();
  gpu::before_fork();
  vm::before_fork();
  trap::codesign_before_fork();
  trap::open_before_fork();
  kevent::before_fork();
  sandbox::before_fork();
  probes_before_fork();
  vm::share_before_fork();  // last: nothing fork_guest holds is taken under its lock
  pid_t child = ::fork();
  const int saved_errno = errno;
  vm::share_after_fork();
  probes_after_fork();
  sandbox::after_fork(child == 0);
  kevent::after_fork(child == 0);
  trap::open_after_fork(child == 0);
  trap::codesign_after_fork(child == 0);
  vm::after_fork();
  if (child == 0) {
    shm::reset_after_fork();
    bluetooth::audio::reset_after_fork();
    trap::reset_fd_slots_after_fork();
    path::fork_child();
    g_reaper.store(kIdle, std::memory_order_relaxed);
  }
  gpu::after_fork(child == 0);
  iosurface::after_fork(child == 0);
  trap::necp_after_fork();
  fileport::after_fork(child == 0);
  hostlink::wifi_after_fork(child == 0);
  wifi::after_fork(child == 0);
  hostlink::torch_after_fork(child == 0);
  torch::after_fork(child == 0);
  hostlink::volume_after_fork(child == 0);
  hostlink::battery_after_fork(child == 0);
  battery::after_fork(child == 0);
  errno = saved_errno;
  return child;
}

struct DyldInfo {
  uint64_t addr, size;
  bool finalized;
};

struct Proc {
  DyldInfo dyld;
  bool used;
  bool exited;
  bool cleanup_pending;  // collected, invisible to lookup, slot reserved until task_destroy returns
  bool suspended_spawn;  // distinguish image startup from setpgid-only publication
  bool auto_collect;              // adopted orphan or abandoned spawn, never a guest wait target
  bool readers_stopped;          // local kevent users can no longer read shared watches
  bool defer_release;            // teardown began before host death was confirmed
  bool exit_ready;               // on_exit can hand off to a surviving process
  bool exit_reported;             // on_exit ran; host death is confirmed separately by the parent
  int32_t pid;
  int32_t ppid;
  int parent_slot;  // verify ppid under the process lock in case the slot was reused
  std::atomic<uint32_t> child_events;  // only this parent's observer and waiters
  int32_t pgid;
  int32_t sid;
  int32_t host_pid;
  int32_t host_pgid;
  int32_t task;
  int32_t status;
  int32_t suspend_count;          // > 0: held before entering guest code
  std::atomic<uint32_t> suspend_seq;
  std::atomic<uint32_t> spawn_state;  // 0: loading, 1: dyld published, 2: failed/exited
  int32_t spawn_err;                  // Darwin errno when spawn_state == 2
  bool spawn_pending;                 // START_SUSPENDED parent exclusively owns slot/reap until commit
  uint32_t execs;                 // EVFILT_PROC: images entered (NOTE_EXEC)
  uint32_t forks;                 // children created (NOTE_FORK)
  char path[path::kMax];
  ExecImage image;                // the file the executable was mapped from (see proc.h)
  char comm[17];                  // the executable's name (p_comm, MAXCOMLEN), from its full path
  Cred cred;                      // inherited by spawned children
  uint32_t persona;               // kNoPersona, or the persona it was spawned into (inherited)
  int32_t asid;                   // audit session id (default 100000, inherited)
  bool task_gone;                 // its task (port space) has been destroyed
  bool sandboxed;                 // a sandbox profile was applied to it (inherited); see set_sandboxed
  bool sandbox_bypass;            // running executable has container-bypass entitlement (set at exec)
  bool tweak_injected;            // managed opt-in injector applied by ikernel
  uint8_t tweak_daemon;           // 1 + its entry in Table::tweak_daemons, where it was applied as to a
                                  // daemon a tweak names (by the name it was started under)
  uint32_t child_exited;          // nonzero when a child exited (for lock-free SIGCHLD autoreap)
  bool sigchld_posted;            // SIGCHLD for this child has been posted (once per child)
  uint32_t sig_posted[32];        // EVFILT_SIGNAL: signals posted to it, by number
  bool sig_watched;               // it has an EVFILT_SIGNAL watch (posts then wake it)
  shm::Lock container_lock;       // per-Proc process-shared lock guarding container[]
  char container[512];            // sandbox data container path, if containerized
  std::atomic<bool> has_container;
  char pending_container[512];    // issued to this pid, not inherited on fork or spawn
  char cwd[512];                  // process-wide virtual guest working directory (inherited)
  uint64_t coalition_id[2];       // resource (0) and jetsam (1) coalition ids (inherited)
  uint64_t start_abstime;         // mach_absolute_time when this process started
  int32_t task_role;              // task_role_t, TASK_UNSPECIFIED (0) until set
  uint64_t tcp_rx_bytes, tcp_tx_bytes, tcp_rx_packets, tcp_tx_packets;
  uint64_t udp_rx_bytes, udp_tx_bytes, udp_rx_packets, udp_tx_packets;
  struct rusage children_ru;      // RUSAGE_CHILDREN: the guest children its wait4 collected (kept
                                  // across exec, as XNU's p_cru; a new process starts with none)
};

constexpr int kMaxTweakDaemons = 64;
// A daemon that crashed this often with tweaks starts without them until the next boot.
constexpr uint32_t kTweakDaemonCrashes = 3;
constexpr int kStrays = 16;

struct Helper {
  Helper* next;
  int owner_slot;
  int32_t owner;
  pid_t host;
};

struct Table {
  Helper* helpers;
  bool subreaper;
  ExitWatch* watches;
  shm::Lock cleanup_lock;
  Transfers transfers;
  shm::Lock lock;
  std::atomic<uint32_t> events;  // bumped on every exec, fork and exit (EVFILT_PROC)
  void* slots[8];                // shared kernel objects other modules keep (by name below)
  int32_t next_pid;
  std::atomic<MemoryPressure> pressure;  // shared percentage and sample validity
  std::atomic<uint32_t> sb_tweak_crashes;  // consecutive startup crashes of tweak-injected SpringBoard
  std::atomic<int64_t> sb_last_exec_ns;    // steady_clock ns of last SpringBoard exec
  bool sb_culprit_exact;                   // true if sb_culprit came directly from a crash backtrace
  char sb_culprit[256];                    // culprit tweak .dylib name(s) recorded before safe mode
  // The daemons tweaks ask to be loaded into (load_tweak_daemons), each with the times it
  // crashed with them in this boot.
  uint32_t tweak_daemon_count;
  struct TweakDaemon {
    char name[48];  // the executable's name, as a tweak's filter gives it
    std::atomic<uint32_t> crashes;
  } tweak_daemons[kMaxTweakDaemons];
  Proc procs[kMaxProcs];  // a slot stays taken until the process is reaped
  // Host children of pid 1 with no slot: real children whose reservation pid 1 retired
  // after their parent died before publishing them. pid 1 collects each by exact pid and
  // frees the record only once collected.
  int32_t strays[kStrays];
};

static_assert(std::atomic<MemoryPressure>::is_always_lock_free);
static_assert(sizeof(std::atomic<MemoryPressure>) == sizeof(std::atomic<int32_t>));
Table* g;
int g_self = 0;  // slot (== task) of this process

Proc& self() { return g->procs[g_self]; }

// Where iOS has the apps that are installed, its own and others', each with its extensions.
constexpr char kAppsDir[] = "/var/containers/Bundle/Application/";

// Whether the Sandbox policy lets this process make another one (XNU asks it in fork1(), for
// fork() and for posix_spawn()). The profile of apps does not. They rely on it: many call fork()
// to see whether it fails, and a child that was made all the same cannot use the frameworks of its
// parent and ends on a fault. An app whose signature asks for no sandbox may.
bool may_fork() {
  if (!strstr(self().path, kAppsDir)) return true;
  char value[16];
  return trap::entitlement(self().path, "com.apple.private.security.no-sandbox", value, sizeof value);
}

// This process's host descriptor on its executable (ExecImage::fd), at a high number the
// guest does not use (as fileports keep theirs). A fork's child inherits it with the image.
int g_image_fd = -1;

// Called under the process lock. If the parent is gone, wake the subreaper
// so it can adopt the child even before the next periodic scan.
void wake_parent(const Proc& child) {
  Proc& parent = g->procs[child.parent_slot];
  Proc& owner = parent.used && parent.pid == child.ppid && !parent.exited ? parent : g->procs[0];
  shm::wake_all(&owner.child_events);
}

// Under the process lock, claim the task once. The IPC slot and the process
// table entry have independent lifetimes. Destroy the task after unlocking.
int take_task(Proc& p) {
  if (p.task_gone) return -1;
  p.task_gone = true;
  return p.task;
}

// Leave a durable record until both IPC and watch retirement complete.
// The initial process handles teardown while alive. Standalone programs
// can leave descendants behind when the initial process itself exits.
void retire(Proc& p) {
  p.cleanup_pending = true;
  p.used = false;
}

// Under the process lock. A detached process can drop its task before
// its kevent thread stops. Retain its watches and reserve the slot until
// both teardown and the last local reader have finished, in either order.
void release_slot(Proc& p) {
  if (!p.cleanup_pending || !p.task_gone || p.defer_release) return;
  p.used = false;
  for (auto** link = &g->watches; *link;) {
    ExitWatch* w = *link;
    if (w->owner == p.pid) {
      *link = w->next;
      shm::free(w);
      continue;
    }
    if (w->target == p.pid) w->status = p.status;
    link = &w->next;
  }
  p.cleanup_pending = false;
}

void finish_cleanup(int slot, int task, int32_t pid) {
  if (g_self != 0) {
    shm::Hold h(g->lock);
    Proc& initial = g->procs[0];
    if (!initial.exited && self().parent_slot == 0 && ::getppid() != initial.host_pid)
      initial.exited = true;  // reparented after an unreported host death
    if (!initial.exited) {
      shm::wake_all(&initial.child_events);
      return;
    }
  }
  // Serialize the handoff with in-flight cleanup and with other survivors.
  // Never acquire this lock with the process table locked.
  shm::Hold cleanup(g->cleanup_lock);
  {
    shm::Hold h(g->lock);
    const Proc& p = g->procs[slot];
    if (p.pid != pid || (p.task_gone && !p.cleanup_pending)) return;
  }
  ipc::task_destroy(task, pid);
  shm::Hold h(g->lock);
  Proc& p = g->procs[slot];
  if (p.pid != pid) return;
  p.task_gone = true;
  release_slot(p);
}

// Release a reservation when fork failed before there was a host child.
void discard_child(int pslot, int slot, int32_t pid) {
  {
    shm::Hold h(g->lock);
    Proc& p = g->procs[pslot];
    if (!p.used || p.pid != pid || p.host_pid != 0 || p.task != slot) return;
    p.exited = true;
    retire(p);
  }
  finish_cleanup(pslot, slot, pid);
  shm::wake_all(&self().child_events);
  shm::wake_all(&g->events);
}

// A new host child publishes itself in its reserved slot. pid 1 retires a reservation
// whose parent died before publishing a host child; a real child that arrives after that
// must not touch the retired (maybe reused) slot or its destroyed IPC task. Its parent
// died, so the subreaper (pid 1's host process) is now its parent: record the host pid
// for pid 1 to collect by exact pid, then exit.
void claim_reservation_or_exit(int pslot, int32_t pid) {
  const pid_t me = getpid();
  for (;;) {
    const uint32_t seq = g->events.load(std::memory_order_acquire);
    int done = 0;  // 1: recorded; 2: not pid 1's child, nothing here can collect it
    {
      shm::Hold h(g->lock);
      Proc& p = g->procs[pslot];
      if (p.used && p.pid == pid && !p.exited) {
        p.host_pid = me;
        return;
      }
      if (::getppid() != g->procs[0].host_pid) {
        done = 2;
      } else {
        for (int32_t& s : g->strays)
          if (!s) { s = me; done = 1; break; }
      }
    }
    if (done == 1) shm::wake_all(&g->procs[0].child_events);
    if (done) _exit(127);
    // Every record is in use. pid 1 frees one only after collecting that child, then bumps
    // events: wait for it rather than exit unrecorded.
    shm::wait(&g->events, seq, 50LL * 1000 * 1000);
  }
}

// p_comm as XNU sets it at exec: the last component of the full path, before `path` may
// cut it off.
void set_comm(Proc& p, const char* full_path) {
  const char* base = strrchr(full_path, '/');
  snprintf(p.comm, sizeof p.comm, "%s", base ? base + 1 : full_path);
}

Proc* by_pid(int32_t pid) {
  for (auto& p : g->procs)
    if (p.used && p.pid == pid) return &p;
  return nullptr;
}

// posix_spawn's persona attributes (_posix_spawn_persona_info: id, flags, uid, gid): the
// process enters the persona, with the ids the flags name (POSIX_SPAWN_PERSONA_UID/GID).
void adopt_persona(Proc& p, const uint32_t* info) {
  p.persona = info[0];
  if (info[1] & 0x10000) p.cred.ruid = p.cred.euid = p.cred.svuid = info[2];
  if (info[1] & 0x20000) p.cred.rgid = p.cred.egid = p.cred.svgid = info[3];
}

Proc* by_host_pid(int32_t hp) {
  for (auto& p : g->procs)
    if (p.used && p.host_pid == hp) return &p;
  return nullptr;
}

// Copies a NULL-terminated guest string array into the host heap.
// True when --only names this program (or is not given).
bool only_matches(const char* gpath) {
  if (!g_log_only[0]) return true;
  const char* base = strrchr(gpath, '/');
  base = base ? base + 1 : gpath;
  size_t n = strlen(base);
  for (const char* p = g_log_only; *p;) {
    const char* e = strchr(p, ',');
    size_t len = e ? static_cast<size_t>(e - p) : strlen(p);
    if (len == n && strncmp(p, base, n) == 0) return true;
    p += len + (e ? 1 : 0);
  }
  return false;
}

// The strings added to a program's environment, into `out` (room for 18): the --system-env
// ones, the --guest-env ones unless --only names other programs (some daemons do not survive
// a changed environment), and the panel's, which every program gets. Returns how many.
int guest_env(const char* gpath, const char** out) {
  int n = 0;
  const bool traced = only_matches(gpath);
  for (int i = 0; i < g_nguest_env; ++i) {
    if (!g_guest_env_all[i] && !traced) continue;
    // A later one of the same name that this program gets replaces this one (ikernel.args,
    // which follows the app's options, overrides them): a guest's getenv finds the first.
    const char* eq = strchr(g_guest_env[i], '=');
    size_t len = eq ? static_cast<size_t>(eq - g_guest_env[i]) + 1 : strlen(g_guest_env[i]) + 1;
    bool replaced = false;
    for (int j = i + 1; j < g_nguest_env && !replaced; ++j)
      replaced = (g_guest_env_all[j] || traced) && strncmp(g_guest_env[i], g_guest_env[j], len) == 0;
    if (!replaced) out[n++] = g_guest_env[i];
  }
  if (g_panel_env) out[n++] = g_panel_env;
  if (bluetooth::socket_path && bluetooth::daemon(gpath)) {
    out[n++] = bluetooth::kTransport;
    return n;
  }
  // The Maps widget can request a snapshot before loading Metal. Load its MapKit
  // adapter at exec, only where installed and without replacing a developer's override.
  if (identity::phone() &&
      std::string_view(gpath).ends_with("/Maps.app/PlugIns/GeneralMapsWidget.appex/GeneralMapsWidget")) {
    for (int i = 0; i < n; ++i)
      if (std::string_view(out[i]).starts_with("DYLD_INSERT_LIBRARIES=")) return n;
    char host[path::kMax];
    if (path::resolve("/usr/libexec/idroid-map-snapshot.dylib", true, host) == 0 && access(host, R_OK) == 0)
      out[n++] = "DYLD_INSERT_LIBRARIES=/usr/libexec/idroid-map-snapshot.dylib";
  }
  // Leave explicit developer overrides alone, including those used for tracing.
  if (identity::phone() && panel::motion_client(gpath)) {
    for (int i = 0; i < n; ++i)
      if (std::string_view(out[i]).starts_with("DYLD_INSERT_LIBRARIES=")) return n;
    char host[path::kMax];
    if (path::resolve("/usr/libexec/idroid-sensors.dylib", true, host) == 0 && access(host, R_OK) == 0)
      out[n++] = "DYLD_INSERT_LIBRARIES=/usr/libexec/idroid-sensors.dylib";
  }
  return n;
}

// `extra`: strings appended to the copy (--guest-env, for every program's environment).
char** copy_strings(uint64_t arr, const char* const* extra = nullptr, int nextra = 0) {
  const uint64_t* v = reinterpret_cast<const uint64_t*>(arr);
  size_t n = 0;
  while (v && v[n]) ++n;
  char** r = static_cast<char**>(calloc(n + nextra + 1, sizeof(char*)));
  for (size_t i = 0; i < n; ++i) r[i] = strdup(reinterpret_cast<const char*>(v[i]));
  for (int i = 0; i < nextra; ++i) r[n + i] = strdup(extra[i]);
  return r;
}

const int kSigMap[][2] = {  // Darwin, Linux (those that differ)
    {7, 0} /*SIGEMT*/, {10, SIGBUS}, {12, SIGSYS}, {16, SIGURG}, {17, SIGSTOP}, {18, SIGTSTP},
    {19, SIGCONT}, {20, SIGCHLD}, {23, SIGIO}, {29, 0} /*SIGINFO*/, {30, SIGUSR1}, {31, SIGUSR2},
    {21, SIGTTIN}, {22, SIGTTOU}, {24, SIGXCPU}, {25, SIGXFSZ}, {26, SIGVTALRM}, {27, SIGPROF},
    {28, SIGWINCH}};

int wait_status_to_darwin(int st) {
  if (WIFSIGNALED(st)) return (st & ~0x7f) | (linux_signal_to_darwin(WTERMSIG(st)) & 0x7f);
  if (WIFSTOPPED(st)) return (linux_signal_to_darwin(WSTOPSIG(st)) << 8) | 0x7f;
  return st;
}

}  // namespace

int darwin_signal_to_linux(int sig) {
  for (auto& m : kSigMap)
    if (m[0] == sig) return m[1];
  return sig;
}

int linux_signal_to_darwin(int sig) {
  for (auto& m : kSigMap)
    if (m[1] == sig && m[1]) return m[0];
  return sig;
}

namespace {
const char* const kSlotNames[8] = {"personas", "audit", "loopback"};
}

void* shared_slot(const char* name, size_t size) {
  for (int i = 0; i < 8; ++i)
    if (kSlotNames[i] && strcmp(kSlotNames[i], name) == 0) {
      // Made by the first process (before any fork), so every process has the same pointer.
      if (!g->slots[i]) g->slots[i] = shm::alloc(size);
      return g->slots[i];
    }
  return nullptr;
}

// The daemons tweaks are loaded into, besides SpringBoard and the apps: those a tweak's
// filter names by executable. fwprep lists them before the boot (tools/fwprep/pkgjobs.go),
// one name a line; a tweak installed later reaches a daemon at the next boot.
void load_tweak_daemons() {
  if (!g || !g_tweaks_enabled) return;
  char hp[path::kMax];
  if (path::resolve("/System/Library/Caches/idroid/tweak-daemons", true, hp) != 0) return;
  int fd = open(hp, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return;
  char buf[kMaxTweakDaemons * 48];
  ssize_t n = read(fd, buf, sizeof buf - 1);
  close(fd);
  if (n <= 0) return;
  buf[n] = 0;
  for (char* line = buf; line && *line && g->tweak_daemon_count < kMaxTweakDaemons;) {
    char* nl = strchr(line, '\n');
    if (nl) *nl = 0;
    // Never launchd, which every process hangs on, nor iDroid's own daemons.
    if (*line && !strchr(line, '/') && strlen(line) < sizeof g->tweak_daemons[0].name &&
        strcmp(line, "launchd") != 0 && strncmp(line, "idroid-", 7) != 0) {
      snprintf(g->tweak_daemons[g->tweak_daemon_count++].name, sizeof g->tweak_daemons[0].name, "%s", line);
      logf("ikernel: tweaks may be loaded into %s", line);
    }
    line = nl ? nl + 1 : nullptr;
  }
}

// The entry, counted from 1, of the daemon a program is started as, if tweaks ask for it
// (0: they do not).
uint8_t tweak_daemon(const char* gpath) {
  if (!g || !g->tweak_daemon_count) return 0;
  const char* base = strrchr(gpath, '/');
  base = base ? base + 1 : gpath;
  for (uint32_t i = 0; i < g->tweak_daemon_count; ++i)
    if (strcmp(g->tweak_daemons[i].name, base) == 0) return static_cast<uint8_t>(i + 1);
  return 0;
}

void init_first(int32_t pid) {
  // Keep orphaned host children in this guest system, so its first process can reap
  // them and release their tasks even when their original parent has already exited.
  g = shm::make<Table>();
  g->subreaper = prctl(PR_SET_CHILD_SUBREAPER, 1) == 0;
  if (!g->subreaper)
    logf("ikernel: child subreaper unavailable: %s", strerror(errno));
  g->next_pid = pid + 1;
  g->pressure.store({80, false});  // until the first pressure sample
  shared_slot("personas", 32 * 1024);
  shared_slot("audit", 16 * 1024);
  shared_slot("loopback", sizeof(shm::Lock));
  Proc& p = g->procs[0];
  p.used = true;
  p.pid = pid;
  p.ppid = 0;
  p.pgid = pid;
  p.sid = pid;
  p.host_pid = getpid();
  p.host_pgid = static_cast<int32_t>(getpgrp());
  p.task = 0;
  p.persona = kNoPersona;
  p.asid = 100000;
  snprintf(p.cwd, sizeof p.cwd, "/");
  p.coalition_id[0] = 1;
  p.coalition_id[1] = 2;
  p.start_abstime = commpage::absolute_time();
  g_self = 0;
}

int32_t self_pid() { return self().pid; }

void post_signal(int32_t pid, int dsig) {
  if (!g || dsig < 1 || dsig >= 32) return;
  bool posted = false;
  {
    shm::Hold h(g->lock);
    Proc* p = by_pid(pid);
    if (p && p->sig_watched) {
      p->sig_posted[dsig]++;
      posted = true;
    }
  }
  if (posted) shm::wake_all(&g->events);  // its watcher consumes the count under the kevent lock
}

uint32_t signal_posts(int32_t pid, int dsig) {
  if (!g || dsig < 1 || dsig >= 32) return 0;
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  return p ? p->sig_posted[dsig] : 0;
}

void set_signal_watched(bool on) {
  if (!g) return;
  shm::Hold h(g->lock);
  self().sig_watched = on;
}

// Sets this process's signal watch and returns its count of `dsig` posts so far, under one
// lock: reading the count and setting the watch apart would drop a post that lands between
// them, before the watch exists.
uint32_t watch_signal(int32_t dsig) {
  if (!g || dsig < 1 || dsig >= 32) return 0;
  shm::Hold h(g->lock);
  self().sig_watched = true;
  return self().sig_posted[dsig];
}

Transfers& transfers() { return g->transfers; }

std::atomic<uint32_t>* events_word() { return g ? &g->events : nullptr; }

// Called with the process lock held.
static void remove_helper(Helper** link) {
  Helper* h = *link;
  *link = h->next;
  shm::free(h);
}

int clone_helper(int (*fn)(void*), void* stack, int flags, void* arg) {
  if (!g || !g->subreaper || g_self == 0) return clone(fn, stack, flags, arg);
  Helper* h = shm::make<Helper>();
  {
    shm::Hold lock(g->lock);
    *h = {g->helpers, g_self, self().pid, 0};
    g->helpers = h;
  }
  // Publish before either side returns from clone. Never hold the process
  // lock across CLONE_VFORK or the operation the helper performs.
  int pid = clone(fn, stack, flags | CLONE_PARENT_SETTID, arg, &h->host);
  if (pid < 0) {
    int error = errno;
    {
      shm::Hold lock(g->lock);
      for (auto** link = &g->helpers; *link; link = &(*link)->next)
        if (*link == h) { remove_helper(link); break; }
    }
    errno = error;
  }
  return pid;
}

int wait_helper(int pid, int* status, bool nohang) {
  if (!g || !g->subreaper || g_self == 0)
    return waitpid(pid, status, __WCLONE | (nohang ? WNOHANG : 0));
  if (!nohang) {
    siginfo_t info{};
    if (waitid(P_PID, pid, &info, __WCLONE | WEXITED | WNOWAIT)) return -1;
  }
  // Consume and unlink together so an adopted helper cannot be mistaken
  // for an unrelated guest that later reuses its host PID.
  shm::Hold lock(g->lock);
  int result = waitpid(pid, status, __WCLONE | WNOHANG);
  if (result == pid || (result < 0 && errno == ECHILD)) {
    for (auto** link = &g->helpers; *link; link = &(*link)->next)
      if ((*link)->owner == self().pid && (*link)->host == pid) { remove_helper(link); break; }
  }
  return result;
}

void unwatch_exit(ExitWatch* watch) {
  shm::Hold h(g->lock);
  for (auto** link = &g->watches; *link; link = &(*link)->next) {
    if (*link != watch || (*link)->owner != self().pid) continue;
    *link = watch->next;
    shm::free(watch);
    return;
  }
}

bool event_state(int32_t pid, uint32_t* execs, uint32_t* forks, bool* exited, int32_t* status,
                 ExitWatch** watch) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (!p) {
    if (watch && *watch) {
      *status = (*watch)->status;
      // The watch snapshot and the slot are handed over under this lock.
      for (const auto& retired : g->procs)
        if (retired.cleanup_pending && retired.pid == pid) { *status = retired.status; break; }
    }
    return false;
  }
  if (watch && !*watch) {
    *watch = shm::make<ExitWatch>();
    **watch = {g->watches, self().pid, pid, p->status};
    g->watches = *watch;
  }
  *execs = p->execs;
  *forks = p->forks;
  *exited = p->exited;
  *status = p->status;
  return true;
}

int task_of_pid(int32_t pid) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  return p && !p->exited ? p->task : -1;
}

void record_exec_image(const char* gpath, char* canonical_out, size_t canonical_cap) {
  ExecImage img = {};
  img.host_pid = getpid();
  img.fd = -1;
  char hp[path::kMax], canonical[path::kMax];
  const bool resolved = path::resolve(gpath, true, hp, canonical) == 0;
  // Match XNU's vn_getpath(p_textvp) so PROC_PIDPATHINFO and dyld executable_path agree
  // (e.g. both report /private/var/... instead of /var/...).
  const char* stored = resolved ? canonical : gpath;
  int fd = resolved ? open(hp, O_RDONLY | O_CLOEXEC) : -1;
  struct stat st;
  if (fd >= 0 && fstat(fd, &st) == 0) {
    img.dev = st.st_dev;
    img.ino = st.st_ino;
    img.size = static_cast<uint64_t>(st.st_size);
    img.mtime_ns = static_cast<int64_t>(st.st_mtim.tv_sec) * 1000000000 + st.st_mtim.tv_nsec;
    img.fd = fcntl(fd, F_DUPFD_CLOEXEC, fileport::kPrivate);
  }
  if (fd >= 0) close(fd);
  if (g_image_fd >= 0) close(g_image_fd);
  g_image_fd = img.fd;
  {
    shm::Hold h(g->lock);
    snprintf(self().path, sizeof self().path, "%s", stored);
    set_comm(self(), stored);
    self().image = img;
  }
  if (canonical_out && canonical_cap) snprintf(canonical_out, canonical_cap, "%s", stored);
}

namespace {
constexpr size_t kShebangRead = 512;

// XNU shell image activation: read the first line of the script at guest_path
// and split it on spaces and tabs. A '#' or newline ends the line; without
// either within the bounded read it is not a shell image. The first word is
// the interpreter and the rest are its arguments. XNU permits one such
// interpreter activation, not recursive ones.
bool read_shebang(const char* guest_path, std::vector<std::string>* words) {
  char host[path::kMax];
  if (path::resolve(guest_path, true, host)) return false;
  int fd = open(host, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  char buf[kShebangRead];
  ssize_t n = pread(fd, buf, sizeof buf, 0);
  close(fd);
  if (n < 3 || buf[0] != '#' || buf[1] != '!') return false;

  ssize_t line_end = 2;
  while (line_end < n && buf[line_end] != '\n' && buf[line_end] != '#') ++line_end;
  if (line_end == n) return false;
  ssize_t p = 2;
  while (p < line_end) {
    while (p < line_end && (buf[p] == ' ' || buf[p] == '\t')) ++p;
    if (p >= line_end) break;
    ssize_t q = p;
    while (q < line_end && buf[q] != ' ' && buf[q] != '\t') ++q;
    words->emplace_back(buf + p, q - p);
    p = q;
  }
  return !words->empty();
}
}  // namespace

static void publish_dyld(const loader::Image& dyld, bool notify_exec) {
  // Single publication point: make standalone dyld's __all_image_info (and NOTE_EXEC for
  // execve/SETEXEC) visible before waking a START_SUSPENDED parent or entering guest code.
  {
    shm::Hold h(g->lock);
    self().dyld = {dyld.all_image_info_addr, dyld.all_image_info_size, false};
    if (notify_exec) self().execs++;
    self().spawn_state.store(1, std::memory_order_release);
  }
  if (notify_exec) shm::wake_all(&g->events);
  shm::futex_wake_all(&self().spawn_state);
}

// Replaces this process's guest image with `path_in` and enters dyld. When `notify_exec` is
// true (execve / POSIX_SPAWN_SETEXEC), NOTE_EXEC is published atomically with the new dyld
// info so observers never see stale pre-exec or cleared state.
[[noreturn]] void exec_image_impl(const char* path_in, const char* invoked_path, const char* const* argv_in,
                                  const char* const* envp_in, bool notify_exec) {
  // Copy everything that may live in the old image first.
  char path_buf[path::kMax];
  snprintf(path_buf, sizeof path_buf, "%s", path_in);
  char invoked_buf[path::kMax];
  snprintf(invoked_buf, sizeof invoked_buf, "%s", invoked_path);
  int argc = 0, nenv = 0;
  while (argv_in && argv_in[argc]) ++argc;
  while (envp_in && envp_in[nenv]) ++nenv;
  char** argv = static_cast<char**>(calloc(argc + 1, sizeof(char*)));
  char** envp = static_cast<char**>(calloc(nenv + 1, sizeof(char*)));
  for (int i = 0; i < argc; ++i) argv[i] = strdup(argv_in[i]);
  for (int i = 0; i < nenv; ++i) envp[i] = strdup(envp_in[i]);
  diskimage::ExecRequest request;
  const bool hdiutil = diskimage::plan_exec(path_buf, argv, request);
  if (hdiutil) snprintf(path_buf, sizeof path_buf, "/bin/sh");

  // XNU shell image activation: replace a script with its interpreter, passing
  // all interpreter arguments, the script path, then the original arguments.
  // XNU allows one activation; the interpreter itself must be a Mach-O image.
  // An opt-in Sileo injection may resolve a missing rootless interpreter under
  // /var/jb for package maintainer and CLI scripts written against /bin/sh,
  // /bin/bash and /usr/bin/env.
  std::vector<std::string> shebang;
  if (read_shebang(path_buf, &shebang)) {
    std::string interpreter = shebang[0];
    char host[path::kMax];
    int resolve_error = path::resolve(interpreter.c_str(), true, host);
    int exec_error = resolve_error == 0 && access(host, X_OK) != 0 ? errno : 0;
    if ((resolve_error != 0 || exec_error != 0) && g_sileo_enabled) {
      const char* fallback = nullptr;
      if (interpreter == "/bin/sh") fallback = "/var/jb/bin/sh";
      else if (interpreter == "/bin/bash") fallback = "/var/jb/bin/bash";
      else if (interpreter == "/usr/bin/env") fallback = "/var/jb/usr/bin/env";
      if (fallback) {
        char fallback_host[path::kMax];
        if (path::resolve(fallback, true, fallback_host) == 0 &&
            access(fallback_host, X_OK) == 0) {
          interpreter = fallback;
          shebang[0] = fallback;
          resolve_error = 0;
          exec_error = 0;
        }
      }
    }
    if (resolve_error != 0 || exec_error != 0) {
      logf("ikernel: cannot execute script interpreter %s: %s\n", interpreter.c_str(),
           resolve_error ? "cannot resolve" : strerror(exec_error));
      on_exit(127 << 8);
      _exit(127);
    }
    ILOG(kLoad, "shebang %s -> %s", path_buf, interpreter.c_str());
    const int new_argc = static_cast<int>(shebang.size()) + 1 + (argc > 1 ? argc - 1 : 0);
    char** next = static_cast<char**>(calloc(new_argc + 1, sizeof(char*)));
    int n = 0;
    for (const std::string& word : shebang) next[n++] = strdup(word.c_str());
    next[n++] = strdup(invoked_buf);
    for (int i = 1; i < argc; ++i) next[n++] = argv[i];
    if (argc > 0) free(argv[0]);
    free(argv);
    argv = next;
    argc = new_argc;
    snprintf(path_buf, sizeof path_buf, "%s", interpreter.c_str());
  }

  ipc::set_reclaim_buffer(0, 0);
  char resolved[path::kMax];
  record_exec_image(path_buf, resolved, sizeof resolved);
  snprintf(g_exe_path, 1024, "%s", resolved);
  // Opt-in rootless ElleKit / TweakInject injection into SpringBoard, UIKit apps and the
  // daemons tweaks name (load_tweak_daemons). Disabled by default. Both --sileo and --tweaks must be enabled; a guest process
  // setting DYLD_INSERT_LIBRARIES itself does not activate managed injection.
  {
    self().tweak_injected = false;
    self().tweak_daemon = 0;
    bool safe_mode_env = false;
    int insert_idx = -1;
    for (int i = 0; i < nenv; ++i) {
      if (strncmp(envp[i], "DYLD_INSERT_LIBRARIES=", 22) == 0) {
        insert_idx = i;
      } else if (strcmp(envp[i], "_SafeMode=1") == 0 || strcmp(envp[i], "_MSSafeMode=1") == 0) {
        safe_mode_env = true;
      }
    }

    auto is_tweak_target = [](const char* p) -> bool {
      if (strcmp(p, "/System/Library/CoreServices/SpringBoard.app/SpringBoard") == 0) return true;
      if (!strstr(p, ".app/")) return false;
      return strncmp(p, "/Applications/", 14) == 0 ||
             strncmp(p, "/System/Applications/", 21) == 0 ||
             strncmp(p, "/var/containers/Bundle/Application/", 35) == 0 ||
             strncmp(p, "/private/var/containers/Bundle/Application/", 43) == 0 ||
             strncmp(p, "/var/jb/Applications/", 21) == 0 ||
             strncmp(p, "/private/var/jb/Applications/", 29) == 0;
    };
    auto host_exists = [](const char* gpath) -> bool {
      char hp[path::kMax];
      return path::resolve(gpath, true, hp) == 0 && access(hp, R_OK) == 0;
    };
    auto dir_has_dylib = [](const char* gdir) -> bool {
      char hp[path::kMax];
      if (path::resolve(gdir, true, hp) != 0) return false;
      DIR* dir = opendir(hp);
      if (!dir) return false;
      bool found = false;
      while (dirent* e = readdir(dir)) {
        size_t l = strlen(e->d_name);
        if (l > 6 && strcmp(e->d_name + l - 6, ".dylib") == 0) {
          found = true;
          break;
        }
      }
      closedir(dir);
      return found;
    };

    const bool tweaks_opt_in = g_tweaks_enabled && g_sileo_enabled;
    const bool is_springboard =
        strcmp(path_buf, "/System/Library/CoreServices/SpringBoard.app/SpringBoard") == 0;
    const bool safe_mode_active =
        tweaks_opt_in && g && g->sb_tweak_crashes.load(std::memory_order_acquire) >= 2;
    if (tweaks_opt_in && is_springboard && g) {
      const int64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 std::chrono::steady_clock::now().time_since_epoch())
                                 .count();
      g->sb_last_exec_ns.store(now_ns, std::memory_order_release);
      uint32_t crashes = g->sb_tweak_crashes.load(std::memory_order_acquire);
      if (crashes >= 2) {
        char culprit[256] = {};
        bool exact = false;
        {
          shm::Hold h(g->lock);
          snprintf(culprit, sizeof culprit, "%s", g->sb_culprit);
          exact = g->sb_culprit_exact;
        }
        logf("ikernel: SpringBoard crashed %u times with tweaks (culprit: %s); booting SpringBoard in safe mode",
             crashes, culprit[0] ? culprit : "unknown");
        char dir_hp[path::kMax], part_hp[path::kMax], final_hp[path::kMax];
        if (path::resolve("/private/var/idroid", true, dir_hp) == 0) mkdir(dir_hp, 0755);
        if (path::resolve("/private/var/idroid/safe-mode.txt.part", false, part_hp) == 0 &&
            path::resolve("/private/var/idroid/safe-mode.txt", false, final_hp) == 0) {
          int sfd = open(part_hp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
          if (sfd >= 0) {
            char msg[384];
            int n = snprintf(msg, sizeof msg, "crashes=%u\nexact=%d\nculprit=%s\n",
                             crashes, exact ? 1 : 0, culprit[0] ? culprit : "unknown");
            if (n > 0) (void)write(sfd, msg, static_cast<size_t>(n));
            close(sfd);
            rename(part_hp, final_hp);
          }
        }
      }
    }

    // A daemon a tweak's filter names, unless it has kept crashing with tweaks in this boot.
    const uint8_t daemon = tweaks_opt_in && self().pid != 1 ? tweak_daemon(path_buf) : 0;
    const bool daemon_target =
        daemon && g->tweak_daemons[daemon - 1].crashes.load(std::memory_order_acquire) < kTweakDaemonCrashes;
    if (tweaks_opt_in && !safe_mode_env && !safe_mode_active && (is_tweak_target(path_buf) || daemon_target) &&
        !host_exists("/var/mobile/.eksafemode") &&
        !host_exists("/var/jb/var/mobile/.eksafemode") &&
        !host_exists("/var/jb/usr/lib/ellekit/.safemode")) {
      const char* injector = nullptr;
      if (host_exists("/var/jb/usr/lib/TweakInject.dylib"))
        injector = "/var/jb/usr/lib/TweakInject.dylib";
      else if (host_exists("/var/jb/usr/lib/ellekit/libinjector.dylib"))
        injector = "/var/jb/usr/lib/ellekit/libinjector.dylib";
      if (injector && (dir_has_dylib("/var/jb/usr/lib/TweakInject") ||
                       dir_has_dylib("/var/jb/Library/MobileSubstrate/DynamicLibraries"))) {
        bool injected = false;
        if (insert_idx >= 0) {
          if (strstr(envp[insert_idx] + 22, injector) != nullptr) {
            injected = true;
          } else {
            size_t need = strlen(envp[insert_idx]) + 1 + strlen(injector) + 1;
            char* updated = static_cast<char*>(malloc(need));
            if (updated) {
              snprintf(updated, need, "%s:%s", envp[insert_idx], injector);
              free(envp[insert_idx]);
              envp[insert_idx] = updated;
              injected = true;
            }
          }
        } else {
          char** new_envp = static_cast<char**>(realloc(envp, static_cast<size_t>(nenv + 2) * sizeof(char*)));
          if (new_envp) {
            envp = new_envp;
            size_t need = 22 + strlen(injector) + 1;
            char* entry = static_cast<char*>(malloc(need));
            if (entry) {
              snprintf(entry, need, "DYLD_INSERT_LIBRARIES=%s", injector);
              envp[nenv++] = entry;
              envp[nenv] = nullptr;
              injected = true;
            }
          }
        }
        if (injected) {
          self().tweak_injected = true;
          // Its crashes count for the name it was found under, which a link's target does not have.
          if (daemon_target) self().tweak_daemon = daemon;
        }
      }
    }
  }
  {
    // The host thread name shows the guest program in ps/top (15 characters).
    const char* base = strrchr(resolved, '/');
    prctl(PR_SET_NAME, base ? base + 1 : resolved, 0, 0, 0);
    log_program(base ? base + 1 : resolved);
    ipc::set_task_comm(ipc::current_task(), base ? base + 1 : resolved);
  }

  trap::end_open_exec();
  ILOG(kLoad, "exec %s: fd0 %s", resolved, fcntl(0, F_GETFD) >= 0 ? "open" : "closed");
  bsd_aio::reset();
  iosurface::reset();
  gpu::reset();
  loader::reset_and_map_shared_cache(loader::shared_cache_dir());
  commpage::install();
  loader::Image exe;
  if (int e = loader::map_executable(resolved, &exe)) {
    logf("ikernel: cannot load %s: errno %d", resolved, e);
    {
      shm::Hold h(g->lock);
      self().spawn_err = e;
    }
    self().spawn_state.store(2, std::memory_order_release);
    shm::futex_wake_all(&self().spawn_state);
    on_exit(127 << 8);
    _exit(127);
  }
  {
    char host_path[path::kMax], canonical_path[path::kMax];
    if (path::resolve(resolved, true, host_path, canonical_path) == 0) {
      struct stat st;
      if (stat(host_path, &st) == 0) {
        idroid::darwin::apply_guest_mode(st, host_path, -1, true, true, true);
        const uint32_t mode = static_cast<uint32_t>(st.st_mode);
        Cred& cr = self().cred;
        cred::Ids uid{cr.ruid, cr.euid, cr.svuid};
        cred::Ids gid{cr.rgid, cr.egid, cr.svgid};
        // The disk images' notifyutil (diskimage.h): as if setuid root.
        const bool root_exec = diskimage::root_exec(resolved, argv);
        const bool setuid_exec = (mode & S_ISUID) != 0 || root_exec;
        const bool setgid_exec = (mode & S_ISGID) != 0;
        cred::exec_setid(uid, root_exec ? 0 : st.st_uid, setuid_exec);
        cred::exec_setid(gid, st.st_gid, setgid_exec);
        cr.ruid = uid.real;
        cr.euid = uid.eff;
        cr.svuid = uid.saved;
        cr.rgid = gid.real;
        cr.egid = gid.eff;
        cr.svgid = gid.saved;
        cr.sugid = cr.sugid || setuid_exec || setgid_exec;
      }
    }
  }
  // The Sandbox policy puts a program into a sandbox as it is entered when its signature
  // names a profile, or when it is an app (those run in containers; see may_fork). "temporary-sandbox"
  // is the profile of daemons that have none of their own yet: it restricts nothing, and
  // such a process does not count as sandboxed (LaunchServices lets it map its database).
  static const char* const kProfileKeys[] = {"com.apple.private.sandbox.profile:embedded",
                                             "com.apple.private.sandbox.profile", "seatbelt-profiles"};
  bool profile = strstr(resolved, kAppsDir) != nullptr;
  char value[128];
  for (const char* key : kProfileKeys)
    if (trap::entitlement(resolved, key, value, sizeof value) && strcmp(value, "temporary-sandbox")) profile = true;
  if (trap::entitlement(resolved, "com.apple.private.security.container-required", value, sizeof value)) profile = true;
  if (profile) set_sandboxed();
  sandbox::on_exec(resolved);
  probes_enable(only_matches(resolved));
  ThreadHost* th = current_thread();
  if (!th) th = thread_prepare();
  th->host_tid = static_cast<int32_t>(gettid());
  if (th->thread_port && ipc::kobject_of(th->thread_port) == mig::Kobj::kThread) {
    ipc::kobject_destroy(th->thread_port);
    ipc::port_deallocate(th->thread_port);
  }
  th->thread_port = ipc::kobject_port(mig::Kobj::kThread, 0);
  th->reply_port = 0;
  th->tsd = 0;  // Match the new image's initial x18 until dyld sets its thread pointer.
  // An execve's call does not return to the old image: the thread is in no call.
  th->in_call = nullptr;
  th->call_state = 0;
  th->suspend_count = 0;
  th->stopped = 0;
  guest_signals_on_exec(th);
  // The port's stable key from the start: thread_terminate finds a thread by it.
  th->thread_port_key = ipc::kobject_key(th->thread_port, mig::Kobj::kThread);

  uint64_t lo, hi;
  auto stack = [&] { return loader::build_stack(exe, resolved, argc, argv, envp, &lo, &hi, th->thread_port); };
  uint64_t sp = hdiutil ? 0 : stack();
  loader::Image dyld;
  if (int e = loader::map_dylinker("/usr/lib/dyld", &dyld)) {
    {
      shm::Hold h(g->lock);
      self().spawn_err = e;
    }
    self().spawn_state.store(2, std::memory_order_release);
    shm::futex_wake_all(&self().spawn_state);
    fatal("cannot load dyld: errno %d", e);
  }
  publish_dyld(dyld, notify_exec);

  // posix_spawn with START_SUSPENDED: hold until task_resume/pid_resume.
  while (true) {
    uint32_t seq = self().suspend_seq.load();
    if (__atomic_load_n(&self().suspend_count, __ATOMIC_ACQUIRE) <= 0) break;
    shm::wait(&self().suspend_seq, seq, -1);
  }

  // hdiutil's output supplies the shell arguments. Neither the spawn deadline nor
  // the suspended interval should include extracting or ejecting an image.
  if (hdiutil) {
    char** reply = diskimage::run_exec(request);
    for (int i = 0; i < argc; ++i) free(argv[i]);
    free(argv);
    argv = reply;
    for (argc = 0; argv[argc]; ++argc) {}
    sp = stack();
  }

  ILOG(kLoad, "exec %s: dyld %#llx sp %#llx", resolved, (unsigned long long)dyld.entry,
       (unsigned long long)sp);
  threads::GuestRegs r{};
  r.pc = dyld.entry;
  r.sp = sp;
  idroid_enter_guest_regs(&r.x[0]);
}

void exec_image(const char* path_in, const char* invoked_path, const char* const* argv_in, const char* const* envp_in) {
  exec_image_impl(path_in, invoked_path, argv_in, envp_in, false);
}

// The host thread that ends this process, 0 while it lives. What on_exit() takes apart, the other
// threads still use until the host has ended them: a wait of theirs would return that its semaphore
// is gone, and libdispatch ends on a breakpoint of its own then, so that the log showed that crash
// in place of the process's own end, or the parent was told of a signal for an exit. On XNU none
// of them gets back to its program once exit() has begun.
static std::atomic<int> g_ending{0};

// The process type of this process's spawn (psa_apptype & POSIX_SPAWN_PROC_TYPE_MASK, 0x0f00):
// 0x100 an app, 0x200 an app that launched in the background (TAL), 0x300 to 0x700 daemons and
// drivers. A fork's child and a spawn that names none keep it.
static uint32_t g_proc_type = 0;

bool spawned_as_app() { return g_proc_type == 0x100 || g_proc_type == 0x200; }

void stay_if_ending() {
  const int by = g_ending.load(std::memory_order_acquire);
  if (by == 0 || by == gettid()) return;
  while (true) pause();  // (until the host ends the process)
}

void note_tweak_culprit(const char* dylib_name, bool from_backtrace) {
  if (!g || !dylib_name || !dylib_name[0]) return;
  if (!self().tweak_injected ||
      strcmp(self().path, "/System/Library/CoreServices/SpringBoard.app/SpringBoard") != 0)
    return;
  shm::Hold h(g->lock);
  if (g->sb_culprit_exact && !from_backtrace) return;
  snprintf(g->sb_culprit, sizeof g->sb_culprit, "%s", dylib_name);
  g->sb_culprit_exact = from_backtrace;
}

void on_exit(int status) {
  int none = 0;
  if (!g_ending.compare_exchange_strong(none, gettid(), std::memory_order_acq_rel)) stay_if_ending();
  if (g) {
    if (self().pid == 1 || log_on(Log::kLoad))
      logf("ikernel: pid %d (%s) exits, status %#x", self().pid, self().path, status);
    if (Table::TweakDaemon* daemon =
            self().tweak_injected && self().tweak_daemon ? &g->tweak_daemons[self().tweak_daemon - 1] : nullptr) {
      // launchd starts a crashed daemon again; one that crashes with tweaks every time
      // would keep whatever waits for it waiting.
      int sig = status & 0x7f;
      if (sig == 4 || sig == 5 || sig == 6 || sig == 10 || sig == 11) {
        uint32_t n = daemon->crashes.fetch_add(1, std::memory_order_acq_rel) + 1;
        if (n <= kTweakDaemonCrashes)
          logf("ikernel: %s crashed on signal %d with tweaks (%u/%u)%s", daemon->name, sig, n, kTweakDaemonCrashes,
               n == kTweakDaemonCrashes ? "; it starts without them until the next boot" : "");
      }
    }
    if (self().tweak_injected &&
        strcmp(self().path, "/System/Library/CoreServices/SpringBoard.app/SpringBoard") == 0) {
      int sig = status & 0x7f;
      if (sig == 4 || sig == 5 || sig == 6 || sig == 10 || sig == 11) {
        const int64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   std::chrono::steady_clock::now().time_since_epoch())
                                   .count();
        const int64_t started = g->sb_last_exec_ns.load(std::memory_order_acquire);
        if (started > 0 && now_ns - started < 60LL * 1000000000LL) {
          uint32_t n = g->sb_tweak_crashes.fetch_add(1, std::memory_order_acq_rel) + 1;
          logf("ikernel: SpringBoard crashed on signal %d with tweaks (%u/2 before safe mode)",
               sig, n);
        } else {
          g->sb_tweak_crashes.store(0, std::memory_order_release);
          shm::Hold h(g->lock);
          g->sb_culprit[0] = 0;
          g->sb_culprit_exact = false;
        }
      } else if (status == 0) {
        g->sb_tweak_crashes.store(0, std::memory_order_release);
        shm::Hold h(g->lock);
        g->sb_culprit[0] = 0;
        g->sb_culprit_exact = false;
      }
    }
    int task = -1;
    {
      shm::Hold h(g->lock);
      Proc& p = self();
      p.status = status;
      p.exit_reported = true;
      if (g_self != 0) wake_parent(p);
    }
    uint32_t expected = 0;
    if (self().spawn_state.compare_exchange_strong(expected, 2, std::memory_order_release))
      shm::futex_wake_all(&self().spawn_state);
    torch::on_process_exit();

    // Standalone descendants can outlive the initial process. Once it
    // leaves, each exiting parent and child participates in the same
    // handoff. The last of them to publish exit_ready sees both records,
    // regardless of generation or slot order. A live parent still owns
    // its child's wait status.
    struct Pending { int slot, task, pid; };
    static thread_local Pending pending[kMaxProcs];
    int count = 0;
    bool detached;
    {
      shm::Hold h(g->lock);
      Proc& p = self();
      Proc& initial = g->procs[0];
      p.exit_ready = true;
      if (g_self == 0) {
        initial.exited = true;
        task = take_task(initial);
        for (auto& survivor : g->procs)
          if (survivor.used && !survivor.exited) shm::wake_all(&survivor.child_events);
      } else if (p.parent_slot == 0 && ::getppid() != initial.host_pid) {
        initial.exited = true;
      }
      detached = initial.exited;
      if (detached) {
        // A surviving parent killed by the host never sets exit_ready.
        // Linux has already reparented its descendants by the time they
        // can observe that loss. Never trust an unpublished host PID.
        Proc& recorded = g->procs[p.parent_slot];
        bool reparented = g_self != 0 && recorded.host_pid > 0 &&
                          recorded.pid == p.ppid && ::getppid() != recorded.host_pid;
        if (reparented && p.parent_slot != 0) {
          // Reparenting also proves that the old parent's readers have
          // stopped. A living grandparent still owns the host wait.
          recorded.readers_stopped = true;
          recorded.defer_release = false;
          const Proc& grandparent = g->procs[recorded.parent_slot];
          if (recorded.used && (!grandparent.used || grandparent.pid != recorded.ppid ||
                                grandparent.exited || grandparent.exit_ready)) {
            recorded.exited = true;
            retire(recorded);
          }
        }
        for (int k = 1; k < kMaxProcs; ++k) {
          Proc& child = g->procs[k];
          if (child.used && child.exit_ready) {
            const Proc& parent = g->procs[child.parent_slot];
            if ((k == g_self && reparented) || !parent.used || parent.pid != child.ppid ||
                parent.exited || parent.exit_ready) {
              child.exited = true;
              child.defer_release = !child.readers_stopped;
              retire(child);
            }
          }
          if (child.cleanup_pending || (child.used && child.exited && !child.task_gone))
            pending[count++] = {k, child.task, child.pid};
        }
      }
    }
    for (int k = 0; k < count; ++k)
      finish_cleanup(pending[k].slot, pending[k].task, pending[k].pid);
    if (task >= 0) ipc::task_destroy(task, self().pid);
    if (detached) shm::wake_all(&g->events);
  }
  // Fileport and other teardown callbacks can take process-local locks.
  // Finish them before parking siblings that may still own those locks.
  shm::quiesce_others();
  if (g && g_self != 0) {
    shm::Hold h(g->lock);
    Proc& p = self();
    p.readers_stopped = true;
    if (p.defer_release) {
      p.defer_release = false;
      release_slot(p);
      shm::wake_all(&g->events);
    }
  }
}

// Host memory pressure as the guest's memorystatus level (kern.memorystatus_level,
// memorystatus_get_level): XNU exposes available memory as a percentage of total memory
// (0..100, falling as pressure rises; the base answered a constant 80). iOS sheds processes
// itself when memory runs out, lowest priority first; ikernel has no memorystatus daemon,
// and until now the first thing to die under Android pressure was the panel app whole
// (LMK-killed, every guest process in it). So pid 1, from poll_children, watches the host's
// MemAvailable and under pressure kills restartable guest processes: on-demand extensions
// (widget and poster .appex processes, which launchd starts again when asked) below 12%,
// and non-core system daemons below 6%. Core daemons (including iDroid's own installer and
// DNS daemons), active camera capture, and foreground apps are never shed.
MemoryPressure memory_pressure() {
  return g ? g->pressure.load() : MemoryPressure{80, false};
}

bool host_mem_available_bytes(uint64_t* out) {
  if (!out) return false;
  long avail_kb = 0, free_kb = 0;
  bool have_avail = false, have_free = false;
  if (FILE* f = fopen("/proc/meminfo", "re")) {
    char line[128];
    while (fgets(line, sizeof line, f)) {
      if (sscanf(line, "MemAvailable: %ld", &avail_kb) == 1) {
        have_avail = true;
        break;
      }
      if (sscanf(line, "MemFree: %ld", &free_kb) == 1) have_free = true;
    }
    fclose(f);
  }
  if (have_avail) {
    *out = avail_kb > 0 ? static_cast<uint64_t>(avail_kb) * 1024ull : 0;
    return true;
  }
  if (have_free) {
    *out = free_kb > 0 ? static_cast<uint64_t>(free_kb) * 1024ull : 0;
    return true;
  }
  struct sysinfo si{};
  if (sysinfo(&si) == 0) {
    *out = static_cast<uint64_t>(si.freeram) * si.mem_unit;
    return true;
  }
  return false;
}

bool is_protected_daemon(const char* path) {
  if (!path || !*path) return false;
  static constexpr std::string_view kProtectedPaths[] = {
      "/usr/libexec/idroid-installd",
      "/usr/libexec/idroid-dns",
      "/usr/libexec/cameracaptured",
  };
  const std::string_view p(path);
  for (std::string_view prot : kProtectedPaths)
    if (p == prot) return true;
  // Core system daemons matching fwprep's launchdCoreKeepLabels and macCoreDaemons sets,
  // matched by full executable basename rather than 16-byte truncated p.comm (which would
  // truncate containermanagerd, iconservicesagent, MobileFileIntegrity, etc.).
  const size_t slash = p.rfind('/');
  const std::string_view base = slash == std::string_view::npos ? p : p.substr(slash + 1);
  static constexpr std::string_view kCore[] = {
      "launchd",              "SpringBoard",         "backboardd",       "runningboardd",
      "configd",              "logd",                "tccd",             "securityd",
      "notifyd",              "distnoted",           "fseventsd",        "containermanagerd",
      "cfprefsd",             "lsd",                 "trustd",           "timed",
      "powerd",               "powerexceptionsd",    "UserEventAgent",   "mDNSResponder",
      "audiomxd",             "iconservicesagent",   "pkd",              "fontservicesd",
      "keybagd",              "usermanagerd",        "MobileFileIntegrity", "apfs_iosd",
      "syslogd",              "bluetoothd",          "wifid",            "WirelessRadioManager",
      "PerfPowerServices",    "seld",                "aonsensed",        "dhcp6d",
      "sntpd",                "ClarityBoard",        "checkerboard",     "idroid-installd",
      "idroid-dns",           "cameracaptured",
      // macOS core session, input, display, directory, and sandbox daemons.
      "WindowServer",         "hidd",                "opendirectoryd",   "diskarbitrationd",
      "logind",               "loginwindow",         "coreaudiod",       "iconservicesd",
      "launchservicesd",      "coreservicesd",       "secinitd",         "coreauthd",
      "amfid",                "pboard",              "xpcproxy",
  };
  for (std::string_view k : kCore)
    if (base == k) return true;
  return false;
}

namespace {

bool is_webkit_helper(std::string_view gp) {
  return gp.find("com.apple.WebKit.WebContent") != std::string_view::npos ||
         gp.find("com.apple.WebKit.Networking") != std::string_view::npos ||
         gp.find("com.apple.WebKit.GPU") != std::string_view::npos;
}

}  // namespace

bool is_early_shed_appex(const char* path) {
  if (!path || !*path) return false;
  const std::string_view gp(path);
  const size_t appex = gp.find(".appex/");
  if (appex == std::string_view::npos || is_webkit_helper(gp)) return false;
  // macOS WallpaperAgent keeps these providers attached to the desktop. It does
  // not request them again after a kill, leaving a gray desktop. Give them the
  // interactive extension threshold even during a burst of widget launches.
  if (gp.starts_with("/System/Library/ExtensionKit/Extensions/WallpaperImageExtension.appex/") ||
      gp.starts_with("/System/Library/ExtensionKit/Extensions/WallpaperAerialsExtension.appex/"))
    return false;
  const size_t slash = gp.rfind('/', appex);
  const std::string_view bundle =
      (slash == std::string_view::npos) ? gp.substr(0, appex) : gp.substr(slash + 1, appex - slash - 1);
  return bundle.find("Widget") != std::string_view::npos ||
         bundle.find("Poster") != std::string_view::npos ||
         bundle.find("Wallpaper") != std::string_view::npos ||
         bundle.find("Complication") != std::string_view::npos;
}

ShedLevels shed_levels(long total_kb) {
  ShedLevels l{12, 12, 6};
  if (total_kb <= 0) return l;
  // Floors in bytes: with a MemTotal of 10 GB or more, 12% and 6% are already above them.
  constexpr long kOndemandFloorKb = 1200L * 1024, kSevereFloorKb = 600L * 1024;
  l.ondemand_pct = std::max(l.ondemand_pct, (kOndemandFloorKb * 100 + total_kb - 1) / total_kb);
  // Kept under the interactive level, so a helper of the page in use goes after Share.appex.
  l.severe_pct = std::min(l.interactive_pct - 1,
                          std::max(l.severe_pct, (kSevereFloorKb * 100 + total_kb - 1) / total_kb));
  return l;
}

int shed_tier(const char* path, long pct, const ShedLevels& levels) {
  if (!path) return -1;
  const std::string_view gp(path);
  if (gp.find(".appex/") != std::string_view::npos) {
    if (is_webkit_helper(gp)) return pct < levels.severe_pct ? 1 : -1;
    if (is_early_shed_appex(path)) return 0;  // on-demand: restarted when asked again
    return pct < levels.interactive_pct ? 0 : -1;
  }
  if (pct < levels.severe_pct && !is_protected_daemon(path) && gp.find(".app/") == std::string_view::npos &&
      (gp.starts_with("/usr/libexec/") || gp.starts_with("/System/Library/")))
    return 1;  // a non-core system daemon binary, never an app or protected daemon
  return -1;
}

int shed_budget(long total_kb, long avail_kb, long swap_total_kb, long swap_free_kb,
                int early_appex) {
  if (total_kb <= 0) return 0;
  const long pct = avail_kb * 100 / total_kb;
  const ShedLevels levels = shed_levels(total_kb);
  if (pct < levels.severe_pct) return 16;
  if (pct < levels.ondemand_pct) return 8;
  if (pct >= 35 || early_appex <= 16) return 0;

  // Above the low-memory threshold, shed only the excess. With 17 live
  // extensions and high swap use, one brings the count back to 16. A full
  // batch would give chronod up to seven more extensions to restart.
  const long used = swap_total_kb > swap_free_kb && swap_free_kb >= 0
                        ? swap_total_kb - swap_free_kb : 0;
  const int limit = used * 100 / total_kb >= 25 ? 16 : 32;
  return std::clamp(early_appex - limit, 0, 8);
}

namespace {

void shed_under_pressure() {
  static std::atomic<int64_t> last_ns{0};
  const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                          std::chrono::steady_clock::now().time_since_epoch())
                          .count();
  // Stamp only when sampling, so a stream of child events cannot postpone the next look.
  int64_t last = last_ns.load();
  if (now - last < 1000000000LL) return;
  if (!last_ns.compare_exchange_strong(last, now)) return;

  long total_kb = 0, avail_kb = -1, swap_total_kb = 0, swap_free_kb = 0;
  int seen = 0;
  if (FILE* f = fopen("/proc/meminfo", "re")) {
    char line[128];
    while (seen < 4 && fgets(line, sizeof line, f)) {
      if (sscanf(line, "MemTotal: %ld", &total_kb) == 1) { ++seen; continue; }
      if (sscanf(line, "MemAvailable: %ld", &avail_kb) == 1) { ++seen; continue; }
      if (sscanf(line, "SwapTotal: %ld", &swap_total_kb) == 1) { ++seen; continue; }
      if (sscanf(line, "SwapFree: %ld", &swap_free_kb) == 1) { ++seen; continue; }
    }
    fclose(f);
  }
  const auto pressure = memory_pressure().sample(total_kb, avail_kb);
  if (pressure.incomplete) {
    g->pressure.store(pressure);
    return;
  }
  const long pct = pressure.level;

  // On Android hosts with large ZRAM (8-16 GB), kswapd compresses anonymous guest pages into
  // swap so MemAvailable stays near 18-25% even while dozens of idle widget/poster .appex
  // extensions accumulate gigabytes of VmSwap and thrash CPU. Count live restartable
  // widget/poster/wallpaper .appex processes when pct < 35 so early shedding and
  // vm.memory_pressure engage before LMK/kswapd saturation, while keeping interactive
  // extensions (e.g. Share.appex, Folder.appex) untouched until pct < 12 and WebKit/daemons
  // strictly gated on severe (pct < 6). With less host memory shed_levels() sheds the
  // on-demand ones whatever their number from 1.2 GB, and WebKit/daemons from 600 MB.
  const ShedLevels levels = shed_levels(total_kb);
  int early_appex = 0;
  if (pct >= levels.ondemand_pct && pct < 35) {
    shm::Hold h(g->lock);
    for (const auto& p : g->procs) {
      if (!p.used || p.exited || p.host_pid <= 0 || p.pid == 1) continue;
      if (is_early_shed_appex(p.path)) ++early_appex;
    }
  }
  const int budget = shed_budget(total_kb, avail_kb, swap_total_kb, swap_free_kb, early_appex);
  g->pressure.store({static_cast<int16_t>(budget && pct >= 20 ? 20 : pct), false});
  if (!budget) return;

  struct Victim {
    int32_t pid;
    int32_t host;
    int tier;
    char path[256];
  };
  static thread_local Victim victims[kMaxProcs];
  int n = 0;
  {
    shm::Hold h(g->lock);
    for (auto& p : g->procs) {
      if (!p.used || p.exited || p.host_pid <= 0 || p.pid == 1) continue;
      const int tier = shed_tier(p.path, pct, levels);
      if (tier < 0) continue;
      victims[n].pid = p.pid;
      victims[n].host = p.host_pid;
      victims[n].tier = tier;
      snprintf(victims[n].path, sizeof victims[n].path, "%s", p.path);
      ++n;
    }
  }
  // A batch a tick, lowest tier first. Shed processes come back (chronod respawns a shed
  // widget extension), so not the same path twice in 20 s: re-killing it each second is churn,
  // not relief. Capacity 512 (> 20 s * 16 severe kills/s = 320), only expired slots reused,
  // and entries are recorded only after a successful kill.
  constexpr int kCooldownCap = 512;
  constexpr int64_t kCooldownNs = 20000000000LL;
  static struct {
    uint64_t hash;
    int64_t at_ns;
  } shed[kCooldownCap];
  int killed = 0;
  for (int tier = 0; tier <= 1 && killed < budget; ++tier) {
    for (int i = 0; i < n && killed < budget; ++i) {
      if (victims[i].tier != tier) continue;
      uint64_t vh = 1469598103934665603ull;
      for (const char* s = victims[i].path; *s; ++s) {
        vh ^= static_cast<uint8_t>(*s);
        vh *= 1099511628211ull;
      }
      if (vh == 0) vh = 1;
      bool recent = false;
      int free_slot = -1;
      for (int j = 0; j < kCooldownCap; ++j) {
        if (shed[j].hash == vh && now - shed[j].at_ns < kCooldownNs) {
          recent = true;
          break;
        }
        if (free_slot < 0 && (shed[j].hash == 0 || now - shed[j].at_ns >= kCooldownNs))
          free_slot = j;
      }
      if (recent) continue;
      if (::kill(victims[i].host, SIGKILL) != 0) continue;
      ++killed;
      if (free_slot >= 0) {
        shed[free_slot].hash = vh;
        shed[free_slot].at_ns = now;
      }
      logf("ikernel: jetsam: pid %d (%s, host %d) shed at memory level %d (available %ld of %ld kB)",
           victims[i].pid, victims[i].path, victims[i].host, memorystatus_level(), avail_kb, total_kb);
    }
  }
}

// Copies a NUL-terminated guest path via trap::copy_in (page-bounded so a string
// ending before an unmapped page is read cleanly).
int copy_in_spawn_path(uint64_t p, char out[1024]) {
  if (!p) return d::EFAULT_;
  size_t len = 0;
  while (len < 1024) {
    const size_t n = std::min<size_t>(1024 - len, 4096 - ((p + len) & 4095));
    if (!trap::copy_in(out + len, p + len, n)) return d::EFAULT_;
    if (memchr(out + len, 0, n)) return 0;
    len += n;
  }
  return d::ENAMETOOLONG_;
}

// Copies and validates a guest _posix_spawn_file_actions block ({int alloc, int count,
// _psfa_action_t acts[count]}, 1040 bytes per action) via trap::copy_in so unmapped or
// PROT_NONE guest pages return EFAULT instead of faulting in the parent.
int copy_spawn_file_actions(uint64_t fa, uint64_t fa_size, std::vector<uint8_t>* actions_out) {
  constexpr uint64_t kHdr = 8;
  constexpr uint64_t kAct = 1040;
  constexpr int kMaxActs = 256;
  actions_out->clear();
  if (fa_size == 0) return 0;
  if (fa_size < kHdr) return d::EINVAL_;
  uint8_t hdr[kHdr];
  if (!fa || !trap::copy_in(hdr, fa, kHdr)) return d::EFAULT_;
  int count = 0;
  memcpy(&count, hdr + 4, 4);
  const uint64_t max_acts = (fa_size - kHdr) / kAct;
  if (count < 0 || count > kMaxActs || static_cast<uint64_t>(count) > max_acts) return d::EINVAL_;
  if (count == 0) return 0;
  const size_t bytes = static_cast<size_t>(count) * kAct;
  actions_out->resize(bytes);
  if (!trap::copy_in(actions_out->data(), fa + kHdr, bytes)) {
    actions_out->clear();
    return d::EFAULT_;
  }
  return 0;
}

}  // namespace

int read_spawn_attr(uint64_t attr, uint64_t attr_size, uint8_t out[16], uint32_t& proc_type) {
  constexpr uint64_t kMinAttr = 16;
  proc_type = 0;
  if (attr_size == 0) return 0;
  if (attr_size < kMinAttr) return d::EINVAL_;
  // XNU bsd/sys/spawn_internal.h: psa_apptype follows psa_binprefs and psa_pcontrol.
  constexpr size_t kAppType = 36;
  uint8_t buf[kAppType + sizeof(proc_type)];
  const bool has_type = attr_size >= sizeof buf;
  if (!attr || !trap::copy_in(buf, attr, has_type ? sizeof buf : kMinAttr)) return d::EFAULT_;
  memcpy(out, buf, kMinAttr);
  if (has_type) {
    memcpy(&proc_type, buf + kAppType, sizeof proc_type);
    proc_type &= 0x0f00;  // POSIX_SPAWN_PROC_TYPE_MASK
  }
  return 0;
}

int resolve_spawn_path(const char* gpath, uint64_t fa, uint64_t fa_size,
                       char* host_out, char* canonical_out,
                       std::vector<uint8_t>* actions_out) {
  if (!gpath) return d::EFAULT_;
  std::vector<uint8_t> local_actions;
  std::vector<uint8_t>& actions = actions_out ? *actions_out : local_actions;
  if (int e = copy_spawn_file_actions(fa, fa_size, &actions)) return e;

  const char* base = nullptr;
  char chdir_cwd[path::kMax];
  const size_t fa_count = actions.size() / 1040;
  for (size_t i = 0; i < fa_count; ++i) {
    const uint8_t* act = actions.data() + i * 1040;
    int type = 0;
    memcpy(&type, act, 4);
    if (type == 0) {  // PSFA_OPEN: path occupies 1024 bytes starting at offset 14
      if (strnlen(reinterpret_cast<const char*>(act + 14), 1024) >= 1024) return d::ENAMETOOLONG_;
      continue;
    }
    if (type == 6) {
      // PSFA_FCHDIR is unimplemented; fail instead of resolving in the wrong directory.
      ILOG(kMissing, "posix_spawn file action %d", type);
      return d::ENOTSUP_;
    }
    if (type != 5) continue;  // PSFA_CHDIR
    const char* raw_dir = reinterpret_cast<const char*>(act + 8);
    const size_t len = strnlen(raw_dir, 1024);
    if (len >= 1024) return d::ENAMETOOLONG_;
    if (len == 0) return d::ENOENT_;
    char dir[1024];
    memcpy(dir, raw_dir, len);
    dir[len] = 0;
    char dir_host[path::kMax], next_cwd[path::kMax];
    if (int e = path::resolve(dir, true, dir_host, next_cwd, base)) return e;
    struct stat st;
    if (stat(dir_host, &st) != 0) return d::err(errno);
    if (!S_ISDIR(st.st_mode)) return d::ENOTDIR_;
    memcpy(chdir_cwd, next_cwd, strlen(next_cwd) + 1);
    base = chdir_cwd;
  }
  return path::resolve(gpath, true, host_out, canonical_out, base);
}

// A process that is killed (SIGKILL from another guest, from Android, a crash inside the
// kernel) never gets to say so. Its parent finds out here: called from time to time in
// every process that has children, it marks those that have died exited (EVFILT_PROC
// then tells the guest, which reaps them) and ends their tasks. Returns whether this
// process has children that run.
static bool poll_children(bool* exiting = nullptr) {
  struct Child { int slot; pid_t host; int32_t pid; bool detached; };
  static thread_local Child kids[kMaxProcs];
  struct Retired { int slot, task; int32_t pid; };
  static thread_local Retired retired[kMaxProcs];
  struct Stray { int idx; int32_t host; };
  Stray strays[kStrays];
  int n = 0, nretired = 0, nstrays = 0;
  bool running = false, has_adopted = false;
  // One thread of pid 1 at a time collects strays, so a record is freed only by the thread
  // that collected its child.
  static std::atomic<bool> collecting{false};
  const bool collect = g_self == 0 && !collecting.exchange(true, std::memory_order_acquire);
  {
    shm::Hold h(g->lock);
    if (g_self == 0) {
      for (auto** link = &g->helpers; *link;) {
        Helper& helper = **link;
        const Proc& owner = g->procs[helper.owner_slot];
        if (!owner.used || owner.pid != helper.owner || owner.exited) {
          // Reparenting can change a clone child's exit signal to SIGCHLD.
          // __WALL accepts both kinds, always by exact host PID.
          int result = helper.host ? waitpid(helper.host, nullptr, __WALL | WNOHANG) : 0;
          if (result == helper.host || (result < 0 && errno == ECHILD)) {
            remove_helper(link);
            continue;
          }
          running = true;
        }
        link = &helper.next;
      }
    }
    if (g_self == 0)
      for (int i = 0; i < kStrays; ++i) {
        if (!g->strays[i]) continue;
        if (collect) strays[nstrays++] = {i, g->strays[i]};
        else running = true;  // another thread is collecting: look again
      }
    for (int k = 1; k < kMaxProcs; ++k) {
      Proc& p = g->procs[k];
      if (p.cleanup_pending) {
        if (g_self == 0 || g->procs[0].exited) retired[nretired++] = {k, p.task, p.pid};
        continue;
      }
      if (!p.used) continue;
      // An observer can confirm death before the guest consumes its wait
      // status. Teardown is independent of that later wait.
      if (g_self == 0 && p.exited && !p.task_gone && p.parent_slot != 0 && p.host_pid > 0)
        retired[nretired++] = {k, p.task, p.pid};
      // One pass even in launchd. A reused slot no longer names the original parent.
      if (g_self == 0 && p.parent_slot != 0) {
        const Proc& parent = g->procs[p.parent_slot];
        if (!parent.used || parent.pid != p.ppid || parent.exited) {
          if (p.host_pid <= 0) {
            // The parent died between reserving this slot and publishing a host child.
            // Retire it; a real child that arrives later fails its claim (see above).
            p.exited = true;
            retire(p);
            retired[nretired++] = {k, p.task, p.pid};
            continue;
          }
          // No caller survives to resume an uncommitted suspended
          // image or enforce its deadline. A committed suspension belongs
          // to the guest, even if its original parent is gone.
          if (p.spawn_pending && p.suspended_spawn && !p.exited) {
            ::kill(p.host_pid, SIGKILL);
            if (exiting) *exiting = true;
          }
          p.ppid = self().pid;
          p.parent_slot = 0;
          p.auto_collect = true;
          p.spawn_pending = false;
        }
      }
      if ((p.exited && p.task_gone && !p.auto_collect) || p.ppid != self().pid) continue;
      if (p.spawn_pending || p.host_pid <= 0) {
        running = true;  // keep polling while the spawning thread owns publication/reaping
        continue;
      }
      if (exiting && p.exit_reported) *exiting = true;
      has_adopted |= p.auto_collect;
      kids[n++] = {k, p.host_pid, p.pid, p.auto_collect && !g->subreaper && g_self == 0};
    }
  }
  for (int i = 0; i < nretired; ++i) finish_cleanup(retired[i].slot, retired[i].task, retired[i].pid);
  if (nretired) shm::wake_all(&g->events);
  bool freed = false;
  for (int i = 0; i < nstrays; ++i) {
    // Only this exact pid, never a wildcard: unpublished guest children keep their status.
    siginfo_t si{};
    int r;
    do r = waitid(P_PID, static_cast<id_t>(strays[i].host), &si, WEXITED | WNOHANG);
    while (r != 0 && errno == EINTR);
    if (r == 0 && si.si_pid == 0) {  // recorded, not yet exited: look again soon
      running = true;
      if (exiting) *exiting = true;
      continue;
    }
    if (r != 0 && errno != ECHILD) {  // keep the record and try again on the next pass
      logf("ikernel: stray host child %d: waitid errno %d", strays[i].host, errno);
      running = true;
      continue;
    }
    // Collected now, or (ECHILD) nothing is left to collect: only then free the record.
    shm::Hold h(g->lock);
    if (g->strays[strays[i].idx] == strays[i].host) g->strays[strays[i].idx] = 0;
    freed = true;
  }
  if (collect) collecting.store(false, std::memory_order_release);
  if (freed) shm::wake_all(&g->events);  // a rejected child may be waiting for a free record
  // Probe once for a group of live children without consuming any status.
  // Adoption and cleanup above must still run. Adopted children can require
  // an exact ECHILD check even when no new exit is observable.
  if (n > 1 && !has_adopted) {
    siginfo_t any{};
    if (waitid(P_ALL, 0, &any, WEXITED | WNOHANG | WNOWAIT) == 0 && !any.si_pid) {
      running = true;
      n = 0;
    }
  }
  for (int i = 0; i < n; ++i) {
    siginfo_t si{};
    // First observe death without consuming any status owned by guest wait4.
    int result = waitid(P_PID, static_cast<id_t>(kids[i].host), &si, WEXITED | WNOHANG | WNOWAIT);
    // If the host refused subreaper mode, Linux reaps adopted children elsewhere.
    bool gone = result < 0 && errno == ECHILD && kids[i].detached &&
                ::kill(kids[i].host, 0) < 0 && errno == ESRCH;
    if (result < 0 && errno == ECHILD && g_self == 0 && !gone) {
      // The former parent may have consumed the host status just before
      // dying. Only a previously confirmed exit permits this recovery.
      shm::Hold h(g->lock);
      const Proc& p = g->procs[kids[i].slot];
      gone = p.used && p.pid == kids[i].pid && p.auto_collect && p.exited;
    }
    if (!gone && (result != 0 || si.si_pid == 0)) {
      running = true;
      continue;
    }
    int task = -1;
    int32_t dead_pid = -1;
    bool newly_exited = false, posted = false;
    {
      shm::Hold h(g->lock);
      Proc& p = g->procs[kids[i].slot];
      if (!p.used || p.spawn_pending || p.pid != kids[i].pid || p.host_pid != kids[i].host) continue;
      // A host kill can interrupt on_exit between exit_ready and quiescing readers.
      p.readers_stopped = true;
      if (!p.exited) {
        // It ended without saying so: by a signal of the host's (the guest's own faults and
        // exits are reported by the process itself).
        if (!p.exit_reported && !p.auto_collect)
          logf("ikernel: pid %d (%s, host %d) ended without notice: %s %d", p.pid, p.path, kids[i].host,
               si.si_code == CLD_EXITED ? "exit status" : "host signal", si.si_status);
        // A guest abort reports SIGABRT before the host calls _exit(134).
        // Only a real host signal supersedes an already reported guest status.
        if (!gone && si.si_code != CLD_EXITED)
          p.status = linux_signal_to_darwin(si.si_status) & 0x7f;
        else if (!p.exit_reported)
          p.status = (si.si_status & 0xff) << 8;
        p.exited = true;
        if (!p.auto_collect) __atomic_store_n(&self().child_exited, 1, __ATOMIC_RELEASE);
        newly_exited = true;
      }
      if (p.auto_collect) {
        // No guest wait owns this status. Collect this exact host child before
        // freeing the slot, even if its former parent already observed the exit.
        if (!gone && waitpid(p.host_pid, nullptr, WNOHANG) != p.host_pid) {
          running = true;
          continue;
        }
        retire(p);
        newly_exited = true;
      }
      if (!p.auto_collect && !p.sigchld_posted) {
        p.sigchld_posted = true;
        posted = true;
      }
      if (!p.task_gone || p.cleanup_pending) { task = p.task; dead_pid = p.pid; }
    }
    if (task >= 0) finish_cleanup(kids[i].slot, task, dead_pid);
    if (posted) post_signal(self_pid(), 20 /*SIGCHLD*/);
    if (newly_exited) {
      torch::release_process(kids[i].host);
      shm::wake_all(&self().child_events);
      shm::wake_all(&g->events);
    }
  }
  if (self().pid == 1) shed_under_pressure();
  return running;
}

namespace {
void* reap_children(void*) {
  auto* word = &self().child_events;
  constexpr int64_t kIdleNs = 1000000000;
  int64_t retry = 1000000;
  for (;;) {
    uint32_t seq = word->load(std::memory_order_acquire);
    bool exiting = false;
    bool children = poll_children(&exiting);
    // on_exit may run just before waitid can see the status. Retry briefly
    // then back off to the normal one-second check for silent host deaths.
    shm::wait(word, seq, !children ? -1 : exiting ? retry : kIdleNs);
    retry = exiting && children ? std::min(retry * 2, kIdleNs) : 1000000;
  }
  return nullptr;
}

// Ensure an observer exists before reserving a slot or creating a host child.
// A concurrent caller must not proceed until thread creation actually succeeds.
int start_reaper() {
  for (;;) {
    uint32_t state = g_reaper.load(std::memory_order_acquire);
    if (state == kStarted) return 0;
    if (state == kStarting) {
      shm::wait(&g_reaper, kStarting, -1);
      continue;
    }
    if (!g_reaper.compare_exchange_strong(state, kStarting)) continue;
    pthread_t th;
    int err = create_host_thread(&th, nullptr, reap_children, nullptr);
    if (!err) pthread_detach(th);
    g_reaper.store(err ? kIdle : kStarted, std::memory_order_release);
    shm::futex_wake_all(&g_reaper);
    return err ? d::err(err) : 0;
  }
}

// The spawning thread owns this reservation until publication or abandonment.
// Never replace the startup deadline with a blocking wait for a stalled host.
int await_suspended_image(Proc& child, pid_t host, std::chrono::nanoseconds timeout) {
  using namespace std::chrono;
  const auto deadline = steady_clock::now() + timeout;
  int error = d::err(ENOEXEC);
  for (;;) {
    uint32_t state = child.spawn_state.load(std::memory_order_acquire);
    if (state == 1) return 0;
    if (state == 2) {
      if (child.spawn_err) error = child.spawn_err;
      break;
    }
    siginfo_t si{};
    int wr = waitid(P_PID, static_cast<id_t>(host), &si, WEXITED | WNOHANG | WNOWAIT);
    bool dead = (wr == 0 && si.si_pid) || (wr < 0 && errno == ECHILD);
    auto remaining = duration_cast<nanoseconds>(deadline - steady_clock::now());
    if (dead || remaining <= nanoseconds::zero()) {
      // Publication can race both waitid and the last deadline check.
      if (child.spawn_state.load(std::memory_order_acquire) != 0) continue;
      if (dead) break;
      error = d::ETIMEDOUT_;
      ::kill(host, SIGKILL);
      break;
    }
    shm::wait(&child.spawn_state, 0, std::min(remaining, nanoseconds(milliseconds(50))).count());
  }
  {
    shm::Hold h(g->lock);
    child.auto_collect = true;
    child.spawn_pending = false;
  }
  shm::wake_all(&self().child_events);
  return error;
}
}  // namespace

// posix_spawn(pid_t* pid, const char* path, struct _posix_spawn_args_desc* adesc,
//             char** argv, char** envp)
trap::Sys posix_spawn(trap::Ctx& c, const uint64_t* a) {
  char gpath[1024];
  if (int e = copy_in_spawn_path(a[1], gpath)) return trap::Sys::fail(e);
  char hpath[path::kMax], canonical[path::kMax];
  uint64_t desc[12] = {};
  uint64_t attr = 0, fa_size = 0, fa = 0, pa = 0;
  short flags = 0;
  uint32_t sigdefault = 0;
  uint32_t sigmask = 0;
  int32_t spawn_pgroup = 0;
  uint32_t spawn_proc_type = 0;
  if (a[2]) {
    if (!trap::copy_in(desc, a[2], sizeof desc)) return trap::Sys::fail(d::EFAULT_);
    const uint64_t attr_size = desc[0];
    attr = desc[1];
    fa_size = desc[2];
    fa = desc[3];
    pa = desc[5];
    uint8_t attr_buf[16] = {};
    if (int e = read_spawn_attr(attr, attr_size, attr_buf, spawn_proc_type)) return trap::Sys::fail(e);
    if (attr_size != 0) {
      // Darwin _posix_spawnattr: psa_flags (+0), psa_sigdefault (+4), psa_sigmask (+8), psa_pgroup (+12).
      memcpy(&flags, attr_buf, 2);
      memcpy(&sigdefault, attr_buf + 4, 4);
      memcpy(&sigmask, attr_buf + 8, 4);
      memcpy(&spawn_pgroup, attr_buf + 12, 4);
    }
  }
  std::vector<uint8_t> fa_actions;
  bool resolved = false;
  if (!may_fork()) {
    // Asked before the program is looked for, as XNU makes the process first. With SETEXEC
    // (psa_flags, as below) no process is made.
    if (!(flags & 0x40)) {
      // With Sileo support enabled, a container app such as a terminal may
      // posix_spawn a jailbreak binary under /var/jb (NewTerm's shell lives
      // there, and without this it surfaces as "Exec format error").
      // fork() itself stays denied for container apps, as apps probe for
      // that failure.
      bool jb_spawn = false;
      if (g_sileo_enabled) {
        const int spawn_err = resolve_spawn_path(gpath, fa, fa_size, hpath, canonical, &fa_actions);
        if (spawn_err == 0) {
          resolved = true;
          jb_spawn = !strncmp(canonical, "/var/jb/", 8) ||
                     !strncmp(canonical, "/private/var/jb/", 16);
        } else if (gpath[0] == '/') {
          // Keep file-action errors for eligible absolute /var/jb targets rather than masking them as EPERM.
          char jb_host[path::kMax], jb_canon[path::kMax];
          if (path::resolve(gpath, true, jb_host, jb_canon) == 0 &&
              (!strncmp(jb_canon, "/var/jb/", 8) || !strncmp(jb_canon, "/private/var/jb/", 16)))
            return trap::Sys::fail(spawn_err);
        }
      }
      if (!jb_spawn) return trap::Sys::fail(d::EPERM_);
    }
  }
  if (!resolved) {
    if (int e = resolve_spawn_path(gpath, fa, fa_size, hpath, canonical, &fa_actions))
      return trap::Sys::fail(e);
  }
  if (access(hpath, X_OK) != 0) return trap::Sys::fail(d::err(errno));

  uint32_t persona[4] = {};
  bool have_persona = false;
  uint64_t spawn_coal[2] = {};
  bool spawn_sandbox = false;
  char spawn_container[512] = {};
  if (a[2]) {
    if (desc[8] >= 48 && desc[9] && vm::range_in_guest(desc[9], 48)) {
      // _posix_spawn_coalition_info: two 24-byte entries (resource, jetsam), psci_id at +0.
      const uint8_t* ci = reinterpret_cast<const uint8_t*>(desc[9]);
      memcpy(&spawn_coal[0], ci, 8);
      memcpy(&spawn_coal[1], ci + 24, 8);
    }
    if (desc[6] >= 8 && desc[7] && !identity::mac()) {
      // _posix_spawn_mac_policy_extensions: {alloc, count, {policy name[128], data, length}...}.
      // Data for the "Sandbox" policy is sandbox_spawnattrs_t: container length at +0x0c and
      // null-terminated container path at +0x50 (_sandbox_spawnattrs_setcontainer).
      // On macOS, Seatbelt profiles live as .sb files compiled in user space (secinitd /
      // libsandbox) rather than built-in kernel profiles applied at exec; skipping
      // sandbox_spawnattrs_t lets secinitd + user containermanagerd assign the user's
      // container and apply App Sandbox after exec.
      const uint8_t* mx = reinterpret_cast<const uint8_t*>(desc[7]);
      int32_t count;
      memcpy(&count, mx + 4, 4);
      for (int32_t i = 0; i < count && 8 + (i + 1) * 144ull <= desc[6]; ++i) {
        const uint8_t* ent = mx + 8 + i * 144ull;
        if (!strncmp(reinterpret_cast<const char*>(ent), "Sandbox", 128)) {
          spawn_sandbox = true;
          uint64_t sdata = 0, slen = 0;
          memcpy(&sdata, ent + 128, 8);
          memcpy(&slen, ent + 136, 8);
          if (sdata && slen > 0x50 && vm::range_in_guest(sdata, 0x51)) {
            uint32_t clen = 0;
            memcpy(&clen, reinterpret_cast<const void*>(sdata + 0x0c), 4);
            if (clen > 0 && clen < sizeof(spawn_container) && 0x50ull + clen <= slen &&
                vm::range_in_guest(sdata + 0x50, clen)) {
              memcpy(spawn_container, reinterpret_cast<const void*>(sdata + 0x50), clen);
              spawn_container[clen] = 0;
            } else {
              const char* cp = reinterpret_cast<const char*>(sdata + 0x50);
              if (cp[0] == '/') {
                uint64_t maxn = slen - 0x50;
                if (maxn >= sizeof(spawn_container)) maxn = sizeof(spawn_container) - 1;
                size_t n = strnlen(cp, static_cast<size_t>(maxn));
                memcpy(spawn_container, cp, n);
                spawn_container[n] = 0;
              }
            }
          }
        }
      }
    }
    if (desc[10] >= 16 && desc[11]) {
      // _posix_spawn_persona_info: id, flags, uid, gid, ...
      memcpy(persona, reinterpret_cast<void*>(desc[11]), 16);
      have_persona = true;
      ILOG(kLoad, "posix_spawn %s: persona id %u flags %#x uid %u gid %u", gpath, persona[0], persona[1],
           persona[2], persona[3]);
    }
  }
  bool setexec = flags & 0x40;
  const bool want_setpgroup = (flags & 0x02) && !(flags & 0x400);
  if (want_setpgroup && spawn_pgroup < 0) return trap::Sys::fail(d::EINVAL_);
  if (setexec && !trap::begin_open_exec()) return trap::Sys::fail(d::EBUSY_);
  if (want_setpgroup) {
    if (setexec) {
      // XNU ends the process when SETEXEC cannot set the group (tests/abi/spawn_group.c).
      // Check before changing credentials, ports or files, and never enter the new image.
      if (proc::setpgid(0, spawn_pgroup).err) trap::guest_crashed(SIGKILL);
    } else if (spawn_pgroup > 0) {
      shm::Hold h(g->lock);
      int32_t self_sid = self().sid ? self().sid : kProcessGroup;
      bool found = false;
      for (const auto& p : g->procs) {
        if (p.used && !p.exited && p.pgid == spawn_pgroup &&
            (p.sid ? p.sid : kProcessGroup) == self_sid && p.host_pgid > 0) {
          found = true;
          break;
        }
      }
      if (!found) {
        Proc* leader = by_pid(spawn_pgroup);
        if (leader && !leader->exited &&
            (leader->sid ? leader->sid : kProcessGroup) == self_sid && leader->host_pid > 0)
          found = true;
      }
      if (!found) return trap::Sys::fail(d::EPERM_);
    }
  }
  if (!setexec) {
    if (int err = start_reaper()) return trap::Sys::fail(err);
  }
  char** argv = copy_strings(a[3]);
  const char* spawn_path = canonical;
  const char* added[18];
  const int nadded = guest_env(spawn_path, added);
  char** envp = copy_strings(a[4], added, nadded);
  if (!spawn_container[0] && envp) {
    // Fallback when launchd/runningboardd passes the app's Data container via
    // CFFIXED_USER_HOME or HOME without sandbox_spawnattrs_setcontainer.
    auto is_container_home = [](const char* v) {
      return strncmp(v, "/private/var/mobile/Containers/Data/", 36) == 0 ||
             strncmp(v, "/var/mobile/Containers/Data/", 28) == 0 ||
             strncmp(v, "/private/var/containers/Data/", 29) == 0;
    };
    const char* found = nullptr;
    for (char** s = envp; *s; ++s) {
      if (strncmp(*s, "CFFIXED_USER_HOME=", 18) == 0 && is_container_home(*s + 18)) {
        found = *s + 18;
        break;
      }
      if (!found && strncmp(*s, "HOME=", 5) == 0 && is_container_home(*s + 5)) found = *s + 5;
    }
    if (found) snprintf(spawn_container, sizeof spawn_container, "%s", found);
  }

  int32_t pid;
  int slot;   // the child's task
  int pslot;  // its process table slot
  if (setexec) {
    pid = self().pid;
    slot = self().task;
    pslot = g_self;
    if (have_persona) {
      shm::Hold h(g->lock);
      adopt_persona(self(), persona);
    }
    if (spawn_sandbox) self().sandboxed = true;
    if (spawn_container[0]) {
      shm::Hold h(g->lock);
      shm::Hold ch(self().container_lock);
      snprintf(self().container, sizeof self().container, "%s", spawn_container);
      self().has_container.store(true, std::memory_order_release);
    }
  } else {
    if (guest_sigchld_autoreap()) reap_auto_reaped_children();
    shm::Hold h(g->lock);
    pslot = -1;
    for (int k = 0; k < kMaxProcs; ++k)
      if (!g->procs[k].used && !g->procs[k].cleanup_pending) { pslot = k; break; }
    if (pslot < 0) return trap::Sys::fail(d::EAGAIN_);
    pid = g->next_pid++;
    slot = ipc::task_create_for_spawn(pid, self().task);
    if (slot < 0) return trap::Sys::fail(d::EAGAIN_);
    Proc& p = g->procs[pslot];
    memset(static_cast<void*>(&p), 0, sizeof p);
    p.used = true;
    p.pid = pid;
    p.ppid = self().pid;
    p.parent_slot = g_self;
    p.pgid = self().pgid ? self().pgid : kProcessGroup;
    p.sid = self().sid ? self().sid : kProcessGroup;
    p.host_pgid = self().host_pgid;
    p.cred = self().cred;
    p.persona = self().persona;
    p.asid = self().asid ? self().asid : 100000;
    p.coalition_id[0] = spawn_coal[0] ? spawn_coal[0] : (self().coalition_id[0] ? self().coalition_id[0] : 1);
    p.coalition_id[1] = spawn_coal[1] ? spawn_coal[1] : (self().coalition_id[1] ? self().coalition_id[1] : 2);
    p.start_abstime = commpage::absolute_time();
    const char* cur_cwd = path::cwd();
    snprintf(p.cwd, sizeof p.cwd, "%s", (cur_cwd && cur_cwd[0]) ? cur_cwd : "/");
    p.sandboxed = self().sandboxed || spawn_sandbox;
    if (spawn_container[0]) {
      snprintf(p.container, sizeof p.container, "%s", spawn_container);
    } else {
      shm::Hold ch(self().container_lock);
      memcpy(p.container, self().container, sizeof p.container);
    }
    p.has_container.store(p.container[0] != '\0', std::memory_order_release);
    if (have_persona) adopt_persona(p, persona);
    self().forks++;
    shm::wake_all(&g->events);
    p.task = slot;
    p.suspend_count = (flags & 0x80) ? 1 : 0;  // POSIX_SPAWN_START_SUSPENDED
    p.suspended_spawn = (flags & 0x80) != 0;
    p.spawn_pending = p.suspended_spawn || want_setpgroup;
    snprintf(p.path, sizeof p.path, "%s", spawn_path);
    set_comm(p, spawn_path);
  }
  if (!setexec) ipc::set_task_comm(slot, spawn_path);

  // Port actions: special ports for the child (TASK_BOOTSTRAP_PORT, ...).
  if (pa) {
    int count;
    memcpy(&count, reinterpret_cast<uint8_t*>(pa) + 4, 4);
    for (int i = 0; i < count && i < 4096; ++i) {  // a job with many services has hundreds (watch ports)
      const uint8_t* act = reinterpret_cast<const uint8_t*>(pa) + 8 + i * 24;
      int type, which;
      uint32_t port;
      memcpy(&type, act, 4);
      memcpy(&port, act + 8, 4);
      memcpy(&which, act + 20, 4);
      ILOG(kLoad, "posix_spawn %s: port action type %d port %#x which %d", gpath, type, port, which);
      if (type == 0) ipc::special_port_set(slot, which, port);          // PSPA_SPECIAL
      else if (type == 2) {                                             // PSPA_AU_SESSION
        uint64_t asid = 0;
        shm::Hold h(g->lock);
        if (ipc::kobject_of(port, &asid) == mig::Kobj::kAuditSession && asid)
          g->procs[pslot].asid = static_cast<int32_t>(asid);
      } else if (type == 4) ipc::registered_set(slot, which, port);     // PSPA_REGISTERED_PORTS
      else ILOG(kMissing, "posix_spawn port action type %d", type);
    }
  }

  auto finish = [&](trap::Sys result) {
    for (char** s = argv; *s; ++s) free(*s);
    for (char** s = envp; *s; ++s) free(*s);
    free(argv);
    free(envp);
    return result;
  };
  pid_t host = setexec ? 0 : fork_guest();
  if (host < 0) {
    int e = errno;
    discard_child(pslot, slot, pid);
    return finish(trap::Sys::fail(d::err(e)));
  }
  if (host > 0) {
    bool published = false;
    {
      shm::Hold h(g->lock);
      Proc& p = g->procs[pslot];
      if (p.used && p.pid == pid) {
        p.host_pid = host;
        published = true;
        kevent::watch_processes();
      }
    }
    // Notify kevent watchers of publication. The parent's child observer has
    // a separate wake below, after process group setup.
    if (published) shm::wake_all(&g->events);
    if (want_setpgroup) {
      trap::Sys pr = proc::setpgid(pid, spawn_pgroup);
      if (pr.err) {
        int32_t want_pgid = spawn_pgroup ? spawn_pgroup : pid;
        if (proc::pgid_of(pid) != want_pgid) {
          ::kill(host, SIGKILL);
          {
            shm::Hold h(g->lock);
            Proc& child = g->procs[pslot];
            child.auto_collect = true;
            child.spawn_pending = false;
          }
          shm::wake_all(&self().child_events);
          return finish(pr);
        }
      }
    }
    Proc& child = g->procs[pslot];
    if (flags & 0x80) {
      if (int error = await_suspended_image(child, host, std::chrono::seconds(30)))
        return finish(trap::Sys::fail(error));
    }
    if ((flags & 0x80) || want_setpgroup) {
      shm::Hold h(g->lock);
      child.spawn_pending = false;
    }
    shm::wake_all(&self().child_events);
    if (a[0]) memcpy(reinterpret_cast<void*>(a[0]), &pid, 4);
    ILOG(kTrap, "  posix_spawn %s -> pid %d (host %d, task %d)", gpath, pid, host, slot);
    return finish(trap::Sys::ok());
  }

  // Child (or exec in place).
  if (!setexec) {
    g_self = pslot;
    claim_reservation_or_exit(pslot, pid);
    ipc::become_task(slot);
    threads::reset_after_fork();
    g_ending.store(0, std::memory_order_relaxed);  // (another thread of the parent's may have begun to end it)
    kevent::reset_after_fork();
    gpu::reset_after_fork();
    iosurface::reset_after_fork();
    iokit::reset_after_fork();
    trap::reset_sync_after_fork();
    guest_signals_on_fork(current_thread());
    trap::necp_reset(trap::NecpReset::Spawn);
  } else {
    // Collapse any per-thread __pthread_chdir into the process cwd before PSFA_CHDIR runs.
    path::fork_child();
    set_cwd(path::process_cwd());
  }
  // File actions (copied and validated in the parent before fork/exec).
  bool keep[1025] = {};
  const size_t fa_count = fa_actions.size() / 1040;
  for (size_t i = 0; i < fa_count; ++i) {
    const uint8_t* act = fa_actions.data() + i * 1040;
    int type, fd;
    memcpy(&type, act, 4);
    memcpy(&fd, act + 4, 4);
    if (type >= 0 && type <= 3 &&
        (fileport::is_endpoint(fd) || is_image_fd(fd) || gpu::is_host_pidfd(fd))) continue;
    if (type == 2) {
      int nfd;
      memcpy(&nfd, act + 8, 4);
      if (fileport::is_endpoint(nfd) || is_image_fd(nfd) || gpu::is_host_pidfd(nfd)) continue;
      if (nfd >= 0 && nfd < 1024) keep[nfd] = true;
    } else if (fd >= 0 && fd < 1024 && type != 1) keep[fd] = true;
    // POSIX_SPAWN_SETEXEC keeps this process's kevent state (no reset_after_fork): drop
    // the old socket or kqueue association on close or replacement.
    if (type == 1) {
      if (setexec) kevent::fd_gone(fd);
      trap::net_fd_closed(fd);
    }
    switch (type) {
      case 0: {  // OPEN
        int oflag;
        uint16_t mode;
        memcpy(&oflag, act + 8, 4);
        memcpy(&mode, act + 12, 2);
        char hp[path::kMax];
        const char* raw_open = reinterpret_cast<const char*>(act + 14);
        const size_t open_len = strnlen(raw_open, 1024);
        if (open_len < 1024) {
          char gpth[1024];
          memcpy(gpth, raw_open, open_len);
          gpth[open_len] = 0;
          if (path::resolve(gpth, !(oflag & (d::O_NOFOLLOW_ | d::O_SYMLINK_)), hp) == 0) {
            int lflags = d::open_flags_to_linux(oflag, hp);
            if (path::has_nofollow_prefix(gpth)) lflags |= O_NOFOLLOW;
            int nfd = trap::spawn_open(hp, lflags, mode);
            if (nfd >= 0 && nfd != fd) {
              if (trap::replace_guest_slot(nfd, fd, 0) >= 0) {
                if (setexec) kevent::fd_gone(fd);
                trap::net_fd_closed(fd);
              }
              close(nfd);
            }
          }
        }
        break;
      }
      case 1: trap::close_guest_slot(fd); break;                                      // CLOSE
      case 2: {  // DUP2
        int nfd;
        memcpy(&nfd, act + 8, 4);
        if (trap::replace_guest_slot(fd, nfd, 0) >= 0 && fd != nfd) {
          if (setexec) kevent::fd_duplicated(fd, nfd);
          trap::net_fd_closed(nfd);
          trap::necp_duplicated(fd, nfd);
        }
        break;
      }
      case 3: { int fl = fcntl(fd, F_GETFD); if (fl >= 0) fcntl(fd, F_SETFD, fl & ~FD_CLOEXEC); break; }
      case 5: {  // CHDIR
        const char* raw_dir = reinterpret_cast<const char*>(act + 8);
        const size_t len = strnlen(raw_dir, 1024);
        if (len > 0 && len < 1024) {
          char dir[1024];
          memcpy(dir, raw_dir, len);
          dir[len] = 0;
          if (path::chdir(dir) == 0) set_cwd(path::process_cwd());
        }
        break;
      }
      default: ILOG(kMissing, "posix_spawn file action %d", type); break;
    }
  }
  // exec_image() does not return, so release the host heap snapshot before entering it.
  std::vector<uint8_t>().swap(fa_actions);
  if (flags & 0x4000) {  // CLOEXEC_DEFAULT: descriptors no action named are closed
    for (int fd = 0; fd < 1024; ++fd)
      if (!keep[fd] && fd != kLogFd) {
        if (setexec) kevent::fd_gone(fd);
        trap::net_fd_closed(fd);
        trap::close_guest_slot(fd);
      }
  }
  if (flags & 0x400) (void)proc::setsid();  // POSIX_SPAWN_SETSID
  else if (want_setpgroup && !setexec) (void)proc::setpgid(0, spawn_pgroup);  // also set by the parent
  if (flags & 0x04) {  // POSIX_SPAWN_SETSIGDEF: reset specified signals to SIG_DFL
    guest_signals_reset_default(sigdefault);
  }
  if (flags & 0x08) {  // POSIX_SPAWN_SETSIGMASK: apply signal mask
    guest_signals_set_mask(current_thread(), sigmask);
  }
  if (spawn_proc_type) g_proc_type = spawn_proc_type;
  trap::necp_reset(trap::NecpReset::Exec);
  exec_image_impl(gpath, gpath, argv, envp, setexec);
}

// fork(): the child is a copy of this process (the host's fork) with only the calling
// thread, as a new task with an empty port space that inherits the special ports.
// Returns the child's pid and 0 to the parent, and (anything, 1) to the child.
trap::Sys fork() {
  if (!may_fork()) return trap::Sys::fail(d::EPERM_);
  if (int err = start_reaper()) return trap::Sys::fail(err);
  if (guest_sigchld_autoreap()) reap_auto_reaped_children();
  int32_t pid;
  int slot, pslot = -1;
  {
    shm::Hold h(g->lock);
    for (int k = 0; k < kMaxProcs; ++k)
      if (!g->procs[k].used && !g->procs[k].cleanup_pending) { pslot = k; break; }
    if (pslot < 0) return trap::Sys::fail(d::EAGAIN_);
    pid = g->next_pid++;
    slot = ipc::task_create_for_spawn(pid, self().task, /*inherit_vm=*/true);
    if (slot < 0) return trap::Sys::fail(d::EAGAIN_);
    Proc& p = g->procs[pslot];
    memset(static_cast<void*>(&p), 0, sizeof p);
    p.used = true;
    p.pid = pid;
    p.ppid = self().pid;
    p.parent_slot = g_self;
    p.pgid = self().pgid ? self().pgid : kProcessGroup;
    p.sid = self().sid ? self().sid : kProcessGroup;
    p.host_pgid = self().host_pgid;
    p.cred = self().cred;
    p.persona = self().persona;
    p.asid = self().asid ? self().asid : 100000;
    p.coalition_id[0] = self().coalition_id[0] ? self().coalition_id[0] : 1;
    p.coalition_id[1] = self().coalition_id[1] ? self().coalition_id[1] : 2;
    p.start_abstime = commpage::absolute_time();
    const char* cur_cwd = path::cwd();
    snprintf(p.cwd, sizeof p.cwd, "%s", (cur_cwd && cur_cwd[0]) ? cur_cwd : "/");
    p.sandboxed = self().sandboxed;
    p.sandbox_bypass = self().sandbox_bypass;
    {
      shm::Hold ch(self().container_lock);
      memcpy(p.container, self().container, sizeof p.container);
    }
    p.has_container.store(p.container[0] != '\0', std::memory_order_release);
    p.task = slot;
    snprintf(p.path, sizeof p.path, "%s", self().path);
    p.dyld = self().dyld;
    p.image = self().image;  // the same image, and the descriptor on it is inherited
    memcpy(p.comm, self().comm, sizeof p.comm);
    self().forks++;
    shm::wake_all(&g->events);
  }
  pid_t host = fork_guest();
  if (host < 0) {
    int e = errno;
    discard_child(pslot, slot, pid);
    return trap::Sys::fail(d::err(e));
  }
  if (host > 0) {
    {
      shm::Hold h(g->lock);
      Proc& p = g->procs[pslot];
      if (p.used && p.pid == pid) {
        p.host_pid = host;
        kevent::watch_processes();
      }
    }
    shm::wake_all(&self().child_events);
    ILOG(kTrap, "  fork -> pid %d (host %d, task %d)", pid, host, slot);
    return trap::Sys::ok(static_cast<uint64_t>(pid), 0);
  }
  g_self = pslot;
  claim_reservation_or_exit(pslot, pid);
  ipc::become_task(slot);
  threads::reset_after_fork();
  g_ending.store(0, std::memory_order_relaxed);  // (another thread of the parent's may have begun to end it)
  kevent::reset_after_fork();
  gpu::reset_after_fork();
  iosurface::reset_after_fork();
  iokit::reset_after_fork();
  trap::reset_sync_after_fork();
  iosurface::finish_fork_cleanup();
  if (ThreadHost* th = current_thread()) {
    th->host_tid = static_cast<int32_t>(gettid());
    th->thread_port = ipc::kobject_port(mig::Kobj::kThread, 0);
    th->reply_port = 0;
    guest_signals_on_fork(th);
    th->thread_port_key = ipc::kobject_key(th->thread_port, mig::Kobj::kThread);
  }
  trap::necp_reset(trap::NecpReset::Fork);
  return trap::Sys::ok(static_cast<uint64_t>(pid), 1);
}

static void prepare_exec_replace() {
  // Other threads of the old image end with it (exec keeps only the calling thread).
  stay_if_ending();
  threads::kill_others();
  threads::reset_after_fork();
  kevent::reset_after_exec();
  gpu::reset_after_fork();
  iosurface::reset_after_fork();
  iokit::reset_after_fork();
  trap::reset_sync_after_fork();
  trap::necp_reset(trap::NecpReset::Exec);
}

// execve(path, argv, envp)
trap::Sys execve(trap::Ctx& c, const uint64_t* a) {
  char hpath[path::kMax], canonical[path::kMax];
  const char* gpath = reinterpret_cast<const char*>(a[0]);
  char invoked[path::kMax];
  snprintf(invoked, sizeof invoked, "%s", gpath);
  if (int e = path::resolve(gpath, true, hpath, canonical)) return trap::Sys::fail(e);
  if (access(hpath, X_OK) != 0) return trap::Sys::fail(d::err(errno));
  if (!trap::begin_open_exec()) return trap::Sys::fail(d::EBUSY_);
  char** argv = copy_strings(a[1]);
  const char* added[18];
  const int nadded = guest_env(canonical, added);
  char** envp = copy_strings(a[2], added, nadded);
  prepare_exec_replace();
  exec_image_impl(canonical, invoked, argv, envp, true);
}

void exec_replace(const char* gpath_in, const char* const* argv) {
  char hpath[path::kMax], canonical[path::kMax];
  if (path::resolve(gpath_in, true, hpath, canonical) != 0) snprintf(canonical, sizeof canonical, "%s", gpath_in);
  const char* env[20];
  int n = 0;
  env[n++] = "PATH=/usr/bin:/bin:/usr/sbin:/sbin";
  n += guest_env(canonical, env + n);
  env[n] = nullptr;
  prepare_exec_replace();
  exec_image_impl(canonical, gpath_in, argv, env, true);
}

// The identity the calling thread has assumed (settid), if any: that of the process whose
// pid is t_assumed_by. A fork's child (another pid) acts as its process again: XNU takes
// the child's credentials from the process, not from the forking thread.
static thread_local int32_t t_assumed_by;  // 0: none
static thread_local Cred t_cred;

static bool assumed() { return t_assumed_by && t_assumed_by == self().pid; }

Cred& cred() { return assumed() ? t_cred : self().cred; }

bool set_ids(bool gid, idroid::cred::Which which, uint32_t a, uint32_t b, Cred* result) {
  // Serialize the decision and commit with other setters and fork's credential snapshot.
  shm::Hold h(g->lock);
  Cred& cr = cred();
  uint32_t& real = gid ? cr.rgid : cr.ruid;
  uint32_t& eff = gid ? cr.egid : cr.euid;
  uint32_t& saved = gid ? cr.svgid : cr.svuid;
  idroid::cred::Ids ids{real, eff, saved};
  if (!idroid::cred::set_ids(ids, which, a, b, cr.euid == 0)) return false;
  if (real != ids.real) real = ids.real;
  if (eff != ids.eff) eff = ids.eff;
  if (saved != ids.saved) saved = ids.saved;
  *result = cr;
  return true;
}

bool assumed_identity() { return assumed(); }

int assume_identity(uint32_t uid, uint32_t gid) {
  shm::Hold h(g->lock);
  if (self().cred.euid != 0) return d::EPERM_;
  if (uid == kAuthIdNone) {
    if (!assumed()) return d::EPERM_;
    t_assumed_by = 0;
    return 0;
  }
  if (assumed()) return d::EPERM_;
  t_cred = {uid, uid, uid, gid, gid, gid};
  t_cred.sugid = self().cred.sugid;
  t_assumed_by = self().pid;
  return 0;
}

// The Sandbox policy. Profiles are not evaluated here, so nothing is ever denied; what is
// kept is whether a process has had one applied, which programs ask about themselves
// (sandbox_check with no operation) and some insist on.
void set_sandboxed() { self().sandboxed = true; }

bool sandboxed(int32_t pid) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  // On the phone, locationd needs LaunchServices' store to resolve the apps in its
  // authorization registry. ikernel models a profile as one bit. Reporting that bit
  // to lsd here makes it refuse the mapping (-54), so even granted clients have no
  // effective registration. Model the store access for this pair only. locationd
  // still sees its own profile and decides each client's location authorization.
  if (p && identity::phone() && !strcmp(self().path, "/usr/libexec/lsd") &&
      !strcmp(p->path, "/usr/libexec/locationd"))
    return false;
  return p && p->sandboxed;
}

void set_sandbox_bypass(bool bypass) {
  if (!g) return;
  shm::Hold h(g->lock);
  self().sandbox_bypass = bypass;
}

bool sandbox_bypass_of_pid(int32_t pid) {
  if (!g) return false;
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid ? pid : self().pid);
  return p && p->sandbox_bypass;
}

bool tweak_injected(int32_t pid) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  return p && p->tweak_injected;
}

bool set_container(int32_t pid, const char* path) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid ? pid : self().pid);
  if (!p) return false;
  shm::Hold ch(p->container_lock);
  if (path && path[0]) {
    snprintf(p->container, sizeof p->container, "%s", path);
    p->has_container.store(true, std::memory_order_release);
  } else {
    p->container[0] = 0;
    p->has_container.store(false, std::memory_order_release);
  }
  return true;
}

void issue_container(int32_t pid, const char* path) {
  if (pid <= 0 || path[0] != '/' || strlen(path) >= sizeof(Proc::pending_container)) return;
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (p) snprintf(p->pending_container, sizeof p->pending_container, "%s", path);
}

void consume_container(const char* path) {
  shm::Hold h(g->lock);
  Proc& p = self();
  if (!p.pending_container[0] || strcmp(path, p.pending_container)) return;
  shm::Hold ch(p.container_lock);
  snprintf(p.container, sizeof p.container, "%s", p.pending_container);
  p.has_container.store(p.container[0] != '\0', std::memory_order_release);
  p.pending_container[0] = 0;
}

bool has_container() { return g && self().has_container.load(std::memory_order_acquire); }

bool self_container(char* out, size_t cap) {
  if (!out || cap == 0) return false;
  out[0] = '\0';
  if (!g) return false;
  Proc& p = self();
  if (!p.has_container.load(std::memory_order_acquire)) return false;
  shm::Hold ch(p.container_lock);
  if (!p.container[0]) return false;
  snprintf(out, cap, "%s", p.container);
  return true;
}

bool container_of_pid(int32_t pid, char* out, size_t cap) {
  if (!out || cap == 0) return false;
  out[0] = '\0';
  if (!g) return false;
  if (pid == 0 || pid == self().pid) return self_container(out, cap);
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (!p) return false;
  shm::Hold ch(p->container_lock);
  if (!p->container[0]) return false;
  snprintf(out, cap, "%s", p->container);
  return true;
}

uint32_t persona_of_pid(int32_t pid) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (!p) return kNoPersona;
  if (p->persona == kNoPersona && identity::watch()) return kSystemPersona;
  return p->persona;
}

int32_t asid() {
  int32_t v = __atomic_load_n(&self().asid, __ATOMIC_RELAXED);
  return v ? v : 100000;
}

void set_asid(int32_t id) {
  shm::Hold h(g->lock);
  __atomic_store_n(&self().asid, id ? id : 100000, __ATOMIC_RELAXED);
}

int32_t asid_of_pid(int32_t pid) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  return (p && p->asid) ? p->asid : 100000;
}

bool audit_session_in_use(int32_t asid) {
  // Same process -> IPC order as spawn. A port handed to a child must
  // never disappear between the port lookup and publication in the child.
  shm::Hold h(g->lock);
  for (const auto& p : g->procs)
    if (p.used && p.asid == asid) return true;
  return ipc::audit_session_has_port(asid);
}

bool cred_of_pid(int32_t pid, Cred* out) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (!p) return false;
  *out = p->cred;
  return true;
}

int host_pids(int32_t* out, int cap) {
  shm::Hold h(g->lock);
  int n = 0;
  for (auto& p : g->procs)
    if (p.used && !p.exited && p.host_pid > 0 && n < cap) out[n++] = p.host_pid;
  return n;
}

int guest_pids(int32_t (&out)[kMaxProcs]) {
  shm::Hold h(g->lock);
  int n = 0;
  for (auto& p : g->procs)
    if (p.used && !p.exited && p.host_pid > 0) out[n++] = p.pid;
  return n;
}

int filter_pids(int type, uint32_t arg, int32_t (&out)[kMaxProcs]) {
  shm::Hold h(g->lock);
  int n = 0;
  for (auto& p : g->procs) {
    if (!p.used || p.exited || p.host_pid <= 0) continue;
    bool ok = false;
    switch (type) {
      case 1: ok = true; break;                                  // PROC_ALL_PIDS
      case 2: ok = static_cast<uint32_t>(p.pgid) == arg; break;  // PROC_PGRP_ONLY
      case 4: ok = p.cred.euid == arg; break;                    // PROC_UID_ONLY
      case 5: ok = p.cred.ruid == arg; break;                    // PROC_RUID_ONLY
      case 6: ok = static_cast<uint32_t>(p.ppid) == arg; break;  // PROC_PPID_ONLY
      default: ok = (p.pid == self().pid); break;
    }
    if (ok) out[n++] = p.pid;
  }
  return n;
}

// Sum non-PROT_NONE mappings inside [vm::kGuestLo, vm::guest_hi()) so virtual memory
// metrics reflect guest allocations rather than ikernel's PROT_NONE reservation.
uint64_t guest_vsize(int host_pid) {
  if (host_pid <= 0) return 0;
  char path[64];
  path::format_proc_pid(path, sizeof path, host_pid, "/maps");
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return 0;
  const uint64_t ghi = vm::guest_hi();
  uint64_t total = 0;
  memobj::MapsReader reader(0, vm::kGuestLo, ghi);
  char chunk[4096];
  bool done = false;
  while (!done) {
    ssize_t got = read(fd, chunk, sizeof chunk);
    if (got < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (got == 0) break;
    done = reader.take_all(chunk, static_cast<size_t>(got),
                           [&](uint64_t lo, uint64_t hi, uint64_t, int, bool) {
                             uint64_t b = hi > ghi ? ghi : hi;
                             if (b > lo) total += b - lo;
                           });
  }
  close(fd);
  return total;
}

// Host page sizes vary. /proc reports KiB, while Mach and libproc use bytes.
// Charge anonymous memory (including swapped pages) to the task, excluding
// shared file mappings such as the dyld cache from its footprint.
bool memory(int host_pid, Memory& out, bool want_vsize) {
  if (host_pid <= 0) return false;
  char path[64], line[256];
  path::format_proc_pid(path, sizeof path, host_pid, "/status");
  FILE* f = fopen(path, "re");
  if (!f) return false;
  out = {};
  uint64_t host_vmsize = 0;
  while (fgets(line, sizeof line, f)) {
    char key[40];
    unsigned long long val;
    if (sscanf(line, "%39s %llu", key, &val) != 2) continue;
    if (!strcmp(key, "VmSize:")) host_vmsize = val * 1024;
    else if (!strcmp(key, "VmRSS:")) out.resident = val * 1024;
    else if (!strcmp(key, "VmHWM:")) out.peak = val * 1024;
    else if (!strcmp(key, "RssAnon:")) out.anon = val * 1024;
    else if (!strcmp(key, "RssFile:")) out.file = val * 1024;
    else if (!strcmp(key, "VmLck:")) out.locked = val * 1024;
    else if (!strcmp(key, "VmSwap:")) out.swap = val * 1024;
    else if (!strcmp(key, "voluntary_ctxt_switches:") || !strcmp(key, "nonvoluntary_ctxt_switches:"))
      out.csw += val;
  }
  fclose(f);
  if (!host_vmsize && !out.resident) return false;
  if (want_vsize) {
    uint64_t gv = guest_vsize(host_pid);
    out.size = gv ? gv : out.resident;
  }
  return true;
}

void set_cwd(const char* guest_cwd) {
  if (!g || !guest_cwd || !guest_cwd[0]) return;
  shm::Hold h(g->lock);
  snprintf(self().cwd, sizeof self().cwd, "%s", guest_cwd);
}

bool cwd_of(int32_t pid, char* out, size_t cap) {
  if (!g || !out || !cap) return false;
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (!p || p->exited) return false;
  snprintf(out, cap, "%s", p->cwd[0] ? p->cwd : "/");
  return true;
}

DiskIO disk_io(int host_pid) {
  DiskIO io{};
  if (host_pid <= 0) return io;
  char path[64], line[128];
  path::format_proc_pid(path, sizeof path, host_pid, "/io");
  FILE* f = fopen(path, "re");
  if (!f) return io;
  while (fgets(line, sizeof line, f)) {
    unsigned long long bytes;
    if (sscanf(line, "read_bytes: %llu", &bytes) == 1) io.read = bytes;
    if (sscanf(line, "write_bytes: %llu", &bytes) == 1) io.written = bytes;
  }
  fclose(f);
  return io;
}

int32_t host_pid_of(int32_t pid) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  return (p && !p->exited) ? p->host_pid : -1;
}

bool coalition_of_pid(int32_t pid, uint64_t (&ids)[2]) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (!p || p->exited) return false;
  ids[0] = p->coalition_id[0] ? p->coalition_id[0] : 1;
  ids[1] = p->coalition_id[1] ? p->coalition_id[1] : 2;
  return true;
}

// The type a coalition id carries here: kCoalitionResource or kCoalitionJetsam, -1 when no live
// process is in it.
int coalition_type_of(uint64_t cid) {
  if (!cid) return -1;
  shm::Hold h(g->lock);
  int type = -1;
  for (const auto& p : g->procs) {
    if (!p.used || p.exited || p.host_pid <= 0) continue;
    if (p.coalition_id[0] && p.coalition_id[0] == cid) type = kCoalitionResource;
    if (p.coalition_id[1] && p.coalition_id[1] == cid) return kCoalitionJetsam;
  }
  return type;
}

// coalition_policy_set(cid, flavor, value): set a jetsam coalition's Darwin-background policy,
// which XNU applies to its tasks. Nothing here throttles tasks by coalition, so the policy is
// only recorded as asked; the answer is the errno a system without the feature gives: ESRCH where
// no process is in the coalition, ENOTSUP where it is a resource coalition, and EINVAL where the
// flavor or the value is not one of the two the call knows.
int coalition_policy_set(uint64_t cid, uint32_t flavor, uint32_t value) {
  int type = coalition_type_of(cid);
  if (type < 0) return ESRCH;
  if (type != kCoalitionJetsam) return ENOTSUP;
  if (flavor != kCoalitionPolicySuppress) return EINVAL;
  if (value > kCoalitionPolicySuppressDarwinBg) return EINVAL;
  ILOG(kLoad, "coalition policy %u for coalition %llu from pid %d", value,
       static_cast<unsigned long long>(cid), self().pid);
  return 0;
}

int list_coalitions(int type, bool own_only, uint32_t euid, CoalitionEntry* out, int max_out) {
  shm::Hold h(g->lock);
  CoalitionEntry found[kMaxProcs * 2];
  int n = 0;
  auto add = [&](uint64_t id, uint32_t t) {
    if (!id) return;
    for (int i = 0; i < n; ++i) {
      if (found[i].id == id && found[i].type == t) {
        found[i].tasks++;
        return;
      }
    }
    if (n < kMaxProcs * 2) found[n++] = {id, t, 1};
  };
  for (const auto& p : g->procs) {
    if (!p.used || p.exited || p.host_pid <= 0) continue;
    if (own_only && p.cred.euid != euid && p.pid != self().pid) continue;
    if (type < 0 || type == 0) add(p.coalition_id[0] ? p.coalition_id[0] : 1, 0);
    if (type < 0 || type == 1) add(p.coalition_id[1] ? p.coalition_id[1] : 2, 1);
  }
  if (out && max_out > 0) {
    int copy = n < max_out ? n : max_out;
    memcpy(out, found, copy * sizeof(CoalitionEntry));
  }
  return n;
}

int coalition_pids(uint64_t cid, bool own_only, uint32_t euid, int32_t* out, int max_out, bool* exists_any) {
  shm::Hold h(g->lock);
  int n = 0;
  bool any = false;
  for (const auto& p : g->procs) {
    if (!p.used || p.exited || p.host_pid <= 0) continue;
    uint64_t r = p.coalition_id[0] ? p.coalition_id[0] : 1;
    uint64_t j = p.coalition_id[1] ? p.coalition_id[1] : 2;
    if (r == cid || j == cid) {
      any = true;
      if (own_only && p.cred.euid != euid && p.pid != self().pid) continue;
      if (out && n < max_out) out[n] = p.pid;
      ++n;
    }
  }
  if (exists_any) *exists_any = any;
  return n;
}

void record_net(bool tcp, bool send, bool loopback, uint64_t bytes, uint64_t packets) {
  if (!g) return;
  auto& t = g->transfers;
  if (loopback) {
    (send ? t.lo_sent : t.lo_received).fetch_add(bytes, std::memory_order_relaxed);
    (send ? t.lo_packets_out : t.lo_packets_in).fetch_add(packets, std::memory_order_relaxed);
  } else {
    (send ? t.sent : t.received).fetch_add(bytes, std::memory_order_relaxed);
    (send ? t.packets_out : t.packets_in).fetch_add(packets, std::memory_order_relaxed);
  }
  Proc& p = self();
  if (tcp) {
    __atomic_fetch_add(send ? &p.tcp_tx_bytes : &p.tcp_rx_bytes, bytes, __ATOMIC_RELAXED);
    __atomic_fetch_add(send ? &p.tcp_tx_packets : &p.tcp_rx_packets, packets, __ATOMIC_RELAXED);
  } else {
    __atomic_fetch_add(send ? &p.udp_tx_bytes : &p.udp_rx_bytes, bytes, __ATOMIC_RELAXED);
    __atomic_fetch_add(send ? &p.udp_tx_packets : &p.udp_rx_packets, packets, __ATOMIC_RELAXED);
  }
}

int snapshot_net(NetSnapshot* out, int max_out) {
  if (!g || max_out <= 0) return 0;
  shm::Hold h(g->lock);
  int n = 0;
  for (const auto& p : g->procs) {
    if (!p.used || p.exited || p.host_pid <= 0) continue;
    uint64_t trxb = __atomic_load_n(&p.tcp_rx_bytes, __ATOMIC_RELAXED);
    uint64_t ttxb = __atomic_load_n(&p.tcp_tx_bytes, __ATOMIC_RELAXED);
    uint64_t urxb = __atomic_load_n(&p.udp_rx_bytes, __ATOMIC_RELAXED);
    uint64_t utxb = __atomic_load_n(&p.udp_tx_bytes, __ATOMIC_RELAXED);
    if (!(trxb | ttxb | urxb | utxb)) continue;
    if (n >= max_out) break;
    auto& s = out[n++];
    s.pid = p.pid;
    s.uid = p.cred.euid;
    memcpy(s.comm, p.comm, sizeof s.comm);
    s.tcp_rx_bytes = trxb;
    s.tcp_tx_bytes = ttxb;
    s.tcp_rx_packets = __atomic_load_n(&p.tcp_rx_packets, __ATOMIC_RELAXED);
    s.tcp_tx_packets = __atomic_load_n(&p.tcp_tx_packets, __ATOMIC_RELAXED);
    s.udp_rx_bytes = urxb;
    s.udp_tx_bytes = utxb;
    s.udp_rx_packets = __atomic_load_n(&p.udp_rx_packets, __ATOMIC_RELAXED);
    s.udp_tx_packets = __atomic_load_n(&p.udp_tx_packets, __ATOMIC_RELAXED);
  }
  return n;
}

uint64_t start_abstime_of(int32_t pid) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  return (p && !p->exited) ? p->start_abstime : 0;
}

trap::Sys setsid() {
  pid_t r = ::setsid();
  if (r < 0) {
    // Allow best-effort fallback only when the first guest process (pid 1) inherited host
    // process-group leadership from its launcher; real forked children get POSIX EPERM if
    // already a process group leader.
    shm::Hold h(g->lock);
    if (self().pid != 1 && self().pgid == self().pid) return trap::Sys::fail(d::EPERM_);
    self().sid = self().pid;
    self().pgid = self().pid;
    self().host_pgid = static_cast<int32_t>(::getpgrp());
    return trap::Sys::ok(static_cast<uint64_t>(self().pid));
  }
  shm::Hold h(g->lock);
  self().sid = self().pid;
  self().pgid = self().pid;
  self().host_pgid = static_cast<int32_t>(r);
  return trap::Sys::ok(static_cast<uint64_t>(self().pid));
}

trap::Sys getsid(int32_t gpid) {
  if (gpid < 0) return trap::Sys::fail(d::EINVAL_);
  shm::Hold h(g->lock);
  Proc* p = by_pid(gpid ? gpid : self().pid);
  if (!p || p->exited) return trap::Sys::fail(d::ESRCH_);
  return trap::Sys::ok(static_cast<uint64_t>(p->sid ? p->sid : kProcessGroup));
}

trap::Sys setpgid(int32_t gpid, int32_t gpgid) {
  if (gpid < 0 || gpgid < 0) return trap::Sys::fail(d::EINVAL_);
  int32_t target_gpid = gpid ? gpid : self().pid;
  int32_t target_gpgid = gpgid ? gpgid : target_gpid;
  pid_t target_hpid = -1;
  pid_t target_hpgid = -1;
  {
    shm::Hold h(g->lock);
    Proc* target = by_pid(target_gpid);
    if (!target || target->exited) return trap::Sys::fail(d::ESRCH_);
    // The first guest process can lead a session without leading its host's.
    if (target->sid == target->pid) return trap::Sys::fail(d::EPERM_);
    target_hpid = target->host_pid;
    if (target_gpgid == target_gpid) {
      target_hpgid = target->host_pid;
    } else {
      for (const auto& p : g->procs) {
        if (p.used && !p.exited && p.pgid == target_gpgid && p.sid == target->sid && p.host_pgid > 0) {
          target_hpgid = p.host_pgid;
          break;
        }
      }
      if (target_hpgid <= 0) {
        Proc* leader = by_pid(target_gpgid);
        if (leader && !leader->exited && leader->sid == target->sid && leader->host_pid > 0)
          target_hpgid = leader->host_pid;
      }
      if (target_hpgid <= 0) return trap::Sys::fail(d::EPERM_);
    }
  }
  if (::setpgid(target_hpid, target_hpgid) != 0) return trap::Sys::fail(d::err(errno));
  shm::Hold h(g->lock);
  if (Proc* target = by_pid(target_gpid)) {
    target->pgid = target_gpgid;
    target->host_pgid = static_cast<int32_t>(target_hpgid);
  }
  return trap::Sys::ok();
}

trap::Sys getpgid(int32_t gpid) {
  if (gpid < 0) return trap::Sys::fail(d::EINVAL_);
  shm::Hold h(g->lock);
  Proc* p = by_pid(gpid ? gpid : self().pid);
  if (!p || p->exited) return trap::Sys::fail(d::ESRCH_);
  return trap::Sys::ok(static_cast<uint64_t>(p->pgid ? p->pgid : kProcessGroup));
}

int32_t pgid_of(int32_t gpid) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(gpid ? gpid : self().pid);
  return (p && p->pgid) ? p->pgid : kProcessGroup;
}

int32_t host_pgid_of_guest(int32_t guest_pgid) {
  if (guest_pgid <= 0) return -1;
  shm::Hold h(g->lock);
  for (const auto& p : g->procs)
    if (p.used && !p.exited && p.pgid == guest_pgid && p.host_pgid > 0) return p.host_pgid;
  Proc* leader = by_pid(guest_pgid);
  if (leader && !leader->exited && leader->host_pid > 0) return leader->host_pid;
  return -1;
}

int32_t guest_pgid_of_host(int32_t host_pgid) {
  if (host_pgid <= 0) return kProcessGroup;
  shm::Hold h(g->lock);
  for (const auto& p : g->procs)
    if (p.used && !p.exited && p.host_pgid == host_pgid && p.pgid > 0) return p.pgid;
  for (const auto& p : g->procs)
    if (p.used && p.host_pgid == host_pgid && p.pgid > 0) return p.pgid;
  if (Proc* leader = by_host_pid(host_pgid)) return leader->pgid ? leader->pgid : leader->pid;
  return kProcessGroup;
}

int32_t guest_pid_of(int32_t host_pid) {
  shm::Hold h(g->lock);
  Proc* p = by_host_pid(host_pid);
  return p ? p->pid : -1;
}

int32_t guest_pid_of_signal_safe(int32_t host_pid) {
  if (!g || host_pid <= 0) return -1;
  for (int i = 0; i < kMaxProcs; ++i) {
    if (!__atomic_load_n(&g->procs[i].used, __ATOMIC_ACQUIRE)) continue;
    if (__atomic_load_n(&g->procs[i].host_pid, __ATOMIC_RELAXED) == host_pid) {
      int32_t pid = __atomic_load_n(&g->procs[i].pid, __ATOMIC_RELAXED);
      if (__atomic_load_n(&g->procs[i].used, __ATOMIC_ACQUIRE) &&
          __atomic_load_n(&g->procs[i].host_pid, __ATOMIC_RELAXED) == host_pid)
        return pid;
    }
  }
  return -1;
}

bool take_child_exited() {
  return g && __atomic_exchange_n(&self().child_exited, 0, __ATOMIC_ACQ_REL) != 0;
}

namespace {
// wait4 and SIGCHLD autoreap share selection and ownership. A wildcard host
// wait could consume a failed spawn's status before its caller sees the error.
// Keep the lock across each nonblocking wait so a recycled PID cannot match.
// ru, when given, gets the reaped child's resource usage (wait4's rusage).
trap::Sys wait_child(int32_t selector, int options, int& st, ThreadHost* thread,
                     struct rusage* ru = nullptr) {
  // A silent host death (e.g. SIGTERM) can leave both the observer and
  // a wildcard waiter asleep. Keep active waits shorter than the idle scan.
  constexpr int64_t kPollNs = 50000000;
  constexpr int64_t kExitRetryNs = 50000;
  int64_t exit_retry_ns = kExitRetryNs;
  for (;;) {
    uint32_t ev = self().child_events.load(std::memory_order_acquire);
    bool live = false, exiting = false, posted = false;
    pid_t wait_host = 0;
    int slot = -1;
    int task = -1;
    int32_t pid = 0;
    pid_t host = 0;
    {
      shm::Hold h(g->lock);
      for (auto& p : g->procs) {
        if (!p.used || p.auto_collect || p.ppid != self().pid) continue;
        if (selector > 0 && p.pid != selector) continue;
        if (selector == 0 && p.pgid != self().pgid) continue;
        if (selector < -1 && p.pgid != -static_cast<int64_t>(selector)) continue;
        if (p.spawn_pending || p.host_pid <= 0) {
          live = true;
          continue;
        }
        if (g_self != 0 && !p.exited) {
          // Save the final status before a consuming syscall. Even if the
          // caller dies immediately after waitpid, pid 1 can distinguish a
          // consumed zombie from a running orphan and finish retirement.
          siginfo_t info{};
          int flags = WEXITED | WNOWAIT | WNOHANG;
          if (options & WUNTRACED) flags |= WSTOPPED;
          int r;
          do r = waitid(P_PID, p.host_pid, &info, flags);
          while (r < 0 && errno == EINTR && !guest_signal_has_pending(thread));
          if (r < 0) {
            if (errno == ECHILD) continue;
            return trap::Sys::fail(d::err(errno));
          }
          if (!info.si_pid) {
            live = true;
            exiting |= p.exit_reported;
            if (selector > 0) wait_host = p.host_pid;
            continue;
          }
          if (info.si_code == CLD_EXITED || info.si_code == CLD_KILLED || info.si_code == CLD_DUMPED) {
            if (info.si_code != CLD_EXITED)
              p.status = linux_signal_to_darwin(info.si_status) & 0x7f;
            else if (!p.exit_reported)
              p.status = (info.si_status & 0xff) << 8;
            p.readers_stopped = true;
            p.exited = true;
          }
        }
        do {
          host = ::wait4(p.host_pid, &st, WNOHANG | (options & WUNTRACED), ru);
          if (host < 0 && errno == EINTR && guest_signal_has_pending(thread))
            return trap::Sys::fail(d::EINTR_);
        } while (host < 0 && errno == EINTR);
        if (host < 0) {
          if (errno != ECHILD) return trap::Sys::fail(d::err(errno));
          continue;
        }
        if (!host) {
          live = true;
          exiting |= p.exit_reported;
          if (selector > 0) wait_host = p.host_pid;
          continue;
        }
        pid = p.pid;
        // Return a Darwin status. A guest abort can end in a normal host
        // _exit(134). The reported signal is already in Darwin numbering,
        // even when wait4 wins the race with the observer.
        if (WIFEXITED(st) && p.exit_reported && WIFSIGNALED(p.status))
          st = p.status;
        else
          st = wait_status_to_darwin(st);
        if (WIFEXITED(st) || WIFSIGNALED(st)) {
          p.readers_stopped = true;
          p.exited = true;
          p.status = st;
          posted = !p.sigchld_posted;
          slot = static_cast<int>(&p - g->procs);
          retire(p);
          task = p.task;
        }
        break;
      }
    }
    if (pid) {
      if (posted) post_signal(self_pid(), 20 /*SIGCHLD*/);
      if (task >= 0) finish_cleanup(slot, task, pid);
      if (WIFEXITED(st) || WIFSIGNALED(st)) {
        torch::release_process(host);
        shm::wake_all(&self().child_events);
        shm::wake_all(&g->events);
      }
      return trap::Sys::ok(static_cast<uint64_t>(pid));
    }
    if (!live) return trap::Sys::fail(d::ECHILD_);
    if (options & WNOHANG) return trap::Sys::ok(0);
    if (guest_signal_has_pending(thread)) return trap::Sys::fail(d::EINTR_);
    if (wait_host) {
      // A published, specific child can be waited for directly. Do not
      // consume its status here. A competing waiter may win, so recheck
      // the guest PID and collect only under the process lock above.
      siginfo_t info{};
      int flags = WEXITED | WNOWAIT;
      if (options & WUNTRACED) flags |= WSTOPPED;
      threads::BlockingGuard bg;
      if (waitid(P_PID, static_cast<id_t>(wait_host), &info, flags) < 0) {
        if (errno == EINTR && guest_signal_has_pending(thread)) return trap::Sys::fail(d::EINTR_);
        if (errno != EINTR && errno != ECHILD) return trap::Sys::fail(d::err(errno));
      }
      continue;
    }
    // on_exit wakes us just before the host makes the status waitable. There
    // may be no further wake until the observer polls. Retry promptly during
    // that gap, backing off if the child stalls while exiting.
    threads::BlockingGuard bg;
    shm::wait(&self().child_events, ev, exiting ? exit_retry_ns : kPollNs);
    if (!exiting) exit_retry_ns = kExitRetryNs;
    else if (exit_retry_ns < kPollNs) exit_retry_ns = std::min(exit_retry_ns * 2, kPollNs);
  }
}
}  // namespace

void reap_auto_reaped_children() {
  int st = 0;
  for (;;) {
    auto result = wait_child(-1, WNOHANG, st, nullptr);
    if (result.err || !result.v0) break;
  }
}

// A collected child's usage, added to what RUSAGE_CHILDREN answers as XNU's ruadd adds it:
// times and counts summed, the largest resident size kept.
void add_children_usage(const struct rusage& ru) {
  shm::Hold h(g->lock);
  struct rusage& t = self().children_ru;
  auto add_tv = [](struct timeval& to, const struct timeval& v) {
    to.tv_sec += v.tv_sec;
    to.tv_usec += v.tv_usec;
    if (to.tv_usec >= 1000000) { to.tv_sec += 1; to.tv_usec -= 1000000; }
  };
  add_tv(t.ru_utime, ru.ru_utime);
  add_tv(t.ru_stime, ru.ru_stime);
  if (ru.ru_maxrss > t.ru_maxrss) t.ru_maxrss = ru.ru_maxrss;
  t.ru_ixrss += ru.ru_ixrss; t.ru_idrss += ru.ru_idrss; t.ru_isrss += ru.ru_isrss;
  t.ru_minflt += ru.ru_minflt; t.ru_majflt += ru.ru_majflt; t.ru_nswap += ru.ru_nswap;
  t.ru_inblock += ru.ru_inblock; t.ru_oublock += ru.ru_oublock;
  t.ru_msgsnd += ru.ru_msgsnd; t.ru_msgrcv += ru.ru_msgrcv; t.ru_nsignals += ru.ru_nsignals;
  t.ru_nvcsw += ru.ru_nvcsw; t.ru_nivcsw += ru.ru_nivcsw;
}

void children_usage(struct rusage* out) {
  shm::Hold h(g->lock);
  *out = self().children_ru;
}

// wait4(pid, status*, options, rusage*)
trap::Sys wait4(trap::Ctx& c, const uint64_t* a) {
  const bool autoreap = guest_sigchld_autoreap();
  if (autoreap) reap_auto_reaped_children();
  int32_t gpid = static_cast<int32_t>(a[0]);
  int options = static_cast<int>(a[2]) & (WNOHANG | WUNTRACED);
  for (;;) {
    int st = 0;
    struct rusage ru{};
    auto result = wait_child(gpid, options, st, c.th, &ru);
    if (result.err || !result.v0) return result;
    if (autoreap && (WIFEXITED(st) || WIFSIGNALED(st))) continue;
    if (WIFEXITED(st) || WIFSIGNALED(st)) add_children_usage(ru);  // whether asked for or not
    if (a[1]) memcpy(reinterpret_cast<void*>(a[1]), &st, 4);
    if (a[3]) d::rusage_from_linux(ru, reinterpret_cast<void*>(a[3]));
    return result;
  }
}

// Give SIGKILL a short chance to take effect, then wake the observer
// that confirms host death. The target may have been reaped meanwhile.
static void wake_after_kill(int32_t gpid, pid_t hpid) {
  for (int i = 0; i < 50; ++i) {
    char path[40], buf[128];
    path::format_proc_pid(path, sizeof path, hpid, "/stat");
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) break;
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) break;
    buf[n] = 0;
    const char* paren = strrchr(buf, ')');
    if (paren && (paren[2] == 'Z' || paren[2] == 'X')) break;
    usleep(2000);
  }
  shm::Hold h(g->lock);
  Proc* victim = by_pid(gpid);
  if (victim && victim->host_pid == hpid) wake_parent(*victim);
}

// The action of XNU's proc_terminate(pid, &sig): it sends the chosen signal and its caller
// (launchd) then waits for the process to exit; libproc takes the signal from proc_info's
// return value. iDroid has no memorystatus dirty state, so use the clean-process SIGKILL
// path that launchd takes for the loginwindow prelogin jobs.
int terminate_process(int32_t gpid) {
  pid_t hpid;
  {
    shm::Hold h(g->lock);
    Proc* p = by_pid(gpid);
    if (!p || p->exited || p->host_pid <= 0) return d::ESRCH_;
    hpid = p->host_pid;
  }
  if (::kill(hpid, SIGKILL) != 0) return d::err(errno);
  wake_after_kill(gpid, hpid);
  return 0;
}

// kill(pid, signum, posix)
trap::Sys kill(trap::Ctx& c, const uint64_t* a) {
  int32_t gpid = static_cast<int32_t>(a[0]);
  int dsig = static_cast<int>(a[1]);
  // Signal numbers are 0..31. Anything else is refused before the target is looked at, so a
  // missing process with a bad number is EINVAL, and no number outside the guest's range
  // (a real-time signal, or the kernel's own suspend signal) reaches the host.
  if (static_cast<uint32_t>(dsig) >= 32) return trap::Sys::fail(d::EINVAL_);
  int sig = darwin_signal_to_linux(dsig);
  if (gpid == -1) {
    ILOG(kMissing, "kill to all processes (-1)");
    return trap::Sys::ok();
  }
  if (gpid <= 0) {
    // Signal a guest process group: gpid == 0 targets self's group; gpid < -1 targets -gpid.
    // Deliver individually to live guest host_pids in the group so host processes are never hit.
    int32_t target_gpgid = (gpid == 0) ? self().pgid : -gpid;
    pid_t targets[kMaxProcs];
    int32_t gpids[kMaxProcs];
    int ntargets = 0, nposts = 0;
    {
      shm::Hold h(g->lock);
      for (auto& p : g->procs) {
        if (!p.used || p.exited || p.pgid != target_gpgid || p.host_pid <= 0) continue;
        if (sig == SIGCONT && p.suspend_count > 0) {
          __atomic_store_n(&p.suspend_count, 0, __ATOMIC_RELEASE);
          shm::wake_all(&p.suspend_seq);
        }
        // Posted to every live target of the group, as XNU does (a signal a process ignores
        // still posts its note), whether or not it is delivered below.
        gpids[nposts++] = p.pid;
        if (p.pid == self().pid && sig != 0 && sig != SIGKILL && sig != SIGSTOP && sig != SIGCONT &&
            !guest_signal_is_caught(dsig))
          continue;
        targets[ntargets] = p.host_pid;
        ++ntargets;
      }
    }
    // Post first, so a group that holds only this process still fires its note even when the
    // signal is not delivered to it below (XNU posts an ignored signal's note). A zero signal
    // only probes, so it posts nothing and still answers ESRCH for a group that holds nobody.
    if (sig != 0) for (int i = 0; i < nposts; ++i) post_signal(gpids[i], dsig);
    if (ntargets == 0) return trap::Sys::fail(d::ESRCH_);
    if (sig == 0) return trap::Sys::ok();
    int sent = 0;
    int last_err = 0;
    for (int i = 0; i < ntargets; ++i) {
      if (::kill(targets[i], sig) == 0) ++sent;
      else last_err = errno;
    }
    if (sent == 0 && last_err) return trap::Sys::fail(d::err(last_err));
    return trap::Sys::ok();
  }
  pid_t hpid;
  {
    shm::Hold h(g->lock);
    Proc* p = by_pid(gpid);
    if (!p) return trap::Sys::fail(d::ESRCH_);
    if (sig == 0) return trap::Sys::ok();
    // A fork/spawn reservation has a guest PID before it has a host PID.
    // Passing zero to Linux kill would signal the caller's entire process group.
    hpid = p->host_pid;
    if (hpid <= 0) return trap::Sys::fail(d::ESRCH_);
    if (sig == SIGCONT && p->suspend_count > 0) {
      // Also releases a child held by POSIX_SPAWN_START_SUSPENDED.
      __atomic_store_n(&p->suspend_count, 0, __ATOMIC_RELEASE);
      shm::wake_all(&p->suspend_seq);
    }
  }
  // Posted whether or not it reaches a handler: a masked or ignored signal still fires the
  // EVFILT_SIGNAL watch (XNU posts the note from psignal_internal).
  post_signal(gpid, dsig);
  if (gpid == self().pid && sig != SIGKILL && sig != SIGSTOP && sig != SIGCONT &&
      !guest_signal_is_caught(static_cast<int>(a[1]))) {
    ILOG(kMissing, "kill(self, %d): guest signal has no handler", static_cast<int>(a[1]));
    return trap::Sys::ok();
  }
  if (::kill(hpid, sig) != 0) return trap::Sys::fail(d::err(errno));
  if (sig == SIGKILL) wake_after_kill(gpid, hpid);
  return trap::Sys::ok();
}

bool path_of(int32_t pid, char* out, size_t cap) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (!p) return false;
  if (out && cap) snprintf(out, cap, "%s", p->path);
  return true;
}

bool image_of(int32_t pid, char* path, size_t cap, ExecImage* out) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (!p) return false;
  if (path && cap) snprintf(path, cap, "%s", p->path);
  *out = p->image;
  out->host_pid = p->host_pid;  // a fork's child holds the descriptor its parent did
  return true;
}

bool is_image_fd(int fd) { return fd >= 0 && fd == g_image_fd; }

bool update_dyld_info(uint64_t addr, uint64_t size) {
  shm::Hold h(g->lock);
  DyldInfo& info = self().dyld;
  // XNU task.c allows one nonzero-to-nonzero transition (dyld moving into the cache).
  if (info.finalized) return false;
  info = {addr, size, info.addr != 0 && addr != 0};
  return true;
}

bool dyld_info_of_pid(int32_t pid, uint64_t* addr, uint64_t* size) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (!p || p->exited || p->task_gone) return false;
  *addr = p->dyld.addr;
  *size = p->dyld.size;
  return true;
}

int32_t ppid_of(int32_t pid) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  return p ? p->ppid : -1;
}

bool info_of_pid(int32_t pid, Info* out) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (!p) return false;
  memcpy(out->comm, p->comm, sizeof out->comm);
  out->ppid = p->ppid;
  out->cred = p->cred;
  out->exited = p->exited;
  return true;
}

// Task role of each PRIO_DARWIN_ROLE_* value, as XNU maps them.
constexpr int32_t kRoleOfDarwinRole[] = {0 /*TASK_UNSPECIFIED*/, 1 /*FOREGROUND*/, 7 /*DEFAULT*/,
                                         6 /*NONUI*/, 2 /*BACKGROUND*/, 5 /*THROTTLE*/, 8 /*DARWINBG*/,
                                         9 /*USER_INIT*/};
constexpr int32_t kDarwinRoles = sizeof kRoleOfDarwinRole / sizeof kRoleOfDarwinRole[0];

int32_t darwin_role_of_role(int32_t role) {
  for (int32_t d = 0; d < kDarwinRoles; ++d)
    if (kRoleOfDarwinRole[d] == role) return d;
  return 0;
}

bool may_access_role(const Proc& target) {
  const Cred& c = cred();
  return c.euid == 0 || c.ruid == 0 || c.euid == target.cred.euid || c.ruid == target.cred.euid;
}

trap::Sys set_darwin_role(int32_t pid, int32_t darwin_role) {
  if (darwin_role < 0 || darwin_role >= kDarwinRoles) return trap::Sys::fail(d::EINVAL_);
  shm::Hold h(g->lock);
  Proc* p = pid ? by_pid(pid) : &self();
  if (!p || p->exited) return trap::Sys::fail(d::ESRCH_);
  if (!may_access_role(*p)) return trap::Sys::fail(d::EPERM_);
  p->task_role = kRoleOfDarwinRole[darwin_role];
  return trap::Sys::ok();
}

trap::Sys get_darwin_role(int32_t pid) {
  shm::Hold h(g->lock);
  Proc* p = pid ? by_pid(pid) : &self();
  if (!p || p->exited) return trap::Sys::fail(d::ESRCH_);
  if (!may_access_role(*p)) return trap::Sys::fail(d::EPERM_);
  return trap::Sys::ok(static_cast<uint64_t>(darwin_role_of_role(p->task_role)));
}

bool task_role_of_pid(int32_t pid, int32_t* role) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (!p || p->exited) return false;
  *role = p->task_role;
  return true;
}

bool set_task_role_of_pid(int32_t pid, int32_t role) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (!p || p->exited) return false;
  p->task_role = role;
  return true;
}

trap::Sys getppid() { return trap::Sys::ok(static_cast<uint64_t>(self().ppid)); }

trap::Sys suspend_resume(int32_t pid, bool suspend) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (!p) return trap::Sys::fail(d::ESRCH_);
  if (suspend) {
    __atomic_add_fetch(&p->suspend_count, 1, __ATOMIC_RELEASE);
  } else if (p->suspend_count > 0) {
    __atomic_sub_fetch(&p->suspend_count, 1, __ATOMIC_RELEASE);
    shm::wake_all(&p->suspend_seq);
  }
  return trap::Sys::ok();
}

int task_suspend_resume(int task, bool suspend) {
  int32_t pid = -1;
  {
    shm::Hold h(g->lock);
    for (auto& p : g->procs)
      if (p.used && !p.exited && p.task == task) pid = p.pid;
    if (pid < 0) return 4;
  }
  trap::Sys r = suspend_resume(pid, suspend);
  return r.err ? 4 : 0;
}

}  // namespace idroid::proc
