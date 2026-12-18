// SPDX-License-Identifier: GPL-3.0-or-later

// Guest processes: one host process each. The process table lives in the shared arena;
// guest pids are this kernel's own (launchd is 1), mapped to host pids.
#pragma once
#include <cstddef>
#include <cstdint>

#include <atomic>
#include <vector>

#include "cred.h"
#include "trap.h"

struct rusage;

namespace idroid::proc {

// Sets up the process table with the first process (pid 1, task 0).
void init_first(int32_t pid);
int32_t self_pid();

// Private file-table helpers have no guest PID. Pair every successful
// clone_helper with wait_helper so pid 1 can collect abandoned helpers.
int clone_helper(int (*fn)(void*), void* stack, int flags, void* arg);
int wait_helper(int pid, int* status, bool nohang = false);

// A kernel object shared by every process, created in the first one (names are fixed in
// proc.cpp: "personas").
void* shared_slot(const char* name, size_t size);

// EVFILT_PROC: a shared word bumped (and futex-woken) on every exec, fork and exit, and a
// process's counters. False if there is no such process.
std::atomic<uint32_t>* events_word();
struct ExitWatch;
void unwatch_exit(ExitWatch* watch);
// A knote passes a null handle at registration and keeps the resulting
// handle until detach. After collection, false still returns its exit status.
bool event_state(int32_t pid, uint32_t* execs, uint32_t* forks, bool* exited, int32_t* status,
                 ExitWatch** watch = nullptr);

// EVFILT_SIGNAL: a signal posted to guest process `pid`, counted per signal number so a
// watching kevent gets it whether the signal is masked, ignored or handled. Only counted
// while that process has a signal watch. All of them take the process table lock, so none may
// be called while it is held: post after releasing it.
void post_signal(int32_t pid, int dsig);
uint32_t signal_posts(int32_t pid, int dsig);
// Whether this process has an EVFILT_SIGNAL watch (a posted signal then wakes its watcher).
void set_signal_watched(bool on);
// Sets the watch and returns its post count for `dsig` in one lock hold, so a post cannot
// slip between the two steps of registering a watch.
uint32_t watch_signal(int32_t dsig);

// Resolves `guest_path` to its canonical guest path (falling back to `guest_path` if resolution
// fails), opens and holds the executable for csops, and stores path, comm, and image under the
// process table lock. Writes the stored path to `canonical_out` when non-null.
void record_exec_image(const char* guest_path, char* canonical_out, size_t canonical_cap);

// Read the 16-byte _posix_spawnattr prefix and the process type if present.
// A zero size ignores attr. An absent type is zero, preserving the inherited type.
int read_spawn_attr(uint64_t attr, uint64_t attr_size, uint8_t out[16], uint32_t& proc_type);

// Resolves the executable path for posix_spawn, copying and validating guest
// _posix_spawn_file_actions via trap::copy_in and applying PSFA_CHDIR sequentially.
// When `actions_out` is non-null, writes the validated action snapshot into it so the
// caller can execute file actions without re-reading guest memory.
// Returns 0 or a Darwin errno.
int resolve_spawn_path(const char* gpath, uint64_t fa, uint64_t fa_size,
                       char* host_out, char* canonical_out,
                       std::vector<uint8_t>* actions_out = nullptr);

// Replaces this process's guest image with `path` and enters it (dyld). The strings are
// copied before the old image goes. Used by the first process, posix_spawn's child and
// execve.
[[noreturn]] void exec_image(const char* path, const char* invoked_path, const char* const* argv,
                             const char* const* envp);

// Reports exit; the parent releases kernel objects after confirming host process death.
void on_exit(int status);
// Records a suspected culprit tweak .dylib from a SpringBoard crash backtrace (or loaded list)
// so the safe-mode fallback notice can report which tweak to remove in Sileo.
void note_tweak_culprit(const char* dylib_name, bool from_backtrace);

// Does not return on a thread of a process that another of its threads is ending.
void stay_if_ending();

trap::Sys posix_spawn(trap::Ctx& c, const uint64_t* a);
// Whether this process was spawned as an app: the process type of its spawn attributes
// (psa_apptype, POSIX_SPAWN_PROC_TYPE_APP_DEFAULT or _APP_TAL), which a spawn that names none
// keeps from the process before it, as XNU keeps a task's. XNU starts such a process's main
// thread at user-interactive QoS; a daemon's at the legacy class.
bool spawned_as_app();
trap::Sys execve(trap::Ctx& c, const uint64_t* a);
// execve() of `path` (a guest path) with `argv` from the kernel, from within any trap: the
// process becomes that program, with a plain environment (PATH) and the added strings
// guest_env gives it.
[[noreturn]] void exec_replace(const char* path, const char* const* argv);
trap::Sys fork();
trap::Sys wait4(trap::Ctx& c, const uint64_t* a);
trap::Sys kill(trap::Ctx& c, const uint64_t* a);
// proc_info(PROC_INFO_CALL_TERMINATE)'s action: send SIGKILL to a guest process (the
// memorystatus clean-process path) and wake its parent's child-event waiters.
// Returns 0 or a Darwin errno.
int terminate_process(int32_t pid);
trap::Sys getppid();
// The canonical guest path of a process's executable (false: no such process).
bool path_of(int32_t pid, char* out, size_t cap);
// The file a process's executable was mapped from at exec. XNU ties a process's code
// signature to that file (its vnode), not to whatever its path names later: an app
// reinstalled while it runs keeps the old build's signature until it exits. The process
// holds a host descriptor on the file (fd, in host process host_pid; -1: none), so another
// process can still read it once the path names another file. ino 0: not known (the
// process has not entered an image yet).
struct ExecImage {
  uint64_t dev, ino, size;
  int64_t mtime_ns;
  int32_t host_pid;
  int32_t fd;
};
// The guest path and the image of a process's executable (false: no such process).
bool image_of(int32_t pid, char* path, size_t cap, ExecImage* out);
// Whether fd is the descriptor this process holds on its executable: the guest's close,
// dup2 and spawn file actions leave it alone.
bool is_image_fd(int fd);
int32_t ppid_of(int32_t pid);
// Default process group for launchd (pid 1).
inline constexpr int32_t kProcessGroup = 1;
trap::Sys setsid();
trap::Sys getsid(int32_t pid);
trap::Sys setpgid(int32_t pid, int32_t pgid);
trap::Sys getpgid(int32_t pid);
int32_t pgid_of(int32_t pid);
int32_t host_pgid_of_guest(int32_t guest_pgid);
int32_t guest_pgid_of_host(int32_t host_pgid);
// The task index of a live process (-1: none or exited).
int task_of_pid(int32_t pid);  // -1: no such process
int32_t host_pid_of(int32_t pid);  // -1: no such process
int32_t guest_pid_of(int32_t host_pid);  // -1: not a guest process
int32_t guest_pid_of_signal_safe(int32_t host_pid);  // lock-free scan safe inside signal handlers
void reap_auto_reaped_children();  // reap zombies when guest sets SIGCHLD SIG_IGN/SA_NOCLDWAIT
bool take_child_exited();          // lock-free check-and-clear of child-exited flag for self
// The guest's memorystatus level under host memory pressure (see proc.cpp: shed_under_pressure).
// Publish the percentage and the validity of the latest poll together.
struct MemoryPressure {
  int16_t level;
  bool incomplete;

  MemoryPressure sample(long total_kb, long avail_kb) const {
    if (total_kb <= 0 || avail_kb < 0 || avail_kb > total_kb) return {level, true};
    return {static_cast<int16_t>(static_cast<__int128>(avail_kb) * 100 / total_kb), false};
  }
};
MemoryPressure memory_pressure();
inline int32_t memorystatus_level() { return memory_pressure().level; }
bool host_mem_available_bytes(uint64_t* out);
// True for core iOS/macOS system daemons that shed_under_pressure() must never kill.
bool is_protected_daemon(const char* path);
// True for restartable background widget/poster/wallpaper .appex extensions that may be
// shed early under ZRAM swap pressure (12-35% MemAvailable) without disrupting interactive
// extensions such as Share.appex or Folder.appex.
bool is_early_shed_appex(const char* path);
// When the guest sheds under host memory pressure, by how much memory the host has: below
// each level of MemAvailable (a share of MemTotal) a wider set of processes is shed. Each is
// floored at a size in bytes, so where memory is ample nothing changes, and on an 8 GB phone
// (about 7.5 GB of MemTotal, 12% being under 0.9 GB) the guest starts giving memory back
// while Android still has some. Interactive extensions keep their level whatever the host.
struct ShedLevels {
  long ondemand_pct;     // below it, idle on-demand extensions (widgets, posters) whatever
                         // their number (12% where memory is ample, 1.2 GB at least)
  long interactive_pct;  // below it, interactive extensions too (Share.appex, Folder.appex): 12%
  long severe_pct;       // below it, WebKit helpers and non-core daemons (6%, 600 MB at least,
                         // but always under interactive_pct: 11% at most)
};
ShedLevels shed_levels(long total_kb);
// The tier a guest process at path is shed in with pct% of host memory available (0 first,
// then 1), or -1 when it is not shed at that level.
int shed_tier(const char* path, long pct, const ShedLevels& levels);
// Maximum processes to shed this tick given host memory and the live count of
// restartable widget, poster and wallpaper extensions. Zero leaves them alone.
int shed_budget(long total_kb, long avail_kb, long swap_total_kb, long swap_free_kb,
                int early_appex);
// The host pids of the guest processes that run (up to cap). Returns how many.
int host_pids(int32_t* out, int cap);
inline constexpr int kMaxProcs = 512;
// Snapshot the live guest PIDs for proc_listpids(PROC_ALL_PIDS).
int guest_pids(int32_t (&out)[kMaxProcs]);
// Snapshot live guest PIDs matching a proc_listpids filter (ALL/PGRP/UID/RUID/PPID).
int filter_pids(int type, uint32_t arg, int32_t (&out)[kMaxProcs]);

struct Memory {
  uint64_t size, resident, peak, anon, file, swap, locked, csw;
  uint64_t footprint() const { return anon + swap; }
};
// Sum of non-PROT_NONE mappings within the guest address range (excludes ikernel's reservation).
uint64_t guest_vsize(int host_pid);
bool memory(int host_pid, Memory& out, bool want_vsize = false);
struct DiskIO {
  uint64_t read, written;
};
DiskIO disk_io(int host_pid);

// Track the process-wide virtual working directory in the shared process table for cross-process queries.
void set_cwd(const char* guest_cwd);
bool cwd_of(int32_t pid, char* out, size_t cap);

bool coalition_of_pid(int32_t pid, uint64_t (&ids)[2]);
struct CoalitionEntry {
  uint64_t id;
  uint32_t type;
  uint32_t tasks;
};
int list_coalitions(int type, bool own_only, uint32_t euid, CoalitionEntry* out, int max_out);
int coalition_pids(uint64_t cid, bool own_only, uint32_t euid, int32_t* out, int max_out, bool* exists_any = nullptr);

// Coalition types and the Darwin-background policy numbers, named as XNU names them
// (osfmk/mach/coalition.h, bsd/sys/coalition_private.h). SUPPRESS_NONE leaves the coalition's
// tasks unthrottled and SUPPRESS_DARWIN_BG throttles them as background tasks.
enum : uint32_t {
  kCoalitionResource = 0,
  kCoalitionJetsam = 1,
  kCoalitionPolicySuppress = 1,
  kCoalitionPolicySuppressNone = 0,
  kCoalitionPolicySuppressDarwinBg = 1,
};
// The type of the coalition a live process belongs to: kCoalitionResource, kCoalitionJetsam, or
// -1 where no live process carries that id.
int coalition_type_of(uint64_t cid);
// Set a coalition's Darwin-background policy. Returns 0, ESRCH, ENOTSUP or EINVAL.
int coalition_policy_set(uint64_t cid, uint32_t flavor, uint32_t value);

struct Transfers {
  std::atomic<uint64_t> reads, writes, read_bytes, written_bytes;
  std::atomic<uint64_t> received, sent, packets_in, packets_out;
  std::atomic<uint64_t> lo_received, lo_sent, lo_packets_in, lo_packets_out;
};
Transfers& transfers();

// Record a guest TCP/UDP socket transfer for interface counters (en0 vs lo0) and per-process stats.
void record_net(bool tcp, bool send, bool loopback, uint64_t bytes, uint64_t packets);

struct NetSnapshot {
  int32_t pid;
  uint32_t uid;
  char comm[17];
  uint64_t tcp_rx_bytes, tcp_tx_bytes, tcp_rx_packets, tcp_tx_packets;
  uint64_t udp_rx_bytes, udp_tx_bytes, udp_rx_packets, udp_tx_packets;
};
int snapshot_net(NetSnapshot* out, int max_out);
uint64_t start_abstime_of(int32_t pid);

// This process's credentials (XNU keeps them per process, across fork and exec).
struct Cred {
  uint32_t ruid, euid, svuid, rgid, egid, svgid;
  bool sugid = false;  // issetugid(): a set-ID exec or inherited tainted process
};
// The calling thread's: the process's, unless the thread has assumed another identity
// (settid, pthread_setugid_np), which then is what it acts as.
Cred& cred();
// Decide and commit under the process lock; result is the selected credential after commit.
bool set_ids(bool gid, idroid::cred::Which which, uint32_t a, uint32_t b, Cred* result);
inline constexpr uint32_t kAuthIdNone = UINT32_MAX - 100;  // Darwin KAUTH_UID_NONE / KAUTH_GID_NONE
// settid: the calling thread takes uid/gid as its identity, or goes back to the
// process's when uid is kAuthIdNone. Returns 0 or a Darwin errno.
int assume_identity(uint32_t uid, uint32_t gid);
// Whether the calling thread acts as an identity it assumed (settid), not as its process.
bool assumed_identity();
// --guest-env KEY=VALUE: added to the environment of every program spawned or exec'd that
// --only names (debugging: OS_ACTIVITY_DT_MODE=1 sends os_log to stderr, which the trap log
// shows); --system-env KEY=VALUE: added to every program's, whatever --only names (what the
// system needs to run, such as the GPU's settings). g_guest_env_all marks the second kind.
extern const char* g_guest_env[16];
extern bool g_guest_env_all[16];
extern int g_nguest_env;
extern bool g_sileo_enabled;  // read-only boot decision for the installer
extern bool g_tweaks_enabled;
// --refresh HZ, as the variable Core Animation reads its display's beat from (null: none):
// added to the environment of every program.
extern const char* g_panel_env;
// The persona a process runs in (kNoPersona: none, or no such process): the one it was
// spawned into, or its parent's. A process no spawn put into one is in none on the phone's
// root, as this kernel has always answered there, and in the system persona on any other
// (the watch's): its containermanagerd refuses a client that is in no persona. The one answer
// for every caller, persona(2) and the task's bank voucher alike.
inline constexpr uint32_t kNoPersona = 0xffffffffu;
inline constexpr uint32_t kSystemPersona = 99;  // PERSONA_SYSTEM_UID
uint32_t persona_of_pid(int32_t pid);
// The audit session id (au_asid_t) of this process or another (default 100000).
int32_t asid();
void set_asid(int32_t id);
int32_t asid_of_pid(int32_t pid);
// A process member or a live session port (including a right in transit).
bool audit_session_in_use(int32_t asid);
// Whether a sandbox profile has been applied to a process (at spawn, or by itself).
void set_sandboxed();
bool sandboxed(int32_t pid);
// Whether the running executable image carries a container-bypass entitlement (published at
// exec in shared process state so remote sandbox_check queries use the running image's policy
// even if the executable on disk is later replaced).
void set_sandbox_bypass(bool bypass);
bool sandbox_bypass_of_pid(int32_t pid);
// Whether the managed opt-in ElleKit tweak injector was applied to this process by ikernel.
bool tweak_injected(int32_t pid);
// Once, in the first process and after init_first: reads the daemons tweaks ask to be loaded
// into (with --tweaks; /System/Library/Caches/idroid/tweak-daemons, which fwprep writes).
void load_tweak_daemons();
// The sandbox data container path of a process (empty if uncontainerized).
bool set_container(int32_t pid, const char* path);
bool container_of_pid(int32_t pid, char* out, size_t cap);
// Directly indexed, per-Proc-locked snapshot of the calling process's own container path
// (avoids taking the global process-table lock or scanning PIDs).
bool self_container(char* out, size_t cap);
// Lock-free check for whether the calling process currently has a non-empty container.
bool has_container();
// Per-task dyld_all_image_infos for SET_DYLD_IMAGES and TASK_DYLD_INFO.
bool update_dyld_info(uint64_t addr, uint64_t size);
bool dyld_info_of_pid(int32_t pid, uint64_t* addr, uint64_t* size);
// A targeted sandbox container extension takes effect only when the recipient consumes it.
void issue_container(int32_t pid, const char* path);
void consume_container(const char* path);
// Another process's credentials (false: no such process).
bool cred_of_pid(int32_t pid, Cred* out);
// RUSAGE_CHILDREN: the usage of the guest children this process's wait4 collected (Linux
// layout). ikernel's own helper processes are not among them.
void children_usage(struct rusage* out);
// What sysctl's KERN_PROC_PID reports of a process, read at once (false: no such process).
// An exited one stays in the table until its parent reaps it.
struct Info {
  char comm[17];  // the executable's name (p_comm)
  int32_t ppid;
  Cred cred;
  bool exited;
};
bool info_of_pid(int32_t pid, Info* out);
// A process's task role, set by RunningBoard (PRIO_DARWIN_ROLE) and read by task_policy_get.
trap::Sys set_darwin_role(int32_t pid, int32_t darwin_role);
trap::Sys get_darwin_role(int32_t pid);
bool task_role_of_pid(int32_t pid, int32_t* role);
bool set_task_role_of_pid(int32_t pid, int32_t role);
trap::Sys suspend_resume(int32_t pid, bool suspend);
// task_suspend/task_resume on a task port (MIG), by task index.
int task_suspend_resume(int task, bool suspend);

int darwin_signal_to_linux(int sig);
int linux_signal_to_darwin(int sig);

}  // namespace idroid::proc
