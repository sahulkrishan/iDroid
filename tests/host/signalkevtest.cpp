// SPDX-License-Identifier: GPL-3.0-or-later

// Host test for EVFILT_SIGNAL: the ident is the signal number, the kernel sets EV_CLEAR, a
// signal posted to the watching process fires the knote with the count of signals posted
// since its last delivery (through the process watcher), and signals of another number or
// for another process leave it quiet.
#include <pthread.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>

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
// The posts of this process, by signal number, and the word the process watcher waits on.
static std::atomic<uint32_t> g_sig_events{0};
static std::atomic<uint32_t> g_posts[32];
int32_t self_pid() { return 100; }
std::atomic<uint32_t>* events_word() { return &g_sig_events; }
void post_signal(int32_t pid, int dsig) {
  if (pid == self_pid() && dsig >= 1 && dsig < 32) g_posts[dsig].fetch_add(1, std::memory_order_relaxed);
  shm::wake_all(&g_sig_events);
}
uint32_t signal_posts(int32_t pid, int dsig) {
  return pid == self_pid() && dsig >= 1 && dsig < 32 ? g_posts[dsig].load(std::memory_order_relaxed) : 0;
}
void set_signal_watched(bool) {}
uint32_t watch_signal(int32_t) { return 0; }
void unwatch_exit(ExitWatch*) {}
bool event_state(int32_t, uint32_t*, uint32_t*, bool*, int32_t*, ExitWatch**) { return false; }
bool poll_children() { return false; }
}  // namespace proc

namespace threads {
void kevent_request(bool) {}
void workloop_request(uint64_t, int32_t) {}
}  // namespace threads

namespace trap {
bool necp_has_route_watch() { return false; }
void necp_route_event() {}
void necp_route_tick() {}
bool icmp_poll_err_is_readable(int) { return false; }
}  // namespace trap

}  // namespace idroid

namespace {

int failures;

void check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok" : "FAIL", what);
  if (!ok) ++failures;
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

struct DarwinTimespec {
  int64_t sec;
  int64_t nsec;
};

}  // namespace

int main() {
  using namespace idroid;
  trap::Ctx ctx{};
  const auto kq_res = kevent::kqueue_create();
  check(kq_res.err == 0 && kq_res.v0 > 0, "kqueue_create succeeds");
  const uint64_t kq = kq_res.v0;

  DarwinTimespec none{0, 0};
  Kevent64 change{}, event{};
  // Collecting with no changes of its own (nchanges 0), so a collection never resubmits one.
  uint64_t args_get[8] = {kq, 0, 0, reinterpret_cast<uint64_t>(&event), 1, 0,
                          reinterpret_cast<uint64_t>(&none), 0};
  uint64_t args_add[8] = {kq, reinterpret_cast<uint64_t>(&change), 1, reinterpret_cast<uint64_t>(&event), 0, 0,
                          reinterpret_cast<uint64_t>(&none), 0};

  // 1. EVFILT_SIGNAL with the signal number as its ident registers (EV_ADD = 0x1).
  change = {};
  change.ident = 15;  // SIGTERM
  change.filter = -6;
  change.flags = 0x1;
  check(kevent::kevent(ctx, 369, args_add).err == 0, "EVFILT_SIGNAL registers");
  sleep_ms(100);  // the process watcher picks the new watch up

  // 2. Nothing fires until a signal is posted.
  check(kevent::kevent(ctx, 369, args_get).v0 == 0, "no event before any signal");

  // 3. One posted SIGTERM delivers its count, with EV_CLEAR set by the kernel.
  proc::post_signal(100, 15);
  sleep_ms(100);
  auto got = kevent::kevent(ctx, 369, args_get);
  check(got.v0 == 1 && event.ident == 15 && event.filter == -6 && event.data == 1 &&
            (event.flags & 0x20) != 0,
        "a posted SIGTERM delivers data 1 with EV_CLEAR");

  // 4. Two signals before the next collection deliver both (XNU kn_hook32).
  proc::post_signal(100, 15);
  proc::post_signal(100, 15);
  sleep_ms(100);
  got = kevent::kevent(ctx, 369, args_get);
  check(got.v0 == 1 && event.data == 2, "signals posted together deliver data 2");

  // 5. Another signal number leaves this knote quiet, and so does another process.
  proc::post_signal(100, 9);
  proc::post_signal(101, 15);
  sleep_ms(100);
  got = kevent::kevent(ctx, 369, args_get);
  check(got.v0 == 0, "another signal number and another process do not fire it");

  // 6. EV_DELETE retires the watch (0x2).
  change = {};
  change.ident = 15;
  change.filter = -6;
  change.flags = 0x2;
  check(kevent::kevent(ctx, 369, args_add).err == 0, "EVFILT_SIGNAL deletes");
  proc::post_signal(100, 15);
  sleep_ms(100);
  check(kevent::kevent(ctx, 369, args_get).v0 == 0, "a deleted watch no longer fires");

  return failures ? 1 : 0;
}