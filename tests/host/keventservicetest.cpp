// SPDX-License-Identifier: GPL-3.0-or-later
// Link the real event collector with a synchronous IPC double. Run the competing
// collector exactly where a Mach lookup releases the event lock, without sleeps.
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>

#include "../../kernel/ipc.h"
#include "../../kernel/kevent.h"
#include "../../kernel/log.h"
#include "../../kernel/proc.h"
#include "../../kernel/shm.h"
#include "../../kernel/signals.h"
#include "../../kernel/threads.h"
#include "../../kernel/trap.h"

namespace {
using namespace idroid;
struct Event {
  uint64_t id;
  int16_t filter;
  uint16_t flags;
  int32_t qos;
  uint64_t udata;
  uint32_t fflags, xflags;
  int64_t data;
  uint64_t ext[4];
};
static_assert(sizeof(Event) == 72);
struct Batch {
  uint64_t id;
  Event events[16];
};
constexpr uint32_t kSelf = 0x103, kOther = 0x207;
constexpr int32_t kManager = 0x02000000;
unsigned requests[2], failures;
ipc::ReadyHook ready;
uint64_t token;
void (*on_peek)();
bool message;

void check(bool ok, const char* what) {
  if (!ok) {
    ++failures;
    fprintf(stderr, "FAIL: %s\n", what);
  }
}

int serve(uint64_t id, uint32_t thread, Event* changes, int count, Batch& batch, bool returning = false) {
  uint64_t left;
  return kevent::workloop_collect(id, reinterpret_cast<uint64_t>(changes), count,
      reinterpret_cast<uint64_t>(batch.events), 0, 0, &left, returning, thread);
}

void interleave() {
  Batch other{};
  Event trigger{99, -10, 0x11, 0x400, 0, 0x01000000, 0, 0, {}};
  check(serve(2, kOther, &trigger, 1, other) == 1 && other.events[0].id == 99, "other workloop");
}

void handoff() {
  Batch batch{};
  Event changes[] = {{69, -8, 1, 0x400, 0, 0, 0, 0, {}},
                     {71, -10, 0x11, 0x400, 0, 0x01000000, 0, 0, {}}};
  check(serve(3, kSelf, changes, 1, batch) == 0, "register empty port");
  changes[0].flags = 4;
  // EV_ENABLE drops the lock to check the port before collection starts.
  // Another worker takes this very queue and keeps it across the upcall.
  on_peek = [] {
    Batch other{};
    Event first{70, -10, 0x11, 0x400, 0, 0x01000000, 0, 0, {}};
    check(serve(3, kOther, &first, 1, other) == 1 && other.events[0].id == 70, "new servicer");
  };
  check(serve(3, kSelf, changes, 2, batch) == 0 && !on_peek, "respect servicer acquired during changes");
  constexpr uint32_t rebound = 0x30b;
  kevent::workloop_rebind_thread(3, kOther, rebound);
  check(serve(3, kOther, nullptr, 0, batch) == 0, "old port cannot drain after rebind");
  check(serve(3, rebound, nullptr, 0, batch, true) == 1 && batch.events[0].id == 71,
        "rebound servicer drains pending work");
  changes[0].flags = 2;
  check(serve(3, rebound, changes, 1, batch, true) == 0, "empty return releases service");
  check(serve(3, kSelf, changes + 1, 1, batch) == 1 && batch.events[0].id == 71,
        "another worker can take the idle queue");
  check(serve(3, kSelf, nullptr, 0, batch, true) == 0, "release final servicer");
}

void ownership(uint32_t owner, bool overlap, bool expected) {
  static uint64_t id = 10;
  ++id;
  uint64_t state = owner;
  // Insert the port first so the FIFO active scan visits it before NOTE_WL_THREAD_REQUEST.
  Event changes[] = {
      {id + 100, -8, 1, 0x400, 0, 0, 0, 0, {}},
      {id, -17, 1, 0x400, 0, 1, 0, 0, {0, reinterpret_cast<uint64_t>(&state), 0, 0}}};
  Batch result{};
  on_peek = overlap ? interleave : nullptr;
  int n = serve(id, kSelf, changes, 2, result);
  check(!on_peek, "port scanned");
  check(expected ? n == 1 && result.events[0].id == id : n == 0,
        expected ? "deliver to serving owner" : "defer for foreign owner");
  // Withdraw both registrations before their state goes out of scope.
  for (auto& change : changes) change.flags = 2;
  check(serve(id, kSelf, changes, 2, result) == 0, "withdraw");
}

void busy() {
  unsigned before = requests[0];
  for (int i = 0; i < 64; ++i) ready(token);  // burst on the port being inspected
  check(requests[0] == before, "no worker request for a busy port");
  check(!kevent::workq_pending(false), "no empty rescan for a busy port");
}

void busy_with_other_work() {
  busy();
  unsigned before = requests[0];
  Event other{52, -10, 0x11, 0x400, 0, 0x01000000, 0, 0, {}};
  kevent::workq_apply(reinterpret_cast<uint64_t>(&other), 1);
  check(requests[0] == before + 1 && kevent::workq_pending(false), "unrelated work still wakes");
  check(!kevent::workq_pending(true), "manager isolation");
}

void workq() {
  Event changes[] = {{51, -8, 1, 0x400, 0, 0, 0, 0, {}},
                     {53, -10, 0x11, kManager, 0, 0x01000000, 0, 0, {}}};
  kevent::workq_apply(reinterpret_cast<uint64_t>(changes), 2);
  Event events[16]{};
  uint64_t left;
  auto drain = [&](bool manager) {
    bool pending = false;
    int n = kevent::workq_collect(0, 0, reinterpret_cast<uint64_t>(events), 0, 0, &left, manager,
                                  manager ? nullptr : &pending);
    if (!manager) check(pending == kevent::workq_pending(false), "pending snapshot");
    return n;
  };
  check(requests[1] == 1 && drain(true) == 1 && events[0].id == 53, "manager delivery");
  on_peek = busy;
  check(drain(false) == 0 && !on_peek, "empty Mach lookup");
  check(kevent::workq_pending(false), "busy port rechecked after its producer finishes");
  on_peek = busy_with_other_work;
  check(drain(false) == 0 && !on_peek, "arrival while busy");
  check(kevent::workq_pending(false), "rescan after lookup");
  message = true;
  check(drain(false) == 2 && events[0].id == 51 && events[1].id == 52,
        "deliver pending port and unrelated work");
  message = false;
  check(drain(false) == 0, "clear level readiness");
  check(!kevent::workq_pending(false), "queue drained");

  Event burst[17]{};
  for (unsigned i = 0; i < 17; ++i) burst[i] = {100 + i, -10, 0x11, 0x400, 0, 0x01000000, 0, 0, {}};
  kevent::workq_apply(reinterpret_cast<uint64_t>(burst), 17);
  check(drain(false) == 16 && kevent::workq_pending(false), "full batch with work remaining");
  check(drain(false) == 1 && !kevent::workq_pending(false), "last worker drains remainder");
}
// A full batch (128) of ports that are found empty delivers nothing; the event behind it,
// whose wakeup is spent, is still delivered by the same collection.
void batch() {
  Event ports[130]{};
  for (unsigned i = 0; i < 130; ++i) ports[i] = {300 + i, -8, 1, 0x400, 0, 0, 0, 0, {}};
  kevent::workq_apply(reinterpret_cast<uint64_t>(ports), 130);
  Event user{200, -10, 0x11, 0x400, 0, 0x01000000, 0, 0, {}};
  kevent::workq_apply(reinterpret_cast<uint64_t>(&user), 1);  // tail-inserted: last scanned
  Event events[16]{};
  uint64_t left;
  int n = kevent::workq_collect(0, 0, reinterpret_cast<uint64_t>(events), 0, 0, &left, false, nullptr);
  check(n == 1 && events[0].id == 200, "event behind a batch of empty ports");
  for (auto& port : ports) port.flags = 2;
  kevent::workq_apply(reinterpret_cast<uint64_t>(ports), 130);
  check(!kevent::workq_pending(false), "batch drained");
}
// Darwin struct kevent64_s, for kevent64 (369) on an ordinary queue.
struct Event64 {
  uint64_t id;
  int16_t filter;
  uint16_t flags;
  uint32_t fflags;
  int64_t data;
  uint64_t udata;
  uint64_t ext[2];
};
static_assert(sizeof(Event64) == 48);

// kevent64 on queue kq: changes in, up to one event out, waiting up to `seconds`.
int kevent64(uint64_t kq, Event64* change, Event64* out, int64_t seconds) {
  int64_t timeout[2] = {seconds, 0};
  uint64_t args[8] = {kq, reinterpret_cast<uint64_t>(change), change ? 1u : 0u,
                      reinterpret_cast<uint64_t>(out), out ? 1u : 0u, 0,
                      reinterpret_cast<uint64_t>(timeout), 0};
  trap::Ctx ctx{};
  auto r = kevent::kevent(ctx, 369, args);
  return r.err ? -1 : static_cast<int>(r.v0);
}

int g_sv[2];
uint64_t g_observer;

// A descriptor already looked at in a collection, drained and armed again, becomes ready
// while a later knote's Mach lookup has dropped the lock. Its activation comes before the
// wait, so the wait has to end at once and the queue be looked at again.
void rearmed() {
  auto q = kevent::kqueue_create(), observer = kevent::kqueue_create();
  check(!q.err && !observer.err && !socketpair(AF_UNIX, SOCK_STREAM, 0, g_sv), "rearmed setup");
  g_observer = observer.v0;
  Event64 level{static_cast<uint64_t>(g_sv[0]), -1, 1, 0, 0, 0, {}};  // EVFILT_READ: scanned first
  Event64 port{400, -8, 1, 0, 0, 0, {}};  // EVFILT_MACHPORT, EV_ADD: active after level, found empty
  Event64 once{static_cast<uint64_t>(g_sv[0]), -1, 0x11, 0, 0, 0, {}};  // EV_ADD | EV_ONESHOT
  Event64 out{};
  kevent64(q.v0, &level, nullptr, 0);
  // The observer shares the descriptor's epoll registration: once it reports, so is the
  // queue's read watch active.
  kevent64(g_observer, &once, nullptr, 0);
  check(write(g_sv[1], "x", 1) == 1 && kevent64(g_observer, nullptr, &out, 5) == 1, "read watch active");
  char buf[8];
  check(read(g_sv[0], buf, sizeof buf) == 1, "drained");
  kevent64(q.v0, &port, nullptr, 0);
  on_peek = [] {
    Event64 again{static_cast<uint64_t>(g_sv[0]), -1, 0x11, 0, 0, 0, {}}, seen{};
    kevent64(g_observer, &again, nullptr, 0);
    check(write(g_sv[1], "y", 1) == 1 && kevent64(g_observer, nullptr, &seen, 5) == 1, "ready again during lookup");
  };
  timespec start, end;
  clock_gettime(CLOCK_MONOTONIC, &start);
  int n = kevent64(q.v0, nullptr, &out, 3);
  clock_gettime(CLOCK_MONOTONIC, &end);
  check(!on_peek, "port looked up");
  check(n == 1 && out.id == static_cast<uint64_t>(g_sv[0]) && out.filter == -1 && end.tv_sec - start.tv_sec < 2,
        "rearmed descriptor delivered without waiting");
  close(static_cast<int>(q.v0));
  close(static_cast<int>(g_observer));
  close(g_sv[0]);
  close(g_sv[1]);
}
}  // namespace

namespace idroid {
// signals.cpp's: no thread here is being ended by thread_terminate.
bool thread_ending() { return false; }
int create_host_thread(pthread_t* t, const pthread_attr_t* attr, void* (*main)(void*), void* arg) {
  return pthread_create(t, attr, main, arg);
}
namespace shm {
bool wait(std::atomic<uint32_t>*, uint32_t, int64_t, bool*) { return false; }
}
uint32_t g_log_mask;
void logf(const char*, ...) {}
ThreadHost* current_thread() { return nullptr; }
namespace commpage { uint64_t absolute_time() { return 0; } }
namespace darwin { int err(int e) { return e; } }
namespace proc {
std::atomic<uint32_t>* events_word() { return nullptr; }  // no process watcher
bool poll_children() { return false; }
int32_t self_pid() { return 1; }
void unwatch_exit(ExitWatch*) {}
bool event_state(int32_t, uint32_t*, uint32_t*, bool*, int32_t*, ExitWatch**) { return false; }
void post_signal(int32_t, int) {}
uint32_t signal_posts(int32_t, int) { return 0; }
void set_signal_watched(bool) {}
uint32_t watch_signal(int32_t) { return 0; }
}
namespace threads {
void workloop_request(uint64_t, int32_t) {}
void kevent_request(bool manager) { ++requests[manager]; }
}
namespace trap {
bool icmp_poll_err_is_readable(int) { return false; }
bool necp_has_route_watch() { return false; }
void necp_route_event() {}
void necp_route_tick() {}
}
namespace ipc {
void set_ready_batch_hook(ReadyBatchHook) {}
static void post(ReadyHook hook, uint64_t cookie) {
  ready = hook;
  token = cookie;
  ready(token);
}
void set_ready_hook(uint32_t, ReadyHook hook, uint64_t cookie) { post(hook, cookie); }
void clear_ready_hook(uint32_t) {}
// Also exercise this test when stacked with Maple #22's registration cookies.
void set_ready_hook(uint32_t, ReadyHook hook, uint64_t cookie, const std::atomic<uint64_t>*) {
  post(hook, cookie);
}
void clear_ready_hook(uint32_t, uint64_t) {}
bool peek(uint32_t, uint32_t*, uint32_t*) {
  if (auto run = on_peek) {
    on_peek = nullptr;
    run();
  }
  return message;
}
uint64_t receive_into(uint32_t, uint64_t, uint64_t, uint32_t, uint32_t*, uint32_t*, bool*) {
  std::abort();
}
}  // namespace ipc
}  // namespace idroid

int main() {
  ownership(kSelf, false, true);
  ownership(kSelf, true, true);
  ownership(kOther, true, false);
  ownership(0, true, true);
  handoff();
  workq();
  batch();
  rearmed();
  if (failures) return 1;
  puts("kevent: workloop ownership, workqueue rescan, batches and rearmed descriptors passed");
}
