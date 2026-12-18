// SPDX-License-Identifier: GPL-3.0-or-later

// Exercise the real process/IPC tables with Linux children, without an iOS firmware.
// Including the implementations lets this test hold publication at deterministic points;
// discarded guest-entry paths are removed by --gc-sections (scripts/test-host.sh).
#include <pthread.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <thread>
#include <sys/wait.h>
#include <unistd.h>

#include "../../kernel/proc.cpp"
#include "../../kernel/ipc.cpp"
#include "../../kernel/mig.cpp"

// No guest signal-entry wrapper is needed by these native host threads.
namespace idroid {
bool thread_ending() { return false; }
ThreadHost* current_thread() { return nullptr; }
namespace threads {
void kevent_request(bool) {}
void workloop_request(uint64_t, int32_t) {}
}
namespace trap {
void necp_duplicated(int, int, bool, bool) {}
void net_fd_closed(int) {}
bool necp_has_route_watch() { return false; }
void necp_route_tick() {}
void necp_route_event() {}
bool icmp_poll_err_is_readable(int) { return false; }
}
bool test_autoreap;
std::atomic<int> thread_error{0};
std::atomic<int> thread_attempts{0};
bool test_signal_pending;
bool guest_sigchld_autoreap() { return test_autoreap; }
bool guest_signal_has_pending(ThreadHost*) { return test_signal_pending; }
bool guest_signal_is_caught(int) { return false; }
namespace torch {
void on_process_exit() {}
void release_process(int32_t) {}
}

namespace vm {
int map_anon(uint64_t*, uint64_t, uint64_t, uint32_t, int) { fatal("unexpected mapping"); }
}
namespace memobj {
void task_gone(int) {}
void note_region(uint64_t, uint64_t) { fatal("unexpected memory region"); }
}
// The dyld test calls task_info directly and never queries audit or VM statistics.
namespace trap {
AuditIdentity audit_identity_of_pid(int32_t) { fatal("unexpected audit query"); }
void task_counters(int, uint8_t (&)[96], bool) { fatal("unexpected task statistics"); }
}
namespace vm { uint64_t mapped_bytes() { fatal("unexpected VM query"); } }
int create_host_thread(pthread_t* th, const pthread_attr_t* attr, void* (*fn)(void*), void* arg) {
  ++thread_attempts;
  if (int err = thread_error.exchange(0)) return err;
  return pthread_create(th, attr, fn, arg);
}
}


// Stop a collector at the first instruction after consuming host status,
// even before it can mark its reservation as collected.
pid_t interrupt_wait;
extern "C" pid_t __real_waitpid(pid_t, int*, int);
extern "C" pid_t __wrap_waitpid(pid_t pid, int* status, int options) {
  pid_t result = __real_waitpid(pid, status, options);
  if (interrupt_wait > 0 && result == interrupt_wait) raise(SIGKILL);
  return result;
}
// wait4 collects with the child's rusage (-Wl,--wrap=wait4): the same stop.
extern "C" pid_t __real_wait4(pid_t, int*, int, struct rusage*);
extern "C" pid_t __wrap_wait4(pid_t pid, int* status, int options, struct rusage* ru) {
  pid_t result = __real_wait4(pid, status, options, ru);
  if (interrupt_wait > 0 && result == interrupt_wait) raise(SIGKILL);
  return result;
}

// Host waitid() is wrapped (-Wl,--wrap=waitid): fail the next collecting waitid (P_PID,
// WNOHANG, no WNOWAIT: the stray path) with a chosen errno.
std::atomic<int> g_waitid_fail_left{0};
int g_waitid_fail_errno = 0;
thread_local int all_probes, pid_probes;
idroid::proc::Proc* publish_error;
extern "C" int __real_waitid(idtype_t, id_t, siginfo_t*, int);
extern "C" int __wrap_waitid(idtype_t type, id_t id, siginfo_t* si, int options) {
  if (options & WNOWAIT) {
    if (type == P_ALL) ++all_probes;
    if (type == P_PID) ++pid_probes;
  }
  if (type == P_PID && (options & WNOHANG) && !(options & WNOWAIT) && g_waitid_fail_left > 0) {
    g_waitid_fail_left--;
    errno = g_waitid_fail_errno;
    return -1;
  }
  if (publish_error && id == static_cast<id_t>(publish_error->host_pid)) {
    publish_error->spawn_err = idroid::darwin::ENOENT_;
    publish_error->spawn_state.store(2, std::memory_order_release);
    publish_error = nullptr;
  }
  return __real_waitid(type, id, si, options);
}

// These resource kinds are not used here. Fail if a teardown unexpectedly reaches one.

namespace idroid::iosurface { void port_gone(uint32_t) { fatal("unexpected IOSurface"); } }
namespace idroid::memobj { void port_gone(uint64_t) { fatal("unexpected memory entry"); } }
namespace idroid::gpu { void event_port_gone(uint64_t) { fatal("unexpected GPU event"); } }

namespace {
namespace p = idroid::proc;
namespace ipc = idroid::ipc;
namespace shm = idroid::shm;
namespace d = idroid::darwin;
using idroid::trap::Sys;

void check(bool ok, const char* why) {
  if (!ok) idroid::fatal("FAILED: %s", why);
}
void byte(int fd, bool write_it) {
  char b = 1;
  ssize_t n;
  do { n = write_it ? ::write(fd, &b, 1) : ::read(fd, &b, 1); } while (n < 0 && errno == EINTR);
  check(n == 1, "pipe handshake");
}
Sys wait_guest(int32_t pid, int options, int* status) {
  idroid::trap::Ctx ctx{};
  uint64_t args[4] = {static_cast<uint64_t>(pid), reinterpret_cast<uint64_t>(status),
                      static_cast<uint64_t>(options), 0};
  return p::wait4(ctx, args);
}

uint32_t retained_port;
int32_t baseline_refs;
struct Child { int slot, task; int32_t pid; pid_t host; int ready, go; };

Child reserve_child(bool pending, int parent_slot = 0) {
  Child c{};
  {
    shm::Hold h(p::g->lock);
    c.slot = -1;
    for (int i = 1; i < p::kMaxProcs; ++i)
      if (!p::g->procs[i].used && !p::g->procs[i].cleanup_pending) { c.slot = i; break; }
    check(c.slot >= 0, "free process slot");
    c.pid = p::g->next_pid++;
    c.task = ipc::task_create_for_spawn(c.pid, p::g->procs[parent_slot].task);
    check(c.task >= 0, "new IPC task");
    auto& proc = p::g->procs[c.slot];
    memset(static_cast<void*>(&proc), 0, sizeof proc);
    proc.used = true;
    proc.pid = c.pid;
    proc.ppid = p::g->procs[parent_slot].pid;
    proc.parent_slot = parent_slot;
    proc.pgid = p::g->procs[parent_slot].pgid;
    proc.task = c.task;
    proc.spawn_pending = pending;
  }
  return c;
}
Child child(bool pending, bool report_before_gate, int report = 17 << 8, int code = 17) {
  Child c = reserve_child(pending, p::g_self);
  int ready[2], go[2];
  check(pipe(ready) == 0 && pipe(go) == 0, "pipes");
  c.host = ::fork();
  check(c.host >= 0, "fork host child");
  if (c.host == 0) {
    close(ready[0]); close(go[1]);
    p::g_self = c.slot;
    ipc::become_task(c.task);
    if (report_before_gate) p::on_exit(report);
    byte(ready[1], true);
    byte(go[0], false);
    if (!report_before_gate) p::on_exit(report);
    _exit(code);
  }
  close(ready[1]); close(go[0]);
  c.ready = ready[0]; c.go = go[1];
  {
    shm::Hold h(p::g->lock);
    p::g->procs[c.slot].host_pid = c.host;
  }
  byte(c.ready, false);
  close(c.ready);
  return c;
}
void publish(const Child& c) {
  {
    shm::Hold h(p::g->lock);
    p::g->procs[c.slot].spawn_pending = false;
  }
  shm::wake_all(&p::self().child_events);
}
void host_ended(const Child& c) {
  siginfo_t si{};
  int r;
  do { r = waitid(P_PID, c.host, &si, WEXITED | WNOWAIT); } while (r < 0 && errno == EINTR);
  check(r == 0 && si.si_pid == c.host, "host exit without consuming status");
}
void refs(int32_t expected) {
  ipc::IpcHold h;
  check(ipc::g->ports[retained_port].srights == expected, "another task's send rights preserved");
}

void idle_children() {
  Child a = child(false, false), b = child(false, false);
  all_probes = pid_probes = 0;
  check(p::poll_children() && all_probes == 1 && pid_probes == 0, "single idle group probe");
  for (const Child& c : {a, b}) {
    byte(c.go, true); close(c.go);
    host_ended(c);
    p::poll_children();
    check(ipc::pid_of_task(c.task) == -1, "observer collected task");
    int status;
    check(!wait_guest(c.pid, 0, &status).err && status == (17 << 8), "probe preserved guest status");
  }
  refs(baseline_refs);
  puts("ok idle group probe and guest-owned status");
}

void pending_waits() {
  Child c = child(true, false);
  int status = 0x123456;
  for (int32_t pid : {-1, c.pid}) {
    Sys r = wait_guest(pid, WNOHANG, &status);
    check(r.err == 0 && r.v0 == 0 && status == 0x123456, "pending child is not ECHILD or reaped");
  }
  {
    shm::Hold h(p::g->lock);
    p::g->procs[c.slot].host_pid = 0;
  }
  check(wait_guest(-1, WNOHANG, &status).err == 0, "child before host PID publication exists");
  check(p::poll_children(), "pending publication keeps process watcher polling");
  {
    shm::Hold h(p::g->lock);
    p::g->procs[c.slot].host_pid = c.host;
  }
  // Even a host zombie's status belongs to the spawning thread until publication.
  byte(c.go, true); close(c.go);
  host_ended(c);
  Sys pending = wait_guest(-1, WNOHANG, &status);
  check(pending.err == 0 && pending.v0 == 0, "pending zombie not consumed");
  check(p::poll_children(), "pending zombie remains owned by spawn");
  check(ipc::pid_of_task(c.task) == c.pid, "pending task not destroyed by observer");
  publish(c);
  Sys r = wait_guest(-1, 0, &status);
  check(r.err == 0 && r.v0 == static_cast<uint64_t>(c.pid) && status == (17 << 8), "published child reaped");
  refs(baseline_refs);
  check(wait_guest(-1, WNOHANG, &status).err == d::ECHILD_, "no children means ECHILD");
  puts("ok pending publication, wildcard/specific WNOHANG and host-PID publication");
}

void pending_autoreap() {
  Child held = child(true, false);
  Child other = child(false, false);
  {
    shm::Hold h(p::g->lock);
    p::g->procs[other.slot].pgid = other.pid;
  }
  int status = 123;
  idroid::test_signal_pending = true;
  check(wait_guest(0, 0, &status).err == d::EINTR_, "blocking wait interrupted by guest signal");
  idroid::test_signal_pending = false;
  byte(held.go, true); close(held.go);
  byte(other.go, true); close(other.go);
  host_ended(held);
  host_ended(other);
  check(wait_guest(0, WNOHANG, &status).v0 == 0 && status == 123, "wait for own group skips other group");
  check(wait_guest(-999999, WNOHANG, &status).err == d::ECHILD_, "absent group has no children");
  idroid::test_autoreap = true;
  Sys r = wait_guest(-1, WNOHANG, &status);
  check(!r.err && !r.v0 && status == 123, "autoreap leaves pending child visible");
  check(ipc::pid_of_task(other.task) == -1, "autoreap retires other task");
  check(ipc::pid_of_task(held.task) == held.pid, "autoreap preserves spawn ownership");
  host_ended(held);
  publish(held);
  check(wait_guest(-1, WNOHANG, &status).err == d::ECHILD_, "autoreap collects published child");
  idroid::test_autoreap = false;
  refs(baseline_refs);
  puts("ok SIGCHLD autoreap, process groups and pending guest signals");
}

struct Waiter { int32_t pid; Sys result; int status; std::atomic<bool> entered{false}; };
void* wait_thread(void* arg) {
  auto& w = *static_cast<Waiter*>(arg);
  w.entered.store(true, std::memory_order_release);
  w.result = wait_guest(w.pid, 0, &w.status);
  return nullptr;
}
void blocking_wait(int32_t selector) {
  Child c = child(true, false);
  Waiter w{};
  w.pid = selector > 0 ? c.pid : -1;
  pthread_t th;
  check(pthread_create(&th, nullptr, wait_thread, &w) == 0, "waiting thread");
  while (!w.entered.load(std::memory_order_acquire)) sched_yield();
  // The deterministic WNOHANG tests above check the pending boundary; here also
  // exercise a blocked waiter waking after ownership is committed.
  usleep(100000);
  publish(c);
  byte(c.go, true); close(c.go);
  check(pthread_join(th, nullptr) == 0, "join waiting thread");
  check(w.result.err == 0 && w.result.v0 == static_cast<uint64_t>(c.pid) && w.status == (17 << 8),
        "blocking wait returns the published child");
  refs(baseline_refs);
}

void silent_termination() {
  Child c = child(false, false);
  Waiter w{};
  w.pid = -1;
  pthread_t th;
  check(!pthread_create(&th, nullptr, wait_thread, &w), "wildcard waiter");
  while (!w.entered.load(std::memory_order_acquire)) sched_yield();
  usleep(100000);
  // No exit report or observer wake. The suite alarm bounds the blocking wait.
  check(!::kill(c.host, SIGTERM), "silent host signal");
  check(!pthread_join(th, nullptr), "join wildcard waiter");
  close(c.go);
  check(!w.result.err && w.result.v0 == static_cast<uint64_t>(c.pid) && w.status == SIGTERM,
        "wildcard wait returns unreported host signal");
  refs(baseline_refs);
  puts("ok blocked wildcard wait catches silent SIGTERM");
}

void killed_after_exit_report() {
  Child c = child(false, true);
  refs(baseline_refs + 2);  // inherited special and registered rights, still owned by the child
  check(ipc::pid_of_task(c.task) == c.pid, "exit reporter does not destroy its own task");
  check(p::poll_children(), "exit reporter's host is still running");
  check(!p::g->procs[c.slot].exited, "NOTE_EXIT waits for actual host death");
  check(::kill(c.host, SIGKILL) == 0, "kill between exit report and host exit");
  close(c.go);
  host_ended(c);
  p::poll_children();
  check(p::g->procs[c.slot].task_gone, "observer cleans reported-but-killed child");
  check(p::g->procs[c.slot].status == SIGKILL, "host signal supersedes pre-exit status");
  refs(baseline_refs);
  p::poll_children();
  ipc::task_destroy(c.task, c.pid);
  refs(baseline_refs);
  int status = 0;
  Sys r = wait_guest(c.pid, 0, &status);
  check(r.err == 0 && r.v0 == static_cast<uint64_t>(c.pid) && status == SIGKILL, "wait reaps killed reporter");
  refs(baseline_refs);

  int replacement = ipc::task_create_for_spawn(c.pid + 10000, 0);
  check(replacement == c.task, "reuse the same IPC slot");
  ipc::task_destroy(replacement, c.pid);
  check(ipc::pid_of_task(replacement) == c.pid + 10000, "old PID cannot destroy reused task");
  refs(baseline_refs + 2);
  ipc::task_destroy(replacement, c.pid + 10000);
  refs(baseline_refs);
  puts("ok exit-report/SIGKILL, observer/reaper cleanup and task-slot reuse");
}

void loader_failure_and_terminate() {
  for (bool dead : {true, false}) {
    Child c = child(true, false);
    if (dead) {
      check(!::kill(c.host, SIGKILL), "exit without on_exit publication");
      host_ended(c);
    }
    auto& proc = p::g->procs[c.slot];
    publish_error = &proc;
    check(p::await_suspended_image(proc, c.host, std::chrono::nanoseconds(0)) == d::ENOENT_,
          "loader error published during waitid takes priority over death and deadline");
    if (!dead) {
      auto seq = p::self().child_events.load();
      check(!p::terminate_process(c.pid) && p::self().child_events.load() != seq,
            "proc_terminate wakes the parent observer");
      host_ended(c);
    }
    close(c.go);
    p::poll_children();
    check(!proc.used && !proc.cleanup_pending, "failed image collected");
  }
  puts("ok concurrent loader error and proc_terminate wake");
}

// Start the real kevent threads only after the manual polling tests.
// No child observer is running, so collection always precedes its exit report.
void exit_knote() {
  namespace k = idroid::kevent;
  auto queue = k::kqueue_create();
  check(!queue.err, "exit queue");
  // Darwin kevent64_s, EVFILT_PROC, EV_ADD | EV_RECEIPT, NOTE_EXIT | NOTE_EXITSTATUS.
  struct Event {
    uint64_t ident;
    int16_t filter;
    uint16_t flags;
    uint32_t fflags;
    int64_t data;
    uint64_t udata, ext[2];
  };
  for (bool automatic : {false, true}) {
    Child c = child(false, false, 6, 134);
    Event watch{static_cast<uint64_t>(c.pid), -5, 0x41, 0x84000000u}, out{};
    idroid::trap::Ctx ctx{};
    int64_t timeout[2] = {3, 0};
    uint64_t args[] = {queue.v0, reinterpret_cast<uint64_t>(&watch), 1,
                       reinterpret_cast<uint64_t>(&out), 1, 0, reinterpret_cast<uint64_t>(timeout), 0};
    auto added = k::kevent(ctx, 369, args);
    check(!added.err && added.v0 == 1 && (out.flags & 0x4000) && !out.data, "exit watch registered");
    byte(c.go, true); close(c.go);
    host_ended(c);
    int status = 0;
    if (automatic) {
      { shm::Hold lock(p::g->lock); p::g->procs[c.slot].auto_collect = true; }
      p::poll_children();
    } else {
      check(!wait_guest(c.pid, 0, &status).err && status == 6, "wait-first SIGABRT");
    }
    check(!p::g->procs[c.slot].used, "collected before reading NOTE_EXITSTATUS");
    args[1] = args[2] = 0;
    auto note = k::kevent(ctx, 369, args);
    check(!note.err && note.v0 == 1 && out.ident == watch.ident && (out.fflags & 0x80000000u) &&
          out.data == 6, "actual NOTE_EXITSTATUS after collection");
    check(!p::g->watches, "one-shot watch released");
  }
  // A fork reset must leave the parent's handle alone. Exec uses the
  // original lock while the process watcher and a deleter are live.
  Event watch{1, -5, 0x41, 0x84000000u}, out{};
  idroid::trap::Ctx ctx{};
  uint64_t args[] = {queue.v0, reinterpret_cast<uint64_t>(&watch), 1,
                     reinterpret_cast<uint64_t>(&out), 1, 0, 0, 0};
  check(!k::kevent(ctx, 369, args).err && p::g->watches, "watch before reset");
  pid_t copy = ::fork();
  check(copy >= 0, "reset test fork");
  if (!copy) { k::reset_after_fork(); _exit(0); }
  int st;
  check(waitpid(copy, &st, 0) == copy && !st && p::g->watches, "fork retained parent watch");
  k::reset_after_exec();
  check(!p::g->watches, "exec removed the old image's watch");
  for (int i = 0; i < 16; ++i) {
    queue = k::kqueue_create();
    args[0] = queue.v0;
    watch.flags = 0x41;
    check(!queue.err && !k::kevent(ctx, 369, args).err && p::g->watches, "re-register after exec");
    std::atomic<bool> go{false};
    watch.flags = 0x42;  // EV_DELETE | EV_RECEIPT
    std::thread deleter([&] {
      while (!go.load(std::memory_order_acquire)) sched_yield();
      k::kevent(ctx, 369, args);  // may already be closed
    });
    go.store(true, std::memory_order_release);
    shm::wake_all(&p::g->events);
    k::reset_after_exec();
    deleter.join();
    check(!p::g->watches, "exec racing delete releases the watch once");
  }
  int pair[2];
  check(!pipe(pair), "edge pipe");
  watch = {static_cast<uint64_t>(pair[0]), -1, 0x61};  // EVFILT_READ, EV_ADD | EV_RECEIPT | EV_CLEAR
  for (int i = 0; i < 3; ++i) {
    queue = k::kqueue_create();
    args[0] = queue.v0;
    auto added = k::kevent(ctx, 369, args);
    check(!queue.err && !added.err && added.v0 == 1 && (out.flags & 0x4000) && !out.data,
          "EV_CLEAR on the same inherited pipe after exec");
    k::reset_after_exec();
  }
  close(pair[0]); close(pair[1]);
  puts("ok real NOTE_EXITSTATUS, watch ownership and persistent edge reset");
}

void guest_abort() {
  Child c = child(false, false, 6, 134);
  byte(c.go, true); close(c.go);
  host_ended(c);
  auto before = p::watch_signal(20);
  p::poll_children();
  check(p::signal_posts(p::self_pid(), 20) == before + 1, "observer posts SIGCHLD");
  uint32_t execs, forks;
  bool exited;
  int status;
  check(p::event_state(c.pid, &execs, &forks, &exited, &status) && exited && status == 6,
        "NOTE_EXITSTATUS preserves reported SIGABRT across host _exit(134)");
  int event_status = status;
  status = 0;
  check(wait_guest(c.pid, 0, &status).err == 0 && status == event_status,
        "wait4 and NOTE_EXITSTATUS agree on reported SIGABRT");
  check(p::signal_posts(p::self_pid(), 20) == before + 1, "wait does not repost SIGCHLD");
  // A waiter may win before the observer. Darwin SIGBUS (10) must not be
  // translated a second time as Linux SIGUSR1.
  Child bus = child(false, false, 10, 128 + SIGBUS);
  byte(bus.go, true); close(bus.go);
  check(wait_guest(-1, 0, &status).v0 == static_cast<uint64_t>(bus.pid) && status == 10,
        "wildcard wait preserves reported Darwin SIGBUS before observation");
  check(p::signal_posts(p::self_pid(), 20) == before + 2, "wait before observation posts SIGCHLD");
  p::set_signal_watched(false);
  Child normal = child(false, false, 134 << 8, 134);
  byte(normal.go, true); close(normal.go);
  check(wait_guest(normal.pid, 0, &status).err == 0 && status == (134 << 8),
        "a real exit code of 134 stays a normal exit");
  refs(baseline_refs);
  puts("ok wait4 and NOTE_EXITSTATUS preserve guest signals across normal host exit");
}

// A standalone survivor exits with a live socket fileport while another
// thread copies it. The last right must be dropped before parking siblings.
void exit_with_fileport() {
  alarm(8);
  namespace fp = idroid::fileport;
  rlimit was{}, now{};
  check(fp::raise_open_files(was, now), "fileport descriptor limit");
  fp::init();
  int pair[2];
  check(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair), "survivor socketpair");
  auto key = fp::keep(pair[0]);
  check(key && ipc::kobject_port(idroid::mig::Kobj::kFileport, key), "live socket fileport");
  close(pair[0]);
  std::atomic<int> copies{0};
  std::thread([&] {
    for (;;) {
      int fd = fp::copy(key);
      if (fd < 0) break;
      close(fd);
      ++copies;
    }
  }).detach();
  while (copies.load() < 10) sched_yield();
  p::on_exit(31 << 8);
  _exit(31);
}

// Run in a separate arena so the initial process really can exit first.
enum class Interrupted { Neither, Parent, Child };

void initial_exit(Interrupted interrupted) {
  const bool kill_parent = interrupted == Interrupted::Parent;
  const bool kill_child = interrupted == Interrupted::Child;
  pid_t initial = ::fork();
  check(initial >= 0, "standalone fork");
  if (!initial) {
    shm::init(); p::init_first(100); ipc::init(100);
    Child c = reserve_child(false);
    Child sibling = reserve_child(false);
    Child grand = reserve_child(false, sibling.slot);
    int go[2];
    check(!pipe(go), "sibling gate");
    sibling.host = ::fork();
    check(sibling.host >= 0, "sibling fork");
    if (!sibling.host) {
      p::g_self = sibling.slot; ipc::become_task(sibling.task);
      byte(go[0], false);
      pid_t original = getpid();
      pid_t host = ::fork();
      check(host >= 0, "standalone grandchild");
      if (!host) {
        p::g_self = grand.slot; ipc::become_task(grand.task);
        alarm(8);
        if (kill_child) {
          p::ExitWatch* owned = nullptr;
          uint32_t execs, forks;
          int32_t status;
          bool exited;
          check(p::event_state(sibling.pid, &execs, &forks, &exited, &status, &owned),
                "grandchild owns an exit watch");
          // Interrupt on_exit after publishing readiness but before quiescing readers.
          {
            shm::Hold lock(p::g->lock);
            p::self().exit_reported = true;
            p::self().exit_ready = true;
          }
          raise(SIGKILL);
          _exit(88);
        }
        if (kill_parent) {
          while (getppid() == original) usleep(1000);
          // Keep a process watcher alive across collection and our exit.
          Child target = child(false, false);
          auto q = idroid::kevent::kqueue_create();
          struct Event {
            uint64_t id;
            int16_t filter;
            uint16_t flags;
            uint32_t fflags;
            int64_t data;
            uint64_t udata, ext[2];
          } watch{static_cast<uint64_t>(target.pid), -5, 0x41, 0x84000000u}, out{};
          uint64_t args[] = {q.v0, reinterpret_cast<uint64_t>(&watch), 1,
                             reinterpret_cast<uint64_t>(&out), 1, 0, 0, 0};
          idroid::trap::Ctx ctx{};
          check(!q.err && !idroid::kevent::kevent(ctx, 369, args).err && !out.data, "orphan exit watch");
          byte(target.go, true); close(target.go);
          int status;
          check(!wait_guest(target.pid, 0, &status).err && status == (17 << 8), "orphan collected target");
        }
        p::on_exit(23 << 8);
        _exit(23);
      }
      grand.host = host;
      { shm::Hold lock(p::g->lock); p::g->procs[grand.slot].host_pid = host; }
      if (kill_parent) raise(SIGKILL);
      host_ended(grand);
      if (kill_child) {
        p::poll_children();
        shm::Hold lock(p::g->lock);
        check(p::g->procs[grand.slot].exited, "observer confirmed interrupted exit");
      }
      // Do not consume the grandchild's guest wait status before exiting.
      exit_with_fileport();
    }
    p::g->procs[sibling.slot].host_pid = sibling.host;
    int ready[2];
    check(pipe(ready) == 0, "standalone gate");
    pid_t watcher = ::fork();
    check(watcher >= 0, "watcher fork");
    if (!watcher) {
      close(ready[0]);
      p::g_self = c.slot; ipc::become_task(c.task);
      uint32_t name = ipc::task_port_name(0, 100), type = 0;
      check(name && !ipc::port_type(name, &type) && (type & ipc::TYPE_SEND), "watch initial port");
      byte(ready[1], true);
      while (getppid() == p::g->procs[0].host_pid) usleep(1000);
      check(p::g->procs[0].exited && !ipc::port_type(name, &type) && (type & ipc::TYPE_DEAD_NAME),
            "dead initial task port in surviving child");
      alarm(8);
      uint32_t sibling_port = ipc::task_port_name(sibling.task, sibling.pid);
      p::ExitWatch* watch = nullptr;
      uint32_t execs, forks;
      int32_t final_status = 0;
      bool exited;
      check(sibling_port && p::event_state(sibling.pid, &execs, &forks, &exited, &final_status, &watch),
            "watch surviving sibling");
      auto seq = p::g->events.load();
      uint32_t grand_port = ipc::task_port_name(grand.task, grand.pid);
      p::ExitWatch* grand_watch = nullptr;
      check(grand_port && p::event_state(grand.pid, &execs, &forks, &exited, &final_status, &grand_watch),
            "watch the surviving sibling's child");
      byte(go[1], true); close(go[1]);
      for (;;) {
        // The port can become a dead name just before finalization releases
        // the process slot. Wait for both before checking slot reuse.
        if (!p::event_state(sibling.pid, &execs, &forks, &exited, &final_status, &watch) &&
            !ipc::port_type(sibling_port, &type) && (type & ipc::TYPE_DEAD_NAME)) {
          shm::Hold lock(p::g->lock);
          if (!p::g->procs[sibling.slot].cleanup_pending && !p::g->procs[grand.slot].used &&
              !p::g->procs[grand.slot].cleanup_pending) break;
        }
        shm::wait(&p::g->events, seq, 100000000);
        seq = p::g->events.load();
      }
      check((kill_parent || final_status == (31 << 8)) && ipc::pid_of_task(sibling.task) == -1,
            "sibling status and dead name after initial exit");
      p::unwatch_exit(watch);
      check(!p::event_state(grand.pid, &execs, &forks, &exited, &final_status, &grand_watch) &&
            final_status == (kill_child ? 9 : (23 << 8)) && !ipc::port_type(grand_port, &type) &&
            (type & ipc::TYPE_DEAD_NAME) && ipc::pid_of_task(grand.task) == -1,
            "grandchild status and dead name after surviving parent exit");
      p::unwatch_exit(grand_watch);
      if (kill_child) {
        shm::Hold lock(p::g->lock);
        for (auto* w = p::g->watches; w; w = w->next)
          check(w->owner != grand.pid, "interrupted grandchild released its watches");
      }
      uint32_t right = ipc::port_allocate(1);
      check(right && !ipc::port_insert_right(right, right, 20) &&
            !ipc::special_port_set(c.task, 4, right) && !ipc::registered_set(c.task, 0, right),
            "survivor special and registered ports");
      retained_port = ipc::entry(right)->port;
      baseline_refs = ipc::g->ports[retained_port].srights;
      int previous = -1;
      for (int i = 0; i < 3; ++i) {
        Child next = child(false, false);
        if (previous >= 0) check(previous == next.slot, "survivor reuses released slot");
        previous = next.slot;
        refs(baseline_refs + 2);
        uint32_t port = ipc::task_port_name(next.task, next.pid);
        byte(next.go, true); close(next.go);
        int status;
        check(!wait_guest(next.pid, 0, &status).err && status == (17 << 8), "survivor waits for child");
        const auto& slot = p::g->procs[next.slot];
        check(!slot.used && !slot.cleanup_pending && ipc::pid_of_task(next.task) == -1,
              "survivor released slot and task");
        check(port && !ipc::port_type(port, &type) && (type & ipc::TYPE_DEAD_NAME),
              "survivor saw child's dead task port");
        refs(baseline_refs);
      }
      _exit(0);
    }
    close(ready[1]);
    byte(ready[0], false);
    p::on_exit(0);
    _exit(0);
  }
  int st;
  check(waitpid(initial, &st, 0) == initial && st == 0, "initial host exited normally");
  // The outer test process is a subreaper and inherits the watcher.
  bool watched = false, watcher = false, descendant = false;
  for (int i = 0; i < 3; ++i) {
    check(waitpid(-1, &st, 0) > 0, "surviving sibling exited");
    if (kill_parent && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL) { watched = true; continue; }
    if (kill_child && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL) { descendant = true; continue; }
    check(WIFEXITED(st), "unexpected sibling signal");
    descendant |= WEXITSTATUS(st) == 23;
    watched |= WEXITSTATUS(st) == 31;
    watcher |= WEXITSTATUS(st) == 0;
  }
  check(watched && watcher && descendant, "survivor observed sibling and grandchild exit");
  puts(kill_child ? "ok host kill during detached exit releases slot and watches" :
                    "ok standalone initial process exits before task port watcher");
}

void* start_observer(void*) {
  check(!p::start_reaper(), "observer retry succeeds");
  return nullptr;
}

void background_and_orphan_cleanup() {
  Child c = child(false, false);
  idroid::thread_error = EAGAIN;
  check(p::start_reaper() == d::EAGAIN_, "observer failure is a Darwin resource error");
  pthread_t callers[8];
  for (auto& th : callers) check(!pthread_create(&th, nullptr, start_observer, nullptr), "observer caller");
  for (auto th : callers) check(!pthread_join(th, nullptr), "join observer caller");
  check(idroid::thread_attempts == 2, "one failed attempt and exactly one observer");
  puts("ok fallible observer initialization and concurrent retry");
  byte(c.go, true); close(c.go);
  host_ended(c);
  for (int i = 0; i < 500 && ipc::pid_of_task(c.task) != -1; ++i) usleep(10000);
  check(ipc::pid_of_task(c.task) == -1, "task ends without guest wait or kqueue");
  refs(baseline_refs);
  int status = 0;
  check(wait_guest(c.pid, 0, &status).err == 0 && status == (17 << 8), "observer leaves wait status");

  Child parent = reserve_child(false);
  Child grand = reserve_child(false, parent.slot);
  int ready[2], go[2];
  check(pipe(ready) == 0 && pipe(go) == 0, "orphan gates");
  parent.host = ::fork();
  check(parent.host >= 0, "orphan parent fork");
  if (parent.host == 0) {
    p::g_self = parent.slot; ipc::become_task(parent.task);
    pid_t host = ::fork();
    check(host >= 0, "orphan grandchild fork");
    if (host == 0) {
      p::g_self = grand.slot; ipc::become_task(grand.task);
      close(ready[0]); close(go[1]);
      byte(ready[1], true);
      byte(go[0], false);
      p::on_exit(17 << 8); _exit(17);
    }
    // Publish before exiting, as fork_guest's caller does. q1_late_child
    // covers retirement of an unpublished reservation separately.
    {
      shm::Hold h(p::g->lock);
      p::g->procs[grand.slot].host_pid = host;
    }
    p::on_exit(17 << 8); _exit(17);
  }
  close(ready[1]); close(go[0]);
  {
    shm::Hold h(p::g->lock);
    p::g->procs[parent.slot].host_pid = parent.host;
  }
  shm::wake_all(&p::self().child_events);
  byte(ready[0], false); close(ready[0]);
  host_ended(parent);
  bool adopted = false;
  for (int i = 0; i < 500; ++i) {
    {
      shm::Hold h(p::g->lock);
      adopted = p::g->procs[grand.slot].ppid == 1;
    }
    if (adopted) break;
    usleep(10000);
  }
  check(adopted, "guest orphan adopted by first process");
  byte(go[1], true); close(go[1]);
  Sys r = wait_guest(-1, 0, &status);
  check(r.v0 == static_cast<uint64_t>(parent.pid) && status == (17 << 8), "only direct child waitable");
  check(wait_guest(-1, WNOHANG, &status).err == d::ECHILD_, "orphan hidden from launchd");
  for (int i = 0; i < 500 && ipc::pid_of_task(grand.task) != -1; ++i) usleep(10000);
  check(ipc::pid_of_task(grand.task) == -1 && p::task_of_pid(grand.pid) == -1, "orphan retired");
  check(waitpid(-1, nullptr, WNOHANG) == -1 && errno == ECHILD, "no orphan zombie");
  refs(baseline_refs);
  puts("ok asynchronous cleanup without wait/kqueue and orphan adoption");
}

void dyld_record() {
  auto& self = p::g->procs[0];
  self.dyld.addr = 0x104001000;
  self.dyld.size = 128;
  self.dyld.finalized = false;
  for (uint32_t cap = 0; cap <= 6; ++cap) {
    int32_t out[8];
    for (auto& v : out) v = 0x12345678;
    uint32_t n = idroid::mig::task_info(1, 17, out, cap);
    check(n == (cap < 4 ? 0 : cap == 4 ? 4 : 5), "dyld legacy/full count");
    check(out[cap] == 0x12345678, "dyld reply stays within capacity");
    if (n >= 4) {
      uint64_t addr, size;
      memcpy(&addr, out, 8); memcpy(&size, out + 2, 8);
      check(addr == self.dyld.addr && size == 128, "dyld address and size serialized");
      if (n == 5) check(out[4] == 1, "64-bit dyld format");
    }
  }
  check(p::update_dyld_info(0x180001000, 256), "standalone to in-cache dyld transition");
  check(!p::update_dyld_info(0x180002000, 512), "finalized dyld record cannot be overwritten");
  uint64_t addr, size;
  check(p::dyld_info_of_pid(1, &addr, &size) && addr == 0x180001000 && size == 256, "record preserved");
  check(!p::dyld_info_of_pid(999999, &addr, &size), "unknown dyld task rejected");
  idroid::loader::Image next{};
  next.all_image_info_addr = 0x104002000;
  next.all_image_info_size = 192;
  uint32_t execs = self.execs;
  p::publish_dyld(next, true);
  check(self.execs == execs + 1 && p::dyld_info_of_pid(1, &addr, &size) &&
        addr == next.all_image_info_addr && size == next.all_image_info_size, "exec replaces prior record");
  check(p::update_dyld_info(0x180003000, 256) && !p::update_dyld_info(0x180004000, 256),
        "exec reopens dyld registration once");
  puts("ok dyld reply capacity, legacy/full ABI, update finalization and exec replacement");
}

Sys guest_kill(int32_t pid, int darwin_sig) {
  idroid::trap::Ctx ctx{};
  uint64_t a[3] = {static_cast<uint64_t>(pid), static_cast<uint64_t>(darwin_sig), 1};
  return p::kill(ctx, a);
}
bool slot_retired(const Child& c) {
  shm::Hold h(p::g->lock);
  auto& e = p::g->procs[c.slot];
  return !(e.used && e.pid == c.pid);
}
bool strays_empty() {
  shm::Hold h(p::g->lock);
  for (int32_t s : p::g->strays) if (s) return false;
  return true;
}
bool host_reaped(pid_t host) {  // not even a zombie of ours any more
  siginfo_t si{};
  return waitid(P_PID, host, &si, WEXITED | WNOHANG | WNOWAIT) < 0 && errno == ECHILD;
}

// Stop the collector exactly between host collection and IPC teardown.
void interrupted_cleanup(bool automatic, bool at_wait) {
  Child parent = reserve_child(false), grand = reserve_child(false, parent.slot);
  int gate[2];
  check(!pipe(gate), "cleanup gate");
  parent.host = ::fork();
  check(parent.host >= 0, "collector fork");
  if (!parent.host) {
    alarm(6);
    p::g_self = parent.slot;
    ipc::become_task(parent.task);
    pid_t host = ::fork();
    if (!host) _exit(42);
    check(host > 0, "collected child fork");
    {
      shm::Hold lock(p::g->lock);
      auto& proc = p::g->procs[grand.slot];
      proc.host_pid = host;
      proc.auto_collect = automatic;
    }
    grand.host = host;
    host_ended(grand);
    byte(gate[0], false);
    int st;
    if (at_wait) interrupt_wait = host;
    if (automatic) p::poll_children();
    else wait_guest(grand.pid, 0, &st);
    for (;;) pause();
  }
  auto& proc = p::g->procs[grand.slot];
  p::g->procs[parent.slot].host_pid = parent.host;
  uint32_t execs, forks;
  bool exited;
  int32_t status = 0;
  p::ExitWatch* watch = nullptr;
  check(p::event_state(grand.pid, &execs, &forks, &exited, &status, &watch), "watch grandchild");
  byte(gate[1], true);
  if (!at_wait) {
    bool pending = false;
    for (int i = 0; i < 2000 && !pending; ++i) {
      usleep(1000);
      shm::Hold lock(p::g->lock);
      pending = !proc.used && proc.cleanup_pending;
    }
    check(pending, "host collected with task still pending");
    check(ipc::pid_of_task(grand.task) == grand.pid, "only pid 1 can destroy the task");
    check(!::kill(parent.host, SIGKILL), "interrupt collector");
  }
  host_ended(parent);
  close(gate[0]); close(gate[1]);
  int st;
  check(!wait_guest(parent.pid, 0, &st).err && st == 9, "reap interrupted collector");
  check(ipc::pid_of_task(grand.task) == grand.pid, "task still recoverable");
  p::poll_children();
  check(!proc.used && !proc.cleanup_pending && ipc::pid_of_task(grand.task) == -1, "pid 1 finished IPC");
  check(!p::event_state(grand.pid, &execs, &forks, &exited, &status, &watch) && status == (42 << 8),
        "final status survived collector loss");
  p::unwatch_exit(watch);
  p::poll_children();
  refs(baseline_refs);
  puts("ok parent lost after host collection and before IPC teardown");
}

void orphaned_spawn(bool committed) {
  Child parent = reserve_child(false), grand = reserve_child(!committed, parent.slot);
  auto& proc = p::g->procs[grand.slot];
  proc.suspended_spawn = true;
  proc.suspend_count = 1;
  int gate[2];
  check(!pipe(gate), "suspended load gate");
  parent.host = ::fork();
  check(parent.host >= 0, "spawner fork");
  if (!parent.host) {
    pid_t host = ::fork();
    if (!host) {
      alarm(6);
      byte(gate[0], false);
      _exit(0);
    }
    check(host > 0, "suspended child fork");
    shm::Hold lock(p::g->lock);
    proc.host_pid = host;
    if (committed) proc.spawn_state.store(1);
  }
  if (!parent.host) _exit(0);
  p::g->procs[parent.slot].host_pid = parent.host;
  int status;
  check(!wait_guest(parent.pid, 0, &status).err && !status, "spawner died");
  grand.host = proc.host_pid;
  check(grand.host > 0, "host published");
  p::poll_children();
  if (committed) {
    check(proc.used && proc.auto_collect && proc.suspend_count == 1, "committed suspension preserved");
    byte(gate[1], true);
  }
  close(gate[0]); close(gate[1]);
  for (int i = 0; i < 2000 && proc.used; ++i) { usleep(1000); p::poll_children(); }
  check(!proc.used && proc.status == (committed ? 0 : 9) && host_reaped(grand.host),
        "only the uncommitted suspended spawn is killed on adoption");
  check(ipc::pid_of_task(grand.task) == -1, "adopted task released");
  refs(baseline_refs);
  puts("ok adoption observes suspended image commit boundary");
}

// Exercise the clone contract used by O_EXLOCK, including a helper blocked
// on another open description when its owning process is killed.
void orphaned_helper() {
  char name[64] = "/tmp/idroid-flock-XXXXXX";
  int fd = mkstemp(name), ready[2];
  if (fd < 0) {
    strcpy(name, "/data/local/tmp/idroid-flock-XXXXXX");
    fd = mkstemp(name);
  }
  if (fd >= 0) unlink(name);
  check(fd >= 0 && !flock(fd, LOCK_EX) && !pipe(ready), "exclusive file lock");
  Child owner = reserve_child(false);
  owner.host = ::fork();
  check(owner.host >= 0, "helper owner fork");
  if (!owner.host) {
    alarm(6);
    p::g_self = owner.slot;
    alignas(16) char stack[65536];
    int status;
    int normal = p::clone_helper([](void*) { return 7; }, stack + sizeof stack, 0, nullptr);
    check(normal > 0 && p::wait_helper(normal, &status) == normal && WEXITSTATUS(status) == 7,
          "ordinary helper status");
    int args[] = {fd, ready[1], getpid()};
    int pid = p::clone_helper([](void* arg) {
      auto* args = static_cast<int*>(arg);
      alarm(6);
      if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != args[2]) return 1;
      char path[64];
      snprintf(path, sizeof path, "/proc/self/fd/%d", args[0]);
      int other = open(path, O_RDWR);
      if (other < 0 || !flock(other, LOCK_EX | LOCK_NB) || errno != EWOULDBLOCK) return 1;
      byte(args[1], true);
      return flock(other, LOCK_EX);
    }, stack + sizeof stack, 0, args);
    check(pid > 0, "lock helper clone");
    p::wait_helper(pid, &status);
    _exit(1);
  }
  p::g->procs[owner.slot].host_pid = owner.host;
  close(ready[1]); byte(ready[0], false); close(ready[0]);
  pid_t helper;
  {
    shm::Hold lock(p::g->lock);
    check(p::g->helpers && !p::g->helpers->next, "only blocked helper registered");
    helper = p::g->helpers->host;
  }
  check(helper > 0 && !::kill(owner.host, SIGKILL), "kill locked opener");
  int st;
  check(!wait_guest(owner.pid, 0, &st).err && st == 9, "locked opener collected");
  for (int i = 0; i < 2000 && p::g->helpers; ++i) { usleep(1000); p::poll_children(); }
  check(!p::g->helpers && host_reaped(helper), "subreaper collected blocked clone helper");
  close(fd);
  refs(baseline_refs);
  puts("ok adopted locked-open helper collected");
}

// Scenario A: the parent reserved a slot and IPC task, then died before fork_guest().
void q1_no_fork() {
  Child parent = reserve_child(false);
  int info[2];
  check(pipe(info) == 0, "A pipe");
  parent.host = ::fork();
  check(parent.host >= 0, "A parent fork");
  if (parent.host == 0) {
    close(info[0]);
    p::g_self = parent.slot; ipc::become_task(parent.task);
    { shm::Hold h(p::g->lock); p::g->procs[parent.slot].host_pid = getpid(); }
    Child ghost = reserve_child(true, parent.slot);
    check(::write(info[1], &ghost, sizeof ghost) == sizeof ghost, "A send");
    raise(SIGKILL);
  }
  close(info[1]);
  { shm::Hold h(p::g->lock); p::g->procs[parent.slot].host_pid = parent.host; }
  shm::wake_all(&p::self().child_events);  // as posix_spawn/fork do after publishing
  Child ghost{};
  check(::read(info[0], &ghost, sizeof ghost) == sizeof ghost, "A recv");
  close(info[0]);
  host_ended(parent);
  for (int i = 0; i < 8 && !slot_retired(ghost); ++i) p::poll_children();
  check(slot_retired(ghost), "A: host-less reservation retired by pid 1");
  check(ipc::pid_of_task(ghost.task) == -1, "A: its IPC task destroyed");
  check(guest_kill(ghost.pid, 0).err == d::ESRCH_, "A: retired pid no longer exists");
  int status = 0;
  check(wait_guest(parent.pid, 0, &status).err == 0, "A: collect killed parent");
  check(wait_guest(-1, WNOHANG, &status).err == d::ECHILD_, "A: pid 1 wait4(-1) reaches ECHILD");
  check(!p::poll_children(), "A: observer has nothing left to poll");
  refs(baseline_refs);
  puts("ok A: reservation without a host child is retired; no slot, task or phantom child left");
}

// A stalled image load must release the spawning thread without publishing
// a waitable child. The observer owns the task until the host actually dies.
void suspended_timeout() {
  Child c = child(true, false);
  auto& proc = p::g->procs[c.slot];
  check(p::await_suspended_image(proc, c.host, std::chrono::milliseconds(10)) == d::ETIMEDOUT_,
        "stalled suspended spawn times out");
  int status = 0;
  check(wait_guest(-1, WNOHANG, &status).err == d::ECHILD_, "failed spawn stays hidden");
  host_ended(c);
  close(c.go);
  p::poll_children();
  check(host_reaped(c.host) && slot_retired(c) && ipc::pid_of_task(c.task) == -1,
        "timed-out child reaped and task retired");
  refs(baseline_refs);
  puts("ok suspended spawn timeout transfers ownership to the observer");
}

// Scenario B: a real child exists but publishes only after pid 1 retired its slot.
void q1_late_child(bool with_reaper) {
  if (with_reaper) {
    check(!p::start_reaper(), "observer thread");
    usleep(50000);  // let it reach its idle wait: only the publication wake may start it
  }
  Child parent = reserve_child(false);
  struct Info { Child kid; pid_t host; } in{};
  int info[2], gate[2], res[2];
  check(pipe(info) == 0 && pipe(gate) == 0 && pipe(res) == 0, "B pipes");
  parent.host = ::fork();
  check(parent.host >= 0, "B parent fork");
  if (parent.host == 0) {
    close(info[0]); close(gate[1]); close(res[0]);
    p::g_self = parent.slot; ipc::become_task(parent.task);
    { shm::Hold h(p::g->lock); p::g->procs[parent.slot].host_pid = getpid(); }
    Child kid = reserve_child(false, parent.slot);
    pid_t host = ::fork();  // fork_guest() returned in both; neither has published host_pid
    if (host == 0) {
      close(info[1]);
      byte(gate[0], false);  // held until pid 1 has retired the slot
      p::g_self = kid.slot;
      p::claim_reservation_or_exit(kid.slot, kid.pid);
      char c = 'C';           // only reached if the claim unexpectedly succeeds
      ::write(res[1], &c, 1);
      _exit(0);
    }
    Info out{kid, host};
    check(::write(info[1], &out, sizeof out) == sizeof out, "B send");
    raise(SIGKILL);           // the parent dies before publishing
  }
  close(info[1]); close(gate[0]); close(res[1]);
  { shm::Hold h(p::g->lock); p::g->procs[parent.slot].host_pid = parent.host; }
  shm::wake_all(&p::self().child_events);  // as posix_spawn/fork do after publishing
  check(::read(info[0], &in, sizeof in) == sizeof in, "B recv");
  close(info[0]);
  host_ended(parent);
  // The observer drops the process lock before it destroys the IPC task.
  for (int i = 0; i < 500; ++i) {
    if (slot_retired(in.kid) && ipc::pid_of_task(in.kid.task) == -1) break;
    if (!with_reaper) p::poll_children(); else usleep(10000);
  }
  check(slot_retired(in.kid), "B: unpublished reservation retired after parent death");
  check(ipc::pid_of_task(in.kid.task) == -1, "B: retired IPC task destroyed before the child resumes");
  int status = 0;
  check(wait_guest(parent.pid, 0, &status).err == 0, "B: collect killed parent");
  refs(baseline_refs);
  // Reuse exactly that slot for an unrelated reservation before the late child resumes.
  Child reuse[16]; int nreuse = 0;
  do { reuse[nreuse] = reserve_child(false); } while (reuse[nreuse++].slot != in.kid.slot && nreuse < 16);
  const Child& other = reuse[nreuse - 1];
  check(other.slot == in.kid.slot, "B: slot reused");
  {
    siginfo_t si{};  // alive and now ours: the subreaper inherited it from the dead parent
    int r = waitid(P_PID, in.host, &si, WEXITED | WNOHANG | WNOWAIT);
    check(r == 0 && si.si_pid == 0, "B: late child is now a host child of pid 1 (subreaper)");
  }
  byte(gate[1], true); close(gate[1]);
  char c;
  check(::read(res[0], &c, 1) == 0, "B: late child's claim rejected (it exited without publishing)");
  close(res[0]);
  bool reaped = false;
  // waitid consumes the status before the observer clears the shared record.
  for (int i = 0; i < 500; ++i) {
    reaped = host_reaped(in.host);
    if (reaped && strays_empty()) break;
    if (!with_reaper && !reaped) {
      siginfo_t si{};
      waitid(P_PID, in.host, &si, WEXITED | WNOWAIT);  // until it is a zombie of ours
      p::poll_children();
    } else {
      usleep(10000);
    }
  }
  check(reaped, "B: rejected real host child collected by pid 1 (no zombie left)");
  check(strays_empty(), "B: stray record consumed");
  {
    shm::Hold h(p::g->lock);
    auto& e = p::g->procs[other.slot];
    check(e.used && e.pid == other.pid && e.host_pid == 0 && e.task == other.task,
          "B: reused slot untouched by the late child");
  }
  check(ipc::pid_of_task(other.task) == other.pid, "B: reused slot's IPC task intact");
  for (int i = 0; i < nreuse; ++i) p::discard_child(reuse[i].slot, reuse[i].task, reuse[i].pid);
  check(wait_guest(-1, WNOHANG, &status).err == d::ECHILD_, "B: no phantom child left");
  refs(baseline_refs);
  printf("ok B%s: late real child rejected, slot reuse safe, task released, host child reaped\n",
         with_reaper ? " (observer thread)" : " (manual polls)");
}

// Rejected children of pid 1 for one retired reservation: claim_reservation_or_exit()
// fails in each, so each records itself (or waits for a free record) and exits.
struct Rejected { Child r; pid_t host[24]; int n; int res; };
Rejected rejected_children(int n) {
  Rejected out{};
  out.r = reserve_child(false);
  p::discard_child(out.r.slot, out.r.task, out.r.pid);  // retired before any child claims
  int res[2];
  check(pipe(res) == 0, "rejected pipe");
  for (int i = 0; i < n; ++i) {
    pid_t h = ::fork();
    check(h >= 0, "rejected fork");
    if (h == 0) {
      close(res[0]);
      p::claim_reservation_or_exit(out.r.slot, out.r.pid);
      char c = 'C';  // only reached if the claim unexpectedly succeeds
      ::write(res[1], &c, 1);
      _exit(0);
    }
    out.host[out.n++] = h;
  }
  close(res[1]);
  out.res = res[0];
  return out;
}
int strays_used() {
  shm::Hold h(p::g->lock);
  int k = 0;
  for (int32_t s : p::g->strays) k += s != 0;
  return k;
}
bool stray_recorded(pid_t host) {
  shm::Hold h(p::g->lock);
  for (int32_t s : p::g->strays) if (s == host) return true;
  return false;
}
bool host_alive(pid_t host) {  // ours and not exited
  siginfo_t si{};
  return waitid(P_PID, host, &si, WEXITED | WNOHANG | WNOWAIT) == 0 && si.si_pid == 0;
}
void finish_rejected(Rejected& x, const char* what) {
  bool all = false;
  for (int k = 0; k < 3000 && !all; ++k) {
    p::poll_children();
    all = true;
    for (int i = 0; i < x.n; ++i) all = all && host_reaped(x.host[i]);
    if (!all) usleep(1000);
  }
  check(all, what);
  check(strays_empty(), "every stray record freed");
  char c;
  check(::read(x.res, &c, 1) == 0, "no rejected child claimed the retired slot");
  close(x.res);
  refs(baseline_refs);
}

// More rejected children than records, all before pid 1 polls: none may exit unrecorded.
void q1_stray_overflow() {
  constexpr int kN = 20;
  Rejected x = rejected_children(kN);
  for (int k = 0; k < 2000 && strays_used() < p::kStrays; ++k) usleep(1000);
  check(strays_used() == p::kStrays, "records fill up");
  usleep(50000);
  int waiting = 0;
  for (int i = 0; i < kN; ++i) {
    if (stray_recorded(x.host[i])) continue;
    check(host_alive(x.host[i]), "an unrecorded rejected child waits for a record instead of exiting");
    ++waiting;
  }
  check(waiting == kN - p::kStrays, "the rest are waiting");
  finish_rejected(x, "all rejected children collected by pid 1 by exact pid");
  printf("ok stray records: %d rejected children with %d records, none left unreaped\n", kN, p::kStrays);
}

// A failing collect (EINTR, then another error) must not drop the record.
void q1_stray_waitid_errors() {
  Rejected x = rejected_children(1);
  for (int k = 0; k < 2000 && !stray_recorded(x.host[0]); ++k) usleep(1000);
  check(stray_recorded(x.host[0]), "rejected child recorded");
  siginfo_t si{};
  check(waitid(P_PID, x.host[0], &si, WEXITED | WNOWAIT) == 0, "rejected child exited");
  g_waitid_fail_errno = EINTR; g_waitid_fail_left = 1;
  p::poll_children();
  check(g_waitid_fail_left == 0, "EINTR injected");
  check(host_reaped(x.host[0]) && strays_empty(), "EINTR retried: collected in the same pass");
  close(x.res);
  refs(baseline_refs);

  Rejected y = rejected_children(1);
  for (int k = 0; k < 2000 && !stray_recorded(y.host[0]); ++k) usleep(1000);
  check(stray_recorded(y.host[0]), "second rejected child recorded");
  check(waitid(P_PID, y.host[0], &si, WEXITED | WNOWAIT) == 0, "second rejected child exited");
  g_waitid_fail_errno = EINVAL; g_waitid_fail_left = 1;
  check(p::poll_children(), "a kept record keeps the observer polling");
  check(g_waitid_fail_left == 0, "EINVAL injected");
  check(stray_recorded(y.host[0]) && !host_reaped(y.host[0]), "record kept after a failed collect");
  finish_rejected(y, "collected on a later pass");
  puts("ok stray collect errors: EINTR retried, other errors keep the record");
}
}  // namespace

int main(int argc, char** argv) {
  setvbuf(stdout, nullptr, _IOLBF, 0);
  alarm(30);
  idroid::log_init();
  shm::init(); p::init_first(1); ipc::init(1);
  uint32_t name = ipc::port_allocate(1);
  check(name && ipc::port_insert_right(name, name, 20) == 0, "root send/receive right");
  check(ipc::special_port_set(0, 4, name) == 0 && ipc::registered_set(0, 0, name) == 0,
        "root special and registered rights");
  retained_port = ipc::entry(name)->port;
  baseline_refs = ipc::g->ports[retained_port].srights;
  const char* group = argc > 1 ? argv[1] : "all";
  if (!strcmp(group, "all") || !strcmp(group, "pending")) {
    idle_children();
    pending_waits();
    pending_autoreap();
    blocking_wait(-1); blocking_wait(1);
    puts("ok blocking wildcard and specific waits across publication");
  }
  if (!strcmp(group, "all") || !strcmp(group, "exit")) {
    initial_exit(Interrupted::Neither);
    initial_exit(Interrupted::Parent);
    initial_exit(Interrupted::Child);
    guest_abort();
    silent_termination();
    for (int i = 0; i < 8; ++i) killed_after_exit_report();
  }
  if (!strcmp(group, "all") || !strcmp(group, "dyld")) dyld_record();
  // Manual polls must not race an observer thread: run them before any test starts one
  // (the observer, once started, runs for the rest of the process).
  if (!strcmp(group, "all") || !strcmp(group, "q1")) {
    loader_failure_and_terminate();
    for (bool automatic : {false, true}) {
      interrupted_cleanup(automatic, false);
      interrupted_cleanup(automatic, true);
    }
    orphaned_spawn(false); orphaned_spawn(true);
    orphaned_helper();
    q1_no_fork(); suspended_timeout(); q1_late_child(false);
    q1_stray_overflow(); q1_stray_waitid_errors();
  }
  if (!strcmp(group, "all") || !strcmp(group, "note")) {
    // Isolate the permanent kevent threads and their thread creation counts.
    fflush(stdout);
    pid_t pid = ::fork();
    check(pid >= 0, "fork note test");
    if (!pid) {
      alarm(10);
      shm::init(); p::init_first(1); ipc::init(1);
      exit_knote();
      fflush(stdout);
      _exit(0);
    }
    int status;
    check(waitpid(pid, &status, 0) == pid && !status, "exit knote test");
  }
  if (!strcmp(group, "all") || !strcmp(group, "reap")) background_and_orphan_cleanup();
  if (!strcmp(group, "all") || !strcmp(group, "q1")) q1_late_child(true);
  puts("done");
}
