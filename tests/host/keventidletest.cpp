// SPDX-License-Identifier: GPL-3.0-or-later

// Host test verifying that kevent's timer_main thread sleeps with zero periodic
// wakeups when no EVFILT_TIMER, active workloop, or NECP route watch is armed,
// while still firing timers, workloop watchdog recovery, and NECP route ticks.
#include <dirent.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include "../../kernel/commpage.h"
#include "../../kernel/darwin.h"
#include "../../kernel/ipc.h"
#include "../../kernel/kevent.h"
#include "../../kernel/proc.h"
#include "../../kernel/shm.h"
#include "../../kernel/signals.h"
#include "../../kernel/threads.h"
#include "../../kernel/trap.h"

namespace idroid {
// signals.cpp's: no thread here is being ended by thread_terminate.
bool thread_ending() { return false; }

ThreadHost* current_thread() { return nullptr; }

int create_host_thread(pthread_t* t, const pthread_attr_t* attr, void* (*main)(void*), void* arg) {
  return pthread_create(t, attr, main, arg);
}

namespace ipc {
bool peek(uint32_t, uint32_t*, uint32_t*) { return false; }
uint64_t receive_into(uint32_t, uint64_t, uint64_t, uint32_t, uint32_t*, uint32_t*, bool*) { return 0; }
void set_ready_hook(uint32_t, ReadyHook, uint64_t) {}
void set_ready_batch_hook(ReadyBatchHook) {}
void clear_ready_hook(uint32_t, uint64_t) {}
}  // namespace ipc

namespace proc {
static std::atomic<uint32_t> g_proc_events{0};
static std::atomic<uint32_t> g_event_lookups{0}, g_execs{0};
int32_t self_pid() { return 100; }
std::atomic<uint32_t>* events_word() {
  ++g_event_lookups;
  return &g_proc_events;
}
void post_signal(int32_t, int) {}
uint32_t signal_posts(int32_t, int) { return 0; }
void set_signal_watched(bool) {}
uint32_t watch_signal(int32_t) { return 0; }
void unwatch_exit(ExitWatch*) {}
bool event_state(int32_t pid, uint32_t* execs, uint32_t* forks, bool* exited, int32_t* status, ExitWatch**) {
  if (pid != 101) return false;
  *execs = g_execs.load();
  *forks = 0;
  *exited = false;
  *status = 0;
  return true;
}
}  // namespace proc

namespace threads {
static std::atomic<int> g_wl_requests{0};
static std::atomic<uint64_t> g_last_wl_id{0};
void kevent_request(bool) {}
void workloop_request(uint64_t id, int32_t) {
  g_last_wl_id.store(id, std::memory_order_release);
  g_wl_requests.fetch_add(1, std::memory_order_acq_rel);
}
}  // namespace threads

namespace trap {
static std::atomic<bool> g_necp_watch{false};
static std::atomic<int> g_necp_ticks{0};
bool necp_has_route_watch() { return g_necp_watch.load(std::memory_order_acquire); }
void necp_route_event() {}
void necp_route_tick() { g_necp_ticks.fetch_add(1, std::memory_order_acq_rel); }
bool icmp_poll_err_is_readable(int) { return false; }
}  // namespace trap

}  // namespace idroid

namespace {

int failures;

void check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok" : "FAIL", what);
  if (!ok) ++failures;
}

uint64_t total_other_thread_vcs() {
  const int self = static_cast<int>(syscall(SYS_gettid));
  DIR* d = opendir("/proc/self/task");
  if (!d) return 0;
  uint64_t sum = 0;
  while (dirent* e = readdir(d)) {
    int tid = atoi(e->d_name);
    if (tid <= 0 || tid == self) continue;
    char path[64];
    snprintf(path, sizeof path, "/proc/self/task/%d/status", tid);
    FILE* f = fopen(path, "r");
    if (!f) continue;
    char line[256];
    while (fgets(line, sizeof line, f)) {
      unsigned long long v = 0;
      if (sscanf(line, "voluntary_ctxt_switches:\t%llu", &v) == 1) {
        sum += v;
        break;
      }
    }
    fclose(f);
  }
  closedir(d);
  return sum;
}

void sleep_ms(int ms) {
  struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
  nanosleep(&ts, nullptr);
}

// Darwin struct kevent64_s (48 bytes) for kevent64 (syscall 369).
struct Kevent64 {
  uint64_t ident;
  int16_t filter;
  uint16_t flags;
  uint32_t fflags;
  int64_t data;
  uint64_t udata;
  uint64_t ext[2];
};

// Darwin struct kevent_qos_s (72 bytes) for kevent_id (syscall 374).
struct KeventQos {
  uint64_t ident;
  int16_t filter;
  uint16_t flags;
  int32_t qos;
  uint64_t udata;
  uint32_t fflags;
  uint32_t xflags;
  int64_t data;
  uint64_t ext[4];
};

struct DarwinTimespec {
  int64_t sec;
  int64_t nsec;
};

}  // namespace

int main() {
  using namespace idroid;
  // 1. Start kevent threads with no timers, workloops, or NECP watch.
  auto kq_res = kevent::kqueue_create();
  check(kq_res.err == 0 && kq_res.v0 > 0, "kqueue_create succeeds");
  const uint64_t kq = kq_res.v0;

  // Give helper threads time to settle into their initial waits.
  sleep_ms(150);
  const uint64_t vcs0 = total_other_thread_vcs();
  sleep_ms(2200);
  const uint64_t vcs1 = total_other_thread_vcs();
  check(vcs1 == vcs0, "idle kevent helper threads perform zero wakeups over 2.2 s");
  if (vcs1 != vcs0) printf("  observed delta vcs = %llu\n", (unsigned long long)(vcs1 - vcs0));

  // 2. Arm a one-shot 50 ms EVFILT_TIMER and confirm it wakes timer_main and fires.
  Kevent64 ch{};
  ch.ident = 42;
  ch.filter = -7;   // EVFILT_TIMER
  ch.flags = 0x11;  // EV_ADD | EV_ONESHOT
  ch.data = 50;     // 50 ms
  Kevent64 out{};
  DarwinTimespec to{1, 0};
  trap::Ctx ctx{};
  uint64_t args[8] = {kq, reinterpret_cast<uint64_t>(&ch), 1, reinterpret_cast<uint64_t>(&out), 1, 0,
                      reinterpret_cast<uint64_t>(&to), 0};
  auto ev_res = kevent::kevent(ctx, 369, args);
  check(ev_res.err == 0 && ev_res.v0 == 1 && out.ident == 42, "one-shot EVFILT_TIMER wakes sleeping timer_main");

  // Confirm helper threads return to zero wakeups once the one-shot timer has fired.
  sleep_ms(150);
  const uint64_t vcs2 = total_other_thread_vcs();
  sleep_ms(1500);
  const uint64_t vcs3 = total_other_thread_vcs();
  check(vcs3 == vcs2, "timer_main returns to zero wakeups after one-shot timer completes");
  if (vcs3 != vcs2) printf("  observed delta vcs = %llu\n", (unsigned long long)(vcs3 - vcs2));

  // A disabled repeating timer accumulates expirations without keeping
  // timer_main awake. Enabling it must also restart future deliveries.
  ch.flags = 0x49;  // EV_ADD | EV_DISABLE | EV_RECEIPT
  ch.data = 5;      // 5 ms
  auto added_timer = kevent::kevent(ctx, 369, args);
  check(!added_timer.err && added_timer.v0 == 1 && out.flags == (ch.flags | 0x4000) && !out.data, "disabled timer added");
  sleep_ms(100);
  const uint64_t parked = total_other_thread_vcs();
  sleep_ms(200);
  check(total_other_thread_vcs() == parked, "disabled periodic timer stays idle after first expiry");
  ch.flags = 4;  // EV_ENABLE
  auto resumed = kevent::kevent(ctx, 369, args);
  check(!resumed.err && resumed.v0 == 1 && out.ident == 42 && out.data >= 40, "disabled periods accumulated");
  args[2] = 0;
  auto future = kevent::kevent(ctx, 369, args);
  check(!future.err && future.v0 == 1 && out.ident == 42 && out.data > 0, "periodic timer resumes");
  args[2] = 1;
  ch.flags = 0x42;  // EV_DELETE | EV_RECEIPT
  auto deleted_timer = kevent::kevent(ctx, 369, args);
  check(!deleted_timer.err && deleted_timer.v0 == 1 && out.flags == (ch.flags | 0x4000) && !out.data, "timer deleted");

  // 3. Verify normal workloop dispatch arms the watchdog and disarms once the workloop drains.
  KeventQos wl{};
  wl.ident = 1;
  wl.filter = -10;   // EVFILT_USER
  wl.flags = 0x11;   // EV_ADD | EV_ONESHOT
  wl.fflags = 0x01000000;  // NOTE_TRIGGER
  uint8_t list_buf[16 * 72 + 16] = {};
  uint8_t data_buf[256] = {};
  uint64_t data_left = 0;
  // Trigger event on workloop 0x1000 via kevent_id (syscall 375), then drain via workloop_collect.
  int before_req = threads::g_wl_requests.load();
  uint64_t wl_args[8] = {0x1000, reinterpret_cast<uint64_t>(&wl), 1, 0, 0, 0, 0, 0};
  auto wl_res = kevent::kevent(ctx, 375, wl_args);
  check(wl_res.err == 0 && threads::g_wl_requests.load() > before_req, "workloop event requests a worker");
  int collected = kevent::workloop_collect(0x1000, 0, 0, reinterpret_cast<uint64_t>(list_buf + 8),
                                           reinterpret_cast<uint64_t>(data_buf), sizeof data_buf,
                                           &data_left, false, 0x203);
  check(collected == 1, "workloop_collect drains the triggered event");
  int collected2 = kevent::workloop_collect(0x1000, 0, 0, reinterpret_cast<uint64_t>(list_buf + 8),
                                            reinterpret_cast<uint64_t>(data_buf), sizeof data_buf,
                                            &data_left, true, 0x203);
  check(collected2 == 0, "workloop_collect marks workloop idle on empty return");
  // Wait > 1 s for watchdog pass to observe idle workloop and disarm, then verify 0 wakeups.
  sleep_ms(1300);
  const uint64_t vcs4 = total_other_thread_vcs();
  sleep_ms(1500);
  const uint64_t vcs5 = total_other_thread_vcs();
  check(vcs5 == vcs4, "watchdog disarms after workloop becomes idle");
  if (vcs5 != vcs4) printf("  observed delta vcs = %llu\n", (unsigned long long)(vcs5 - vcs4));

  // 4. Verify NECP route watch wakes timer_main for periodic tick and stops when cleared.
  int ticks0 = trap::g_necp_ticks.load();
  trap::g_necp_watch.store(true, std::memory_order_release);
  kevent::watch_network(-1);
  sleep_ms(3300);
  int ticks1 = trap::g_necp_ticks.load();
  check(ticks1 > ticks0, "NECP route watch still ticks when active");
  trap::g_necp_watch.store(false, std::memory_order_release);
  sleep_ms(3200);
  int ticks2 = trap::g_necp_ticks.load();
  check(ticks2 == ticks1, "NECP route tick stops once route watch clears");

  // 5. A leaf process ignores foreign process events until the first EVFILT_PROC.
  shm::wake_all(&proc::g_proc_events);
  sleep_ms(50);
  check(proc::g_event_lookups.load() == 0, "unused process watcher stays off the shared event word");
  Kevent64 watch{}, event{};
  watch.ident = 101;
  watch.filter = -5;          // EVFILT_PROC
  watch.flags = 0x41;         // EV_ADD | EV_RECEIPT
  watch.fflags = 0x20000000;  // NOTE_EXEC
  uint64_t proc_args[8] = {kq, reinterpret_cast<uint64_t>(&watch), 1, reinterpret_cast<uint64_t>(&event), 1, 0,
                           reinterpret_cast<uint64_t>(&to), 0};
  auto added = kevent::kevent(ctx, 369, proc_args);
  check(!added.err && added.v0 == 1 && (event.flags & 0x4000) && !event.data, "EVFILT_PROC registered");
  // Send immediately: the watcher may still be switching from the local to the shared futex.
  ++proc::g_execs;
  shm::wake_all(&proc::g_proc_events);
  proc_args[1] = proc_args[2] = 0;
  auto note = kevent::kevent(ctx, 369, proc_args);
  check(!note.err && note.v0 == 1 && event.ident == watch.ident && event.fflags == watch.fflags &&
            !(event.flags & 0x4000),
        "first EVFILT_PROC delivers NOTE_EXEC");
  check(proc::g_event_lookups.load() > 0, "active process watcher uses the shared event word");

  // 6. One-shot epoll registration shared by two filters. Delivering WRITE
  // must rearm the other watch without another kevent change from the guest.
  // SOCK sees the connection too, but only subscribes to the later peer FIN.
  for (bool sock : {false, true}) {
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0) {
      check(false, "create socket pair");
      continue;
    }
    Kevent64 changes[2]{};
    for (auto& c : changes) {
      c.ident = pair[0];
      c.flags = 0x81;  // EV_ADD | EV_DISPATCH: no rearm on collection
    }
    changes[0].filter = sock ? -13 : -1;  // EVFILT_SOCK or EVFILT_READ
    changes[0].fflags = sock ? 2 : 0;     // SOCKEV_READCLOSED
    changes[1].filter = -2;               // EVFILT_WRITE
    uint64_t fd_args[8] = {kq, reinterpret_cast<uint64_t>(changes), 2, reinterpret_cast<uint64_t>(&event), 1,
                           0, reinterpret_cast<uint64_t>(&to), 0};
    auto writable = kevent::kevent(ctx, 369, fd_args);
    check(!writable.err && writable.v0 == 1 && event.ident == changes[1].ident &&
              event.filter == -2 && !(event.flags & 0x4000), "WRITE fires first");
    check(sock ? shutdown(pair[1], SHUT_WR) == 0 : write(pair[1], "x", 1) == 1, "signal peer");
    fd_args[1] = fd_args[2] = 0;
    auto next = kevent::kevent(ctx, 369, fd_args);
    check(!next.err && next.v0 == 1 && event.ident == changes[0].ident && event.filter == changes[0].filter &&
              !(event.flags & 0x4000) && (sock ? event.fflags == 2 : event.data == 1),
          sock ? "SOCK still reports peer FIN after WRITE" : "READ still reports data after WRITE");
    kevent::fd_closed(pair[0]);
    close(pair[0]);
    close(pair[1]);
  }

  int endpoints[2];
  if (pipe(endpoints)) return 1;
  {
    kevent::FdReplacement replacing(endpoints[0]);
    KeventQos read_watch{};
    read_watch.ident = endpoints[0];
    read_watch.filter = -1;  // EVFILT_READ
    read_watch.flags = 1;  // EV_ADD
    uint64_t workq[8] = {0, reinterpret_cast<uint64_t>(&read_watch), 1, 0, 0, 0, 0, 0x20};
    auto add = kevent::kevent(ctx, 374, workq);
    check(add.err == 9, "workqueue registration reports EBADF during replacement");
  }
  close(endpoints[0]);
  close(endpoints[1]);
  // The first invalid timer fills the one output slot. The next error
  // must be returned by kevent_id rather than disappear behind that receipt.
  {
    KeventQos changes[2]{}, results[1]{};
    for (int i = 0; i < 2; ++i) {
      changes[i].ident = 84 + i;
      changes[i].filter = -7;  // EVFILT_TIMER
      changes[i].flags = 1;
      changes[i].fflags = 3;  // NOTE_SECONDS | NOTE_USECONDS is invalid.
    }
    uint64_t exhausted[8] = {0x5031, reinterpret_cast<uint64_t>(changes), 2,
                             reinterpret_cast<uint64_t>(results), 1};
    auto rejected = kevent::kevent(ctx, 375, exhausted);
    check(rejected.err == darwin::EINVAL_ && results[0].ident == 84 &&
              results[0].data == darwin::EINVAL_,
          "kevent_id reports an error after the output list fills");
  }

  return failures ? 1 : 0;
}
