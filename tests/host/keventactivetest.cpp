// SPDX-License-Identifier: GPL-3.0-or-later

// Host test for the per-kqueue active-knote list in kernel/kevent.cpp.
// Verifies O(active) list invariants and full event-delivery semantics across:
//   - large kqueues (150+ idle EVFILT_USER / EVFILT_MACHPORT / EVFILT_READ + sparse active)
//   - truncated nevents drains on plain kqueues and workqueues
//   - level-triggered, EV_CLEAR, EV_ONESHOT, EV_DISPATCH, EV_DISPATCH2
//   - EV_ADD already-ready, EV_DISABLE -> EV_ENABLE while ready, EV_DELETE while active
//   - EVFILT_MACHPORT multi-message (more=true -> false) and peek-only
//   - EVFILT_TIMER re-arm clearing active state
//   - EVFILT_WORKLOOP foreign owner skip_wl, ownership release, park (qos=0), delete, watchdog
//   - close(kq) with active knotes and reset_after_fork()
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>

#include "../../kernel/kevent.cpp"

namespace idroid {

uint32_t g_log_mask;
void logf(const char*, ...) {}

static ThreadHost g_test_thread{};
static ThreadHost* g_cur_thread = nullptr;
ThreadHost* current_thread() { return g_cur_thread; }
bool thread_ending() { return false; }

int create_host_thread(pthread_t* t, const pthread_attr_t* attr, void* (*main)(void*), void* arg) {
  return pthread_create(t, attr, main, arg);
}

namespace shm {
bool wait(std::atomic<uint32_t>*, uint32_t, int64_t, bool*) { return false; }
}  // namespace shm

namespace commpage {
uint64_t absolute_time() {
  struct timespec ts {};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  uint64_t ns = static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
  return ns * kTimebaseDenom / kTimebaseNumer;
}
}  // namespace commpage

namespace darwin {
int err(int e) { return e; }
}  // namespace darwin

namespace trap {
bool icmp_poll_err_is_readable(int) { return false; }
bool necp_has_route_watch() { return false; }
void necp_route_event() {}
void necp_route_tick() {}
}  // namespace trap

namespace proc {
int32_t self_pid() { return 1; }
std::atomic<uint32_t>* events_word() { return nullptr; }
bool poll_children() { return false; }
void unwatch_exit(ExitWatch*) {}
bool event_state(int32_t, uint32_t*, uint32_t*, bool*, int32_t*, ExitWatch**) { return false; }
void post_signal(int32_t, int) {}
uint32_t signal_posts(int32_t, int) { return 0; }
void set_signal_watched(bool) {}
uint32_t watch_signal(int32_t) { return 0; }
}  // namespace proc

namespace threads {
static std::atomic<int> g_wq_reqs[2];
static std::atomic<int> g_wl_reqs{0};
static std::atomic<uint64_t> g_last_wl{0};
void kevent_request(bool manager) { g_wq_reqs[manager ? 1 : 0].fetch_add(1, std::memory_order_relaxed); }
void workloop_request(uint64_t id, int32_t) {
  g_last_wl.store(id, std::memory_order_release);
  g_wl_reqs.fetch_add(1, std::memory_order_acq_rel);
}
}  // namespace threads

namespace ipc {
struct MockPort {
  int msgs = 0;
  ReadyHook hook = nullptr;
  uint64_t cookie = 0;
};
constexpr uint32_t kMaxMockPorts = 256;
constexpr uint32_t kMockMsgSize = 24;
constexpr uint64_t kMachRcvLarge = 0x4;
constexpr uint64_t kMachRcvLargeIdentity = 0x8;
static std::mutex g_ipc_mu;
static MockPort g_ports[kMaxMockPorts];

static void mock_reset() {
  std::lock_guard<std::mutex> g(g_ipc_mu);
  for (auto& p : g_ports) p = {};
}

static void mock_enqueue(uint32_t port, int delta = 1) {
  ReadyHook h = nullptr;
  uint64_t c = 0;
  {
    std::lock_guard<std::mutex> g(g_ipc_mu);
    g_ports[port].msgs += delta;
    if (g_ports[port].msgs > 0) {
      h = g_ports[port].hook;
      c = g_ports[port].cookie;
    }
  }
  if (h) h(c);
}

static void mock_set_msgs(uint32_t port, int n) {
  std::lock_guard<std::mutex> g(g_ipc_mu);
  g_ports[port].msgs = n;
}

void set_ready_batch_hook(ReadyBatchHook) {}

void set_ready_hook(uint32_t name, ReadyHook hook, uint64_t cookie) {
  bool ready = false;
  {
    std::lock_guard<std::mutex> g(g_ipc_mu);
    if (name < kMaxMockPorts) {
      g_ports[name].hook = hook;
      g_ports[name].cookie = cookie;
      ready = g_ports[name].msgs > 0;
    }
  }
  if (ready && hook) hook(cookie);
}

void clear_ready_hook(uint32_t name, uint64_t cookie) {
  std::lock_guard<std::mutex> g(g_ipc_mu);
  if (name < kMaxMockPorts && g_ports[name].cookie == cookie) {
    g_ports[name].hook = nullptr;
    g_ports[name].cookie = 0;
  }
}

bool peek(uint32_t name, uint32_t* size, uint32_t* member) {
  std::lock_guard<std::mutex> g(g_ipc_mu);
  if (name >= kMaxMockPorts || g_ports[name].msgs <= 0) return false;
  if (size) *size = kMockMsgSize;
  if (member) *member = name;
  return true;
}

uint64_t receive_into(uint32_t name, uint64_t options, uint64_t buf, uint32_t cap,
                      uint32_t* out_size, uint32_t* out_member, bool* out_more) {
  std::lock_guard<std::mutex> g(g_ipc_mu);
  if (name >= kMaxMockPorts || g_ports[name].msgs <= 0) {
    if (out_more) *out_more = false;
    return MACH_RCV_TIMED_OUT;
  }
  if (out_member) *out_member = name;
  if (!buf || cap < kMockMsgSize) {
    if (options & kMachRcvLarge) {
      // Match kernel/ipc.cpp under MACH_RCV_LARGE: keep message queued and report size.
      if (buf && cap >= 8) std::memcpy(reinterpret_cast<uint8_t*>(buf) + 4, &kMockMsgSize, 4);
      if (buf && (options & kMachRcvLargeIdentity) && cap >= 16)
        std::memcpy(reinterpret_cast<uint8_t*>(buf) + 12, &name, 4);
      if (out_size) *out_size = kMockMsgSize;
      if (out_more) *out_more = true;
      return MACH_RCV_TOO_LARGE;
    }
    --g_ports[name].msgs;
    if (out_more) *out_more = g_ports[name].msgs > 0;
    return MACH_RCV_TOO_LARGE;
  }
  --g_ports[name].msgs;
  if (out_size) *out_size = kMockMsgSize;
  if (out_more) *out_more = g_ports[name].msgs > 0;
  std::memset(reinterpret_cast<void*>(buf), 0, kMockMsgSize);
  return MACH_MSG_SUCCESS;
}
}  // namespace ipc

namespace kevent {

// Keep layout compact: the active-list fields fit into existing padding holes.
static_assert(sizeof(Knote) == 200, "Knote must not grow");
static_assert(sizeof(Kq) == 56, "Kq must not grow");

namespace {

int g_failures = 0;

void check(bool ok, const char* what) {
  if (!ok) {
    ++g_failures;
    fprintf(stderr, "FAIL: %s\n", what);
  }
}

// Verifies the circular active-list structural invariant under g_lock and returns active length.
int check_active_invariants(int kq, int expected_active, const char* where) {
  KevHold h;
  const Kq& q = g_kqs[kq];
  int active_len = 0;
  bool bad = false;
  if (uint16_t head = q.active_head) {
    if (head > kMaxKnotes) {
      bad = true;
    } else {
      uint16_t cur = head;
      uint16_t prev = g_knotes[head - 1].active_prev;
      do {
        if (!cur || cur > kMaxKnotes || ++active_len > kMaxKnotes) {
          bad = true;
          break;
        }
        const Knote& k = g_knotes[cur - 1];
        if (!k.used || k.dying || !k.enabled || !k.active || !k.in_active || k.kq != kq ||
            k.active_prev != prev || !k.active_next || k.active_next > kMaxKnotes ||
            g_knotes[k.active_next - 1].active_prev != cur) {
          bad = true;
          break;
        }
        prev = cur;
        cur = k.active_next;
      } while (cur != head);
      if (!bad && g_knotes[head - 1].active_prev != prev) bad = true;
    }
  }
  int expected_from_kq = 0;
  for (uint16_t cur = q.knote_head; cur; cur = g_knotes[cur - 1].kq_next) {
    const Knote& k = g_knotes[cur - 1];
    bool should_be_active = k.used && !k.dying && k.enabled && k.active;
    if (should_be_active) ++expected_from_kq;
    if (k.in_active != should_be_active) bad = true;
    if (!k.in_active && (k.active_prev != 0 || k.active_next != 0)) bad = true;
  }
  if (active_len != expected_from_kq) bad = true;
  if (expected_active >= 0 && active_len != expected_active) bad = true;
  if (bad) {
    ++g_failures;
    fprintf(stderr, "FAIL: active invariant at %s (active_len=%d from_kq=%d expected=%d)\n",
            where, active_len, expected_from_kq, expected_active);
  }
  return active_len;
}

struct Event64 {
  uint64_t ident;
  int16_t filter;
  uint16_t flags;
  uint32_t fflags;
  int64_t data;
  uint64_t udata;
  uint64_t ext[2];
};
static_assert(sizeof(Event64) == 48);

int kevent64_call(int kq_fd, const Event64* changes, int nchanges, Event64* out, int nevents,
                  int64_t timeout_ms) {
  int64_t ts[2] = {timeout_ms / 1000, (timeout_ms % 1000) * 1000000ll};
  uint64_t args[8] = {
      static_cast<uint64_t>(kq_fd),
      reinterpret_cast<uint64_t>(changes),
      static_cast<uint64_t>(nchanges),
      reinterpret_cast<uint64_t>(out),
      static_cast<uint64_t>(nevents),
      0,
      timeout_ms >= 0 ? reinterpret_cast<uint64_t>(ts) : 0,
      0,
  };
  trap::Ctx ctx{};
  auto r = kevent(ctx, 369, args);
  return r.err ? -r.err : static_cast<int>(r.v0);
}

int kq_slot_of(int kq_fd) {
  KevHold h;
  return kq_from_fd(kq_fd);
}

void wait_active_len(int kq_slot, int want, int timeout_ms = 2000) {
  for (int elapsed = 0; elapsed < timeout_ms; elapsed += 5) {
    int len = 0;
    {
      KevHold h;
      if (uint16_t head = g_kqs[kq_slot].active_head) {
        uint16_t cur = head;
        do {
          ++len;
          cur = g_knotes[cur - 1].active_next;
        } while (cur != head && len <= kMaxKnotes);
      }
    }
    if (len == want) return;
    struct timespec ts = {0, 5000000};
    nanosleep(&ts, nullptr);
  }
}

void test_large_sparse_and_truncation() {
  ipc::mock_reset();
  auto kr = kqueue_create();
  check(!kr.err && kr.v0 > 0, "large: kqueue_create");
  int kq_fd = static_cast<int>(kr.v0);
  int kq = kq_slot_of(kq_fd);

  constexpr int kIdleUsers = 60;
  constexpr int kIdlePorts = 60;
  constexpr int kIdlePipes = 30;
  int pipes[kIdlePipes][2];
  for (int i = 0; i < kIdlePipes; ++i) check(pipe(pipes[i]) == 0, "large: pipe");

  for (int i = 0; i < kIdleUsers; ++i) {
    Event64 ch{static_cast<uint64_t>(1000 + i), EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0,
               static_cast<uint64_t>(i), {}};
    check(kevent64_call(kq_fd, &ch, 1, nullptr, 0, 0) == 0, "large: add user");
  }
  uint8_t rcv_buf[64]{};
  for (int i = 0; i < kIdlePorts; ++i) {
    Event64 ch{static_cast<uint64_t>(1 + i), EVFILT_MACHPORT, EV_ADD, MACH_RCV_MSG, 0,
               static_cast<uint64_t>(i),
               {reinterpret_cast<uint64_t>(rcv_buf), sizeof(rcv_buf)}};
    check(kevent64_call(kq_fd, &ch, 1, nullptr, 0, 0) == 0, "large: add machport");
  }
  for (int i = 0; i < kIdlePipes; ++i) {
    Event64 ch{static_cast<uint64_t>(pipes[i][0]), EVFILT_READ, EV_ADD, 0, 0,
               static_cast<uint64_t>(i), {}};
    check(kevent64_call(kq_fd, &ch, 1, nullptr, 0, 0) == 0, "large: add read");
  }
  check_active_invariants(kq, 0, "large: 150 idle knotes");

  // Trigger 1 user, 1 machport, 1 read pipe out of 150 idle knotes.
  Event64 trig{1037, EVFILT_USER, 0, NOTE_TRIGGER, 0, 0, {}};
  check(kevent64_call(kq_fd, &trig, 1, nullptr, 0, 0) == 0, "large: trigger user");
  ipc::mock_enqueue(42, 1);
  check(write(pipes[17][1], "abc", 3) == 3, "large: write pipe");
  wait_active_len(kq, 3);
  check_active_invariants(kq, 3, "large: 3 sparse active");

  Event64 out[8]{};
  int n = kevent64_call(kq_fd, nullptr, 0, out, 8, 1000);
  check(n == 3, "large: collect 3 sparse events");
  bool saw_user = false, saw_port = false, saw_read = false;
  for (int i = 0; i < n; ++i) {
    if (out[i].filter == EVFILT_USER && out[i].ident == 1037) saw_user = true;
    if (out[i].filter == EVFILT_MACHPORT && out[i].ident == 42 &&
        out[i].fflags == ipc::MACH_MSG_SUCCESS &&
        out[i].ext[0] == reinterpret_cast<uint64_t>(rcv_buf) &&
        out[i].ext[1] == ipc::kMockMsgSize)
      saw_port = true;
    if (out[i].filter == EVFILT_READ && out[i].ident == static_cast<uint64_t>(pipes[17][0]) &&
        out[i].data == 3)
      saw_read = true;
  }
  check(saw_user && saw_port && saw_read, "large: all 3 sparse events match");
  // Wait for epoll_main to consume the re-armed EPOLLONESHOT while bytes remain in the pipe.
  wait_active_len(kq, 1);
  char buf[8];
  check(read(pipes[17][0], buf, sizeof buf) == 3, "large: drain pipe");
  // Drain the now-stale read wakeup before checking idle state.
  kevent64_call(kq_fd, nullptr, 0, out, 8, 0);
  check(kevent64_call(kq_fd, nullptr, 0, out, 8, 0) == 0, "large: empty after drain");
  check_active_invariants(kq, 0, "large: drained back to 0");

  // Truncated nevents drain across 7 active knotes (with 150 registered).
  uint64_t fired_ids[7] = {1002, 1011, 1020, 1029, 1041, 1050, 1058};
  for (uint64_t id : fired_ids) {
    Event64 t{id, EVFILT_USER, 0, NOTE_TRIGGER, 0, 0, {}};
    check(kevent64_call(kq_fd, &t, 1, nullptr, 0, 0) == 0, "trunc: trigger");
  }
  check_active_invariants(kq, 7, "trunc: 7 active");
  bool seen[7]{};
  auto record_batch = [&](const Event64* evs, int cnt) {
    for (int i = 0; i < cnt; ++i) {
      bool matched = false;
      for (int j = 0; j < 7; ++j) {
        if (evs[i].ident == fired_ids[j]) {
          check(!seen[j], "trunc: no duplicate event");
          seen[j] = true;
          matched = true;
        }
      }
      check(matched, "trunc: unexpected ident");
    }
  };
  int n1 = kevent64_call(kq_fd, nullptr, 0, out, 3, 0);
  check(n1 == 3, "trunc: first batch 3");
  record_batch(out, n1);
  check_active_invariants(kq, 4, "trunc: 4 remain");

  int n2 = kevent64_call(kq_fd, nullptr, 0, out, 2, 0);
  check(n2 == 2, "trunc: second batch 2");
  record_batch(out, n2);
  check_active_invariants(kq, 2, "trunc: 2 remain");

  int n3 = kevent64_call(kq_fd, nullptr, 0, out, 8, 0);
  check(n3 == 2, "trunc: final batch 2");
  record_batch(out, n3);
  check_active_invariants(kq, 0, "trunc: 0 remain");
  for (int j = 0; j < 7; ++j) check(seen[j], "trunc: every event delivered");

  fd_closed(kq_fd);
  close(kq_fd);
  for (int i = 0; i < kIdlePipes; ++i) {
    fd_closed(pipes[i][0]);
    close(pipes[i][0]);
    close(pipes[i][1]);
  }
  check(!g_kqs[kq].used && g_kqs[kq].knote_head == 0 && g_kqs[kq].active_head == 0,
        "large: close(kq) reclaimed slot and lists");
}

void test_flags_and_mutations() {
  ipc::mock_reset();
  auto kr = kqueue_create();
  int kq_fd = static_cast<int>(kr.v0);
  int kq = kq_slot_of(kq_fd);
  Event64 ev{};

  // Level-triggered EVFILT_USER stays active across collects until disabled/deleted.
  Event64 lvl{1, EVFILT_USER, EV_ADD, NOTE_TRIGGER, 0, 0x11, {}};
  check(kevent64_call(kq_fd, &lvl, 1, &ev, 1, 0) == 1 && ev.ident == 1, "level: 1st collect");
  check_active_invariants(kq, 1, "level: stays active after 1st collect");
  check(kevent64_call(kq_fd, nullptr, 0, &ev, 1, 0) == 1 && ev.ident == 1, "level: 2nd collect");
  check_active_invariants(kq, 1, "level: stays active after 2nd collect");
  Event64 dis{1, EVFILT_USER, EV_DISABLE, 0, 0, 0, {}};
  check(kevent64_call(kq_fd, &dis, 1, nullptr, 0, 0) == 0, "level: disable");
  check_active_invariants(kq, 0, "level: removed on EV_DISABLE");
  check(kevent64_call(kq_fd, nullptr, 0, &ev, 1, 0) == 0, "level: quiet while disabled");
  Event64 ena{1, EVFILT_USER, EV_ENABLE, 0, 0, 0, {}};
  check(kevent64_call(kq_fd, &ena, 1, &ev, 1, 0) == 1 && ev.ident == 1, "level: re-enable delivers");
  check_active_invariants(kq, 1, "level: active after EV_ENABLE");
  Event64 del{1, EVFILT_USER, EV_DELETE, 0, 0, 0, {}};
  check(kevent64_call(kq_fd, &del, 1, nullptr, 0, 0) == 0, "level: delete while active");
  check_active_invariants(kq, 0, "level: empty after delete");

  // EV_ONESHOT removes and deletes on delivery.
  Event64 one{2, EVFILT_USER, EV_ADD | EV_ONESHOT, NOTE_TRIGGER, 0, 0, {}};
  check(kevent64_call(kq_fd, &one, 1, &ev, 1, 0) == 1 && ev.ident == 2, "oneshot: delivers once");
  check_active_invariants(kq, 0, "oneshot: removed after delivery");
  Event64 one_en{2, EVFILT_USER, EV_ENABLE, 0, 0, 0, {}};
  check(kevent64_call(kq_fd, &one_en, 1, nullptr, 0, 0) == -d::ENOENT_, "oneshot: deleted");

  // EV_DISPATCH (level) disables on delivery and re-fires on EV_ENABLE without re-trigger.
  Event64 disp_lvl{3, EVFILT_USER, EV_ADD | EV_DISPATCH, NOTE_TRIGGER, 0, 0, {}};
  check(kevent64_call(kq_fd, &disp_lvl, 1, &ev, 1, 0) == 1 && ev.ident == 3, "dispatch-lvl: 1st");
  check_active_invariants(kq, 0, "dispatch-lvl: disabled removes from active");
  check(kevent64_call(kq_fd, nullptr, 0, &ev, 1, 0) == 0, "dispatch-lvl: quiet while disabled");
  Event64 disp_en{3, EVFILT_USER, EV_ENABLE, 0, 0, 0, {}};
  check(kevent64_call(kq_fd, &disp_en, 1, &ev, 1, 0) == 1 && ev.ident == 3, "dispatch-lvl: EV_ENABLE");
  check_active_invariants(kq, 0, "dispatch-lvl: disabled again");
  Event64 disp_del{3, EVFILT_USER, EV_DELETE, 0, 0, 0, {}};
  check(kevent64_call(kq_fd, &disp_del, 1, nullptr, 0, 0) == 0, "dispatch-lvl: delete");

  // EV_DISPATCH | EV_CLEAR: trigger while disabled stays off active list until EV_ENABLE.
  Event64 disp_clr{4, EVFILT_USER, EV_ADD | EV_DISPATCH | EV_CLEAR, NOTE_TRIGGER, 0, 0, {}};
  check(kevent64_call(kq_fd, &disp_clr, 1, &ev, 1, 0) == 1 && ev.ident == 4, "dispatch-clr: 1st");
  check_active_invariants(kq, 0, "dispatch-clr: inactive after delivery");
  Event64 disp_retrig{4, EVFILT_USER, 0, NOTE_TRIGGER, 0, 0, {}};
  check(kevent64_call(kq_fd, &disp_retrig, 1, nullptr, 0, 0) == 0, "dispatch-clr: trig while disabled");
  check_active_invariants(kq, 0, "dispatch-clr: stays off active list while disabled");
  check(kevent64_call(kq_fd, nullptr, 0, &ev, 1, 0) == 0, "dispatch-clr: no delivery while disabled");
  Event64 disp_clr_en{4, EVFILT_USER, EV_ENABLE, 0, 0, 0, {}};
  check(kevent64_call(kq_fd, &disp_clr_en, 1, &ev, 1, 0) == 1 && ev.ident == 4,
        "dispatch-clr: EV_ENABLE delivers pending trigger");
  check_active_invariants(kq, 0, "dispatch-clr: inactive again");
  Event64 disp_clr_del{4, EVFILT_USER, EV_DELETE, 0, 0, 0, {}};
  check(kevent64_call(kq_fd, &disp_clr_del, 1, nullptr, 0, 0) == 0, "dispatch-clr: delete");

  // EV_DISPATCH2 | EV_ONESHOT: disabled (not deleted), deferred delete returns EINPROGRESS.
  Event64 d2{5, EVFILT_USER, EV_ADD | EV_DISPATCH | EV_UDATA_SPECIFIC | EV_ONESHOT,
             NOTE_TRIGGER, 0, 0x55, {}};
  check(kevent64_call(kq_fd, &d2, 1, &ev, 1, 0) == 1 && ev.ident == 5, "dispatch2: delivers");
  check_active_invariants(kq, 0, "dispatch2: off active list");
  Event64 d2_def{5, EVFILT_USER, EV_DELETE | EV_DISPATCH | EV_UDATA_SPECIFIC, 0, 0, 0x55, {}};
  check(kevent64_call(kq_fd, &d2_def, 1, nullptr, 0, 0) == -d::EINPROGRESS_,
        "dispatch2: deferred delete EINPROGRESS");
  Event64 d2_ack{5, EVFILT_USER, EV_DELETE | EV_ENABLE | EV_DISPATCH | EV_UDATA_SPECIFIC,
                 0, 0, 0x55, {}};
  check(kevent64_call(kq_fd, &d2_ack, 1, nullptr, 0, 0) == 0, "dispatch2: owner delete");
  check_active_invariants(kq, 0, "dispatch2: cleaned up");

  // EV_DELETE while active at middle, head, and tail of circular active list.
  for (uint64_t id = 10; id < 15; ++id) {
    Event64 a{id, EVFILT_USER, EV_ADD | EV_CLEAR, NOTE_TRIGGER, 0, 0, {}};
    check(kevent64_call(kq_fd, &a, 1, nullptr, 0, 0) == 0, "del-active: add");
  }
  // Tail-inserted active list order: [10, 11, 12, 13, 14]. Delete middle (12), head (10), tail (14).
  check_active_invariants(kq, 5, "del-active: 5 active");
  for (uint64_t victim : {12ull, 10ull, 14ull}) {
    Event64 rm{victim, EVFILT_USER, EV_DELETE, 0, 0, 0, {}};
    check(kevent64_call(kq_fd, &rm, 1, nullptr, 0, 0) == 0, "del-active: delete");
    check_active_invariants(kq, -1, "del-active: invariant after delete");
  }
  check_active_invariants(kq, 2, "del-active: 2 remain");
  Event64 rem[4]{};
  int nr = kevent64_call(kq_fd, nullptr, 0, rem, 4, 0);
  check(nr == 2 && rem[0].ident == 11 && rem[1].ident == 13, "del-active: survivors 11 and 13");
  check_active_invariants(kq, 0, "del-active: drained");

  // No starvation under nevents=1 when a level-triggered EV_DISPATCH event A is
  // re-enabled on every kevent call while event B is pending.
  Event64 starve_a{201, EVFILT_USER, EV_ADD | EV_DISPATCH, NOTE_TRIGGER, 0, 0, {}};
  Event64 starve_b{202, EVFILT_USER, EV_ADD | EV_DISPATCH, NOTE_TRIGGER, 0, 0, {}};
  check(kevent64_call(kq_fd, &starve_a, 1, nullptr, 0, 0) == 0, "fair-dispatch: add A");
  check(kevent64_call(kq_fd, &starve_b, 1, nullptr, 0, 0) == 0, "fair-dispatch: add B");
  check_active_invariants(kq, 2, "fair-dispatch: A and B active");
  check(kevent64_call(kq_fd, nullptr, 0, &ev, 1, 0) == 1 && ev.ident == 201,
        "fair-dispatch: 1st delivers A");
  check_active_invariants(kq, 1, "fair-dispatch: B remains pending");
  Event64 reen_a{201, EVFILT_USER, EV_ENABLE, 0, 0, 0, {}};
  Event64 reen_b{202, EVFILT_USER, EV_ENABLE, 0, 0, 0, {}};
  // Re-enabling A queues it at the tail behind B, so B is delivered next.
  check(kevent64_call(kq_fd, &reen_a, 1, &ev, 1, 0) == 1 && ev.ident == 202,
        "fair-dispatch: 2nd delivers B instead of starving it");
  check_active_invariants(kq, 1, "fair-dispatch: A queued behind");
  check(kevent64_call(kq_fd, &reen_b, 1, &ev, 1, 0) == 1 && ev.ident == 201,
        "fair-dispatch: 3rd alternates back to A");
  check(kevent64_call(kq_fd, &reen_a, 1, &ev, 1, 0) == 1 && ev.ident == 202,
        "fair-dispatch: 4th alternates back to B");
  check(kevent64_call(kq_fd, nullptr, 0, &ev, 1, 0) == 1 && ev.ident == 201,
        "fair-dispatch: drain A");
  check_active_invariants(kq, 0, "fair-dispatch: both disabled");
  Event64 del_sa{201, EVFILT_USER, EV_DELETE, 0, 0, 0, {}};
  Event64 del_sb{202, EVFILT_USER, EV_DELETE, 0, 0, 0, {}};
  check(kevent64_call(kq_fd, &del_sa, 1, nullptr, 0, 0) == 0, "fair-dispatch: delete A");
  check(kevent64_call(kq_fd, &del_sb, 1, nullptr, 0, 0) == 0, "fair-dispatch: delete B");

  // Plain level-triggered event also round-robins behind pending work on nevents=1.
  Event64 rr_a{203, EVFILT_USER, EV_ADD, NOTE_TRIGGER, 0, 0, {}};
  Event64 rr_b{204, EVFILT_USER, EV_ADD | EV_CLEAR, NOTE_TRIGGER, 0, 0, {}};
  check(kevent64_call(kq_fd, &rr_a, 1, nullptr, 0, 0) == 0, "fair-level: add A");
  check(kevent64_call(kq_fd, &rr_b, 1, nullptr, 0, 0) == 0, "fair-level: add B");
  check(kevent64_call(kq_fd, nullptr, 0, &ev, 1, 0) == 1 && ev.ident == 203,
        "fair-level: 1st delivers A");
  check_active_invariants(kq, 2, "fair-level: A requeued behind B");
  check(kevent64_call(kq_fd, nullptr, 0, &ev, 1, 0) == 1 && ev.ident == 204,
        "fair-level: 2nd delivers B");
  check_active_invariants(kq, 1, "fair-level: A remains active");
  Event64 del_rra{203, EVFILT_USER, EV_DELETE, 0, 0, 0, {}};
  Event64 del_rrb{204, EVFILT_USER, EV_DELETE, 0, 0, 0, {}};
  check(kevent64_call(kq_fd, &del_rra, 1, nullptr, 0, 0) == 0, "fair-level: delete A");
  check(kevent64_call(kq_fd, &del_rrb, 1, nullptr, 0, 0) == 0, "fair-level: delete B");
  check_active_invariants(kq, 0, "fair-level: cleaned up");

  // EV_ADD | EV_DISABLE on already-ready Mach port and EVFILT_USER(NOTE_TRIGGER), then EV_ENABLE.
  uint8_t rcv_buf[64]{};
  ipc::mock_set_msgs(70, 1);
  Event64 dis_port{70, EVFILT_MACHPORT, EV_ADD | EV_DISABLE, MACH_RCV_MSG, 0, 0,
                   {reinterpret_cast<uint64_t>(rcv_buf), sizeof(rcv_buf)}};
  Event64 dis_user{71, EVFILT_USER, EV_ADD | EV_DISABLE | EV_CLEAR, NOTE_TRIGGER, 0, 0, {}};
  check(kevent64_call(kq_fd, &dis_port, 1, nullptr, 0, 0) == 0, "dis-add: port");
  check(kevent64_call(kq_fd, &dis_user, 1, nullptr, 0, 0) == 0, "dis-add: user");
  check_active_invariants(kq, 0, "dis-add: both off active list");
  check(kevent64_call(kq_fd, nullptr, 0, rem, 4, 0) == 0, "dis-add: nothing delivered");
  dis_port.flags = EV_ENABLE;
  dis_user.flags = EV_ENABLE;
  check(kevent64_call(kq_fd, &dis_port, 1, nullptr, 0, 0) == 0, "dis-add: enable port");
  check(kevent64_call(kq_fd, &dis_user, 1, nullptr, 0, 0) == 0, "dis-add: enable user");
  check_active_invariants(kq, 2, "dis-add: both on active list");
  nr = kevent64_call(kq_fd, nullptr, 0, rem, 4, 0);
  check(nr == 2 && rem[0].ident == 70 && rem[0].fflags == ipc::MACH_MSG_SUCCESS &&
            rem[0].ext[0] == reinterpret_cast<uint64_t>(rcv_buf) &&
            rem[0].ext[1] == ipc::kMockMsgSize && rem[1].ident == 71,
        "dis-add: both delivered on enable");
  check_active_invariants(kq, 0, "dis-add: both drained");

  // EV_DISABLE on a live Mach port, message arrives while disabled, then EV_ENABLE delivers it.
  dis_port.flags = EV_DISABLE;
  check(kevent64_call(kq_fd, &dis_port, 1, nullptr, 0, 0) == 0, "dis-mp: disable");
  ipc::mock_enqueue(70, 1);
  check_active_invariants(kq, 0, "dis-mp: stays off active list while disabled");
  check(kevent64_call(kq_fd, nullptr, 0, &ev, 1, 0) == 0, "dis-mp: quiet while disabled");
  dis_port.flags = EV_ENABLE;
  check(kevent64_call(kq_fd, &dis_port, 1, &ev, 1, 0) == 1 && ev.ident == 70 &&
            ev.fflags == ipc::MACH_MSG_SUCCESS &&
            ev.ext[0] == reinterpret_cast<uint64_t>(rcv_buf) &&
            ev.ext[1] == ipc::kMockMsgSize,
        "dis-mp: EV_ENABLE delivers arrival");
  check_active_invariants(kq, 0, "dis-mp: drained");

  // EVFILT_SOCK fflags modification toggles active membership cleanly.
  int sv[2];
  check(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "sock: socketpair");
  Event64 sk{static_cast<uint64_t>(sv[0]), EVFILT_SOCK, EV_ADD, kReadClosed, 0, 0, {}};
  check(kevent64_call(kq_fd, &sk, 1, nullptr, 0, 0) == 0, "sock: add");
  check(shutdown(sv[1], SHUT_WR) == 0, "sock: peer FIN");
  wait_active_len(kq, 1);
  check_active_invariants(kq, 1, "sock: FIN active");
  // Drop kReadClosed from fflags before collecting: must clear active and leave active list.
  sk.fflags = kWriteClosed;
  check(kevent64_call(kq_fd, &sk, 1, nullptr, 0, 0) == 0, "sock: switch fflags to writeclosed");
  check_active_invariants(kq, 0, "sock: removed from active when fflags drop asserted state");
  // Re-subscribe to kReadClosed: already asserted in sock_state, so must re-enter active list.
  sk.fflags = kReadClosed;
  check(kevent64_call(kq_fd, &sk, 1, nullptr, 0, 0) == 0, "sock: restore fflags to readclosed");
  check_active_invariants(kq, 1, "sock: re-added to active on resubscribe");
  check(kevent64_call(kq_fd, nullptr, 0, &ev, 1, 0) == 1 && ev.filter == EVFILT_SOCK &&
            (ev.fflags & kReadClosed) != 0,
        "sock: delivers readclosed");
  check_active_invariants(kq, 0, "sock: drained");
  fd_closed(sv[0]);
  close(sv[0]);
  close(sv[1]);

  // EVFILT_MACHPORT already-ready on EV_ADD, multi-message (more=true -> false),
  // undersized MACH_RCV_TOO_LARGE preservation, and peek-only.
  ipc::mock_set_msgs(80, 2);
  Event64 mp_rcv{80, EVFILT_MACHPORT, EV_ADD, MACH_RCV_MSG, 0, 0,
                 {reinterpret_cast<uint64_t>(rcv_buf), sizeof(rcv_buf)}};
  check(kevent64_call(kq_fd, &mp_rcv, 1, nullptr, 0, 0) == 0, "mp-more: add already-ready");
  check_active_invariants(kq, 1, "mp-more: active immediately");
  check(kevent64_call(kq_fd, nullptr, 0, &ev, 1, 0) == 1 && ev.ident == 80 &&
            ev.fflags == ipc::MACH_MSG_SUCCESS &&
            ev.ext[0] == reinterpret_cast<uint64_t>(rcv_buf) &&
            ev.ext[1] == ipc::kMockMsgSize,
        "mp-more: msg 1");
  check_active_invariants(kq, 1, "mp-more: stays active while more=true");
  check(kevent64_call(kq_fd, nullptr, 0, &ev, 1, 0) == 1 && ev.ident == 80 &&
            ev.fflags == ipc::MACH_MSG_SUCCESS &&
            ev.ext[0] == reinterpret_cast<uint64_t>(rcv_buf) &&
            ev.ext[1] == ipc::kMockMsgSize,
        "mp-more: msg 2");
  check_active_invariants(kq, 0, "mp-more: removed once drained");
  check(kevent64_call(kq_fd, nullptr, 0, &ev, 1, 0) == 0, "mp-more: empty");

  // Undersized MACH_RCV_MSG reports MACH_RCV_TOO_LARGE, keeps message queued and knote active.
  uint8_t tiny_buf[8]{};
  ipc::mock_set_msgs(82, 1);
  Event64 mp_large{82, EVFILT_MACHPORT, EV_ADD, MACH_RCV_MSG, 0, 0,
                   {reinterpret_cast<uint64_t>(tiny_buf), sizeof(tiny_buf)}};
  check(kevent64_call(kq_fd, &mp_large, 1, &ev, 1, 0) == 1 && ev.ident == 82 &&
            ev.fflags == ipc::MACH_RCV_TOO_LARGE && ev.ext[0] == 0 &&
            ev.ext[1] == ipc::kMockMsgSize && ev.data == 82,
        "mp-large: undersized returns MACH_RCV_TOO_LARGE");
  uint32_t reported_need = 0;
  std::memcpy(&reported_need, tiny_buf + 4, 4);
  check(reported_need == ipc::kMockMsgSize, "mp-large: wrote needed size to header");
  check_active_invariants(kq, 1, "mp-large: stays active while message preserved");
  mp_large.ext[0] = reinterpret_cast<uint64_t>(rcv_buf);
  mp_large.ext[1] = sizeof(rcv_buf);
  check(kevent64_call(kq_fd, &mp_large, 1, &ev, 1, 0) == 1 && ev.ident == 82 &&
            ev.fflags == ipc::MACH_MSG_SUCCESS &&
            ev.ext[0] == reinterpret_cast<uint64_t>(rcv_buf) &&
            ev.ext[1] == ipc::kMockMsgSize,
        "mp-large: retry with full buffer drains preserved message");
  check_active_invariants(kq, 0, "mp-large: removed once drained");
  check(kevent64_call(kq_fd, nullptr, 0, &ev, 1, 0) == 0, "mp-large: empty after drain");

  ipc::mock_set_msgs(81, 1);
  Event64 mp_peek{81, EVFILT_MACHPORT, EV_ADD, 0, 0, 0, {}};
  check(kevent64_call(kq_fd, &mp_peek, 1, nullptr, 0, 0) == 0, "mp-peek: add already-ready");
  check_active_invariants(kq, 1, "mp-peek: active");
  check(kevent64_call(kq_fd, nullptr, 0, &ev, 1, 0) == 1 && ev.ident == 81, "mp-peek: 1st");
  check_active_invariants(kq, 1, "mp-peek: stays active");
  check(kevent64_call(kq_fd, nullptr, 0, &ev, 1, 0) == 1 && ev.ident == 81, "mp-peek: 2nd");
  ipc::mock_set_msgs(81, 0);
  check(kevent64_call(kq_fd, nullptr, 0, &ev, 1, 0) == 0, "mp-peek: empty once drained");
  check_active_invariants(kq, 0, "mp-peek: removed on empty peek");

  // EVFILT_READ level-triggered vs EV_CLEAR on already-readable pipes.
  int p_lvl[2], p_edge[2];
  check(pipe(p_lvl) == 0 && pipe(p_edge) == 0, "pipes: create");
  check(write(p_lvl[1], "abcd", 4) == 4 && write(p_edge[1], "xyz", 3) == 3, "pipes: prefill");
  Event64 r_lvl{static_cast<uint64_t>(p_lvl[0]), EVFILT_READ, EV_ADD, 0, 0, 0, {}};
  check(kevent64_call(kq_fd, &r_lvl, 1, nullptr, 0, 0) == 0, "read-lvl: add");
  check(kevent64_call(kq_fd, nullptr, 0, &ev, 1, 1000) == 1 && ev.data == 4, "read-lvl: 4 bytes");
  char tmp[8];
  check(read(p_lvl[0], tmp, 2) == 2, "read-lvl: consume 2");
  check(kevent64_call(kq_fd, nullptr, 0, &ev, 1, 1000) == 1 && ev.data == 2, "read-lvl: re-fires 2");
  // Wait for epoll_main to consume the re-armed EPOLLONESHOT before draining the last bytes.
  wait_active_len(kq, 1);
  check(read(p_lvl[0], tmp, 2) == 2, "read-lvl: drain last 2");
  kevent64_call(kq_fd, nullptr, 0, &ev, 1, 0);
  check(kevent64_call(kq_fd, nullptr, 0, &ev, 1, 0) == 0, "read-lvl: empty");
  check_active_invariants(kq, 0, "read-lvl: off active list");

  Event64 r_edge{static_cast<uint64_t>(p_edge[0]), EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, 0, {}};
  check(kevent64_call(kq_fd, &r_edge, 1, nullptr, 0, 0) == 0, "read-edge: add");
  check(kevent64_call(kq_fd, nullptr, 0, &ev, 1, 1000) == 1 && ev.data == 3, "read-edge: initial");
  check_active_invariants(kq, 0, "read-edge: cleared after delivery");
  check(kevent64_call(kq_fd, nullptr, 0, &ev, 1, 20) == 0, "read-edge: quiet without new edge");
  r_edge.flags = EV_ENABLE;
  check(kevent64_call(kq_fd, &r_edge, 1, &ev, 1, 1000) == 1 && ev.data == 3,
        "read-edge: EV_ENABLE re-polls ready fd");
  check_active_invariants(kq, 0, "read-edge: cleared after re-enable");

  // Active EVFILT_TIMER re-added with EV_ADD discards pending expiry and leaves active list.
  Event64 tmr{90, EVFILT_TIMER, EV_ADD, 0, 5, 0, {}};
  check(kevent64_call(kq_fd, &tmr, 1, nullptr, 0, 0) == 0, "timer: add 5ms");
  wait_active_len(kq, 1);
  check_active_invariants(kq, 1, "timer: expired and active");
  tmr.data = 60000;
  check(kevent64_call(kq_fd, &tmr, 1, nullptr, 0, 0) == 0, "timer: reset to 60s");
  check_active_invariants(kq, 0, "timer: removed from active list on reset");
  check(kevent64_call(kq_fd, nullptr, 0, &ev, 1, 0) == 0, "timer: no stale expiry");

  fd_closed(kq_fd);
  close(kq_fd);
  fd_closed(p_lvl[0]);
  fd_closed(p_edge[0]);
  close(p_lvl[0]);
  close(p_lvl[1]);
  close(p_edge[0]);
  close(p_edge[1]);
}

void test_workq_and_workloop() {
  ipc::mock_reset();
  // Workqueue: 120 idle + 20 active normal + 1 active manager.
  for (int i = 0; i < 120; ++i) {
    Kev idle{};
    idle.ident = 5000 + static_cast<uint64_t>(i);
    idle.filter = EVFILT_USER;
    idle.flags = EV_ADD | EV_CLEAR;
    idle.qos = 0x400;
    workq_apply(reinterpret_cast<uint64_t>(&idle), 1);
  }
  for (int i = 0; i < 20; ++i) {
    Kev act{};
    act.ident = 6000 + static_cast<uint64_t>(i);
    act.filter = EVFILT_USER;
    act.flags = EV_ADD | EV_ONESHOT;
    act.qos = 0x400;
    act.fflags = NOTE_TRIGGER;
    workq_apply(reinterpret_cast<uint64_t>(&act), 1);
  }
  Kev mgr{};
  mgr.ident = 7000;
  mgr.filter = EVFILT_USER;
  mgr.flags = EV_ADD | EV_ONESHOT;
  mgr.qos = kManagerQos;
  mgr.fflags = NOTE_TRIGGER;
  workq_apply(reinterpret_cast<uint64_t>(&mgr), 1);

  int wq = -1;
  {
    KevHold h;
    wq = workq_kq();
  }
  check_active_invariants(wq, 21, "workq: 21 active among 141 total");
  check(workq_pending(false) && workq_pending(true), "workq: both normal and manager pending");

  Kev out[16]{};
  uint64_t left = 0;
  bool pending = false;
  int nm = workq_collect(0, 0, reinterpret_cast<uint64_t>(out), 0, 0, &left, true);
  check(nm == 1 && out[0].ident == 7000, "workq: manager event delivered");
  check(!workq_pending(true) && workq_pending(false), "workq: manager drained, normal pending");
  check_active_invariants(wq, 20, "workq: 20 normal remain");

  int n1 = workq_collect(0, 0, reinterpret_cast<uint64_t>(out), 0, 0, &left, false, &pending);
  check(n1 == 16 && pending, "workq: 1st batch 16 with pending=true");
  check_active_invariants(wq, 4, "workq: 4 remain");

  int n2 = workq_collect(0, 0, reinterpret_cast<uint64_t>(out), 0, 0, &left, false, &pending);
  check(n2 == 4 && !pending && !workq_pending(false), "workq: 2nd batch 4 drains queue");
  check_active_invariants(wq, 0, "workq: drained to 0");

  // Clean up idle workqueue knotes.
  for (int i = 0; i < 120; ++i) {
    Kev rm{};
    rm.ident = 5000 + static_cast<uint64_t>(i);
    rm.filter = EVFILT_USER;
    rm.flags = EV_DELETE;
    workq_apply(reinterpret_cast<uint64_t>(&rm), 1);
  }
  check_active_invariants(wq, 0, "workq: idle cleanup");

  // Workloop: foreign owner skips EVFILT_WORKLOOP without mutating enabled,
  // then NOTE_WL_END_OWNERSHIP requests a thread via active_head.
  constexpr uint64_t kWlId = 0x9000;
  constexpr uint32_t kSelf = 0x103, kOther = 0x207;
  uint64_t owner_word = kOther;
  struct WlBatch {
    uint64_t id;
    Kev evs[16];
  } batch{};

  // Register 50 idle knotes on the workloop, plus an active EVFILT_WORKLOOP and active EVFILT_USER.
  trap::Ctx ctx{};
  for (int i = 0; i < 50; ++i) {
    Kev idle{};
    idle.ident = 8000 + static_cast<uint64_t>(i);
    idle.filter = EVFILT_USER;
    idle.flags = EV_ADD | EV_CLEAR;
    idle.qos = 0x400;
    uint64_t a[8] = {kWlId, reinterpret_cast<uint64_t>(&idle), 1, 0, 0, 0, 0, 0};
    check(kevent(ctx, 375, a).err == 0, "wl: add idle");
  }
  Kev wl_setup[2]{};
  wl_setup[0].ident = kWlId;
  wl_setup[0].filter = EVFILT_WORKLOOP;
  wl_setup[0].flags = EV_ADD | EV_ENABLE;
  wl_setup[0].qos = 0x400;
  wl_setup[0].fflags = NOTE_WL_THREAD_REQUEST | NOTE_WL_DISCOVER_OWNER;
  wl_setup[0].ext[1] = reinterpret_cast<uint64_t>(&owner_word);

  wl_setup[1].ident = 8999;
  wl_setup[1].filter = EVFILT_USER;
  wl_setup[1].flags = EV_ADD | EV_ONESHOT;
  wl_setup[1].qos = 0x400;
  wl_setup[1].fflags = NOTE_TRIGGER;

  uint64_t a_setup[8] = {kWlId, reinterpret_cast<uint64_t>(wl_setup), 2, 0, 0, 0, 0, 0};
  check(kevent(ctx, 375, a_setup).err == 0, "wl: setup");
  int wkq = -1;
  {
    KevHold h;
    wkq = find_workloop(kWlId, false);
  }
  check(wkq >= 0, "wl: found kq");
  check_active_invariants(wkq, 2, "wl: 2 active (wl + user)");

  int wn1 = workloop_collect(kWlId, 0, 0, reinterpret_cast<uint64_t>(batch.evs), 0, 0, &left,
                             false, kSelf);
  check(wn1 == 1 && batch.evs[0].ident == 8999, "wl: skips EVFILT_WORKLOOP under foreign owner");
  check_active_invariants(wkq, 1, "wl: EVFILT_WORKLOOP remains active");

  int req_before = threads::g_wl_reqs.load();
  int wn2 = workloop_collect(kWlId, 0, 0, reinterpret_cast<uint64_t>(batch.evs), 0, 0, &left,
                             true, kSelf);
  check(wn2 == 0 && threads::g_wl_reqs.load() == req_before,
        "wl: empty return does not request thread while foreign-owned");

  // Release foreign ownership: apply_workloop must see active_head and request a thread.
  owner_word = 0;
  g_test_thread.thread_port = kOther;
  g_cur_thread = &g_test_thread;
  Kev end_own{};
  end_own.ident = kWlId;
  end_own.filter = EVFILT_WORKLOOP;
  end_own.fflags = NOTE_WL_END_OWNERSHIP;
  uint64_t a_end[8] = {kWlId, reinterpret_cast<uint64_t>(&end_own), 1, 0, 0, 0, 0, 0};
  check(kevent(ctx, 375, a_end).err == 0, "wl: end ownership");
  g_cur_thread = nullptr;
  check(threads::g_wl_reqs.load() == req_before + 1, "wl: end ownership requests worker");

  int wn3 = workloop_collect(kWlId, 0, 0, reinterpret_cast<uint64_t>(batch.evs), 0, 0, &left,
                             false, kSelf);
  check(wn3 == 1 && batch.evs[0].filter == EVFILT_WORKLOOP, "wl: thread request delivered");
  check_active_invariants(wkq, 0, "wl: active list empty after delivery");
  check(workloop_collect(kWlId, 0, 0, reinterpret_cast<uint64_t>(batch.evs), 0, 0, &left,
                         true, kSelf) == 0,
        "wl: release servicer");

  // Park active thread request with qos=0, then re-activate and EV_DELETE while active.
  Kev wl_req = wl_setup[0];
  wl_req.fflags = NOTE_WL_THREAD_REQUEST;
  wl_req.ext[1] = 0;
  uint64_t a_req[8] = {kWlId, reinterpret_cast<uint64_t>(&wl_req), 1, 0, 0, 0, 0, 0};
  check(kevent(ctx, 375, a_req).err == 0, "wl: re-activate");
  check_active_invariants(wkq, 1, "wl: active before park");
  wl_req.qos = 0;
  check(kevent(ctx, 375, a_req).err == 0, "wl: park with qos=0");
  check_active_invariants(wkq, 0, "wl: removed from active on park");

  wl_req.qos = 0x400;
  check(kevent(ctx, 375, a_req).err == 0, "wl: re-activate before delete");
  check_active_invariants(wkq, 1, "wl: active before delete");
  // Exercise wl_watchdog_locked() detecting a stalled active workloop (requested=false).
  {
    KevHold h;
    g_kqs[wkq].requested = false;
    g_wl_stall[wkq] = 0;
    int before = threads::g_wl_reqs.load();
    check(wl_watchdog_locked(), "wl-watchdog: sees active workloop pass 1");
    check(threads::g_wl_reqs.load() == before, "wl-watchdog: waits for 2nd pass");
    check(wl_watchdog_locked(), "wl-watchdog: triggers recovery pass 2");
    check(threads::g_wl_reqs.load() == before + 1 && g_kqs[wkq].requested,
          "wl-watchdog: requested recovery thread");
  }
  wl_req.flags = EV_DELETE;
  check(kevent(ctx, 375, a_req).err == 0, "wl: delete while active");
  check_active_invariants(wkq, 0, "wl: removed on delete");
}

void test_reset_after_fork() {
  auto kr = kqueue_create();
  check(!kr.err && kr.v0 > 0, "fork-reset: parent kqueue_create");
  int kq_fd = static_cast<int>(kr.v0);
  int kq = kq_slot_of(kq_fd);
  Event64 u{999, EVFILT_USER, EV_ADD | EV_CLEAR, NOTE_TRIGGER, 0, 0, {}};
  check(kevent64_call(kq_fd, &u, 1, nullptr, 0, 0) == 0, "fork-reset: add active");
  check_active_invariants(kq, 1, "fork-reset: parent has 1 active before fork");

  // Exercise the real fork lifecycle: before_fork / fork / after_fork / reset_after_fork.
  before_fork();
  pid_t pid = fork();
  after_fork(pid == 0);
  if (pid == 0) {
    reset_after_fork();
    g_failures = 0;
    auto kr2 = kqueue_create();
    check(!kr2.err && kr2.v0 > 0, "fork-reset: child kqueue_create");
    int kq2_fd = static_cast<int>(kr2.v0);
    int kq2 = kq_slot_of(kq2_fd);
    check_active_invariants(kq2, 0, "fork-reset: child kq starts empty");
    Event64 u2{1234, EVFILT_USER, EV_ADD | EV_CLEAR, NOTE_TRIGGER, 0, 0, {}};
    Event64 out{};
    check(kevent64_call(kq2_fd, &u2, 1, &out, 1, 0) == 1 && out.ident == 1234,
          "fork-reset: child delivers after reset");
    check_active_invariants(kq2, 0, "fork-reset: child drained");
    fd_closed(kq2_fd);
    close(kq2_fd);
    _exit(g_failures ? 1 : 0);
  }
  check(pid > 0, "fork-reset: fork succeeded");
  int status = 0;
  check(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0,
        "fork-reset: child passed");

  // Parent's active knote must still be intact and deliverable after child fork/reset.
  check_active_invariants(kq, 1, "fork-reset: parent still active after fork");
  Event64 out{};
  check(kevent64_call(kq_fd, nullptr, 0, &out, 1, 0) == 1 && out.ident == 999,
        "fork-reset: parent delivers after fork");
  check_active_invariants(kq, 0, "fork-reset: parent drained");
  fd_closed(kq_fd);
  close(kq_fd);
}

}  // namespace
}  // namespace kevent
}  // namespace idroid

int main() {
  alarm(30);
  idroid::kevent::test_large_sparse_and_truncation();
  idroid::kevent::test_flags_and_mutations();
  idroid::kevent::test_workq_and_workloop();
  idroid::kevent::test_reset_after_fork();
  if (idroid::kevent::g_failures) return 1;
  puts("keventactivetest: all ok");
  return 0;
}
