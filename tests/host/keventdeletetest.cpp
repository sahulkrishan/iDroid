// SPDX-License-Identifier: GPL-3.0-or-later
// Keep the real event lock from collect through the next registration. This
// needs the private operations, not a test hook in the production kernel.
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <unistd.h>

#include "../../kernel/kevent.cpp"

namespace idroid {
uint32_t g_log_mask;
void logf(const char*, ...) {}
ThreadHost* current_thread() { return nullptr; }
namespace commpage { uint64_t absolute_time() { return 0; } }
namespace darwin { int err(int e) { return e; } }
namespace trap { bool icmp_poll_err_is_readable(int) { return false; } }
namespace proc {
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
void kevent_request(bool) {}
}
namespace ipc {
void set_ready_batch_hook(ReadyBatchHook) {}
void set_ready_hook(uint32_t, ReadyHook ready, uint64_t cookie) {
  ready(cookie);
}
void clear_ready_hook(uint32_t, uint64_t) {}
uint64_t receive_into(uint32_t, uint64_t, uint64_t, uint32_t, uint32_t*, uint32_t*, bool*) {
  std::abort();
}

bool peek(uint32_t name, uint32_t*, uint32_t* member) {
  // produce has marked the original busy and released the lock. Don't
  // finish delivery until EV_DELETE has bound itself to that registration.
  for (;;) {
    {
      kevent::KevHold hold;
      if (kevent::g_busy_waiters) break;
    }
    std::this_thread::yield();
  }
  *member = name;
  return true;
}
}  // namespace ipc

namespace kevent {
bool busy_delete(bool reuse, bool specific) {
  Kev old{};
  old.ident = 51;
  old.filter = EVFILT_MACHPORT;
  old.flags = EV_ADD | EV_UDATA_SPECIFIC | (reuse ? EV_ONESHOT : 0);
  old.udata = 11;
  Kev next = old;
  next.flags = EV_ADD | EV_UDATA_SPECIFIC;
  if (!reuse) next.udata = 22;

  int kq, slot, result = -1;
  std::thread waiter;
  {
    KevHold hold;
    kq = workq_kq();
    if (apply(kq, old)) std::abort();
    slot = find(kq, old.ident, old.filter, old.udata, true);
    waiter = std::thread([&] {
      Kev del = old;
      del.flags = EV_DELETE | (specific ? EV_UDATA_SPECIFIC : 0);
      KevHold lock;
      result = apply(kq, del);
    });

    Kev event{};
    if (collect(kq, &event, 1, nullptr, 0, false) != 1 || event.udata != old.udata) std::abort();
    // Install the new head (or reuse the one-shot slot with identical
    // udata) before apply releases the lock to publish its ready hook.
    if (apply(kq, next)) std::abort();
  }
  waiter.join();

  KevHold hold;
  int survivor = find(kq, next.ident, next.filter, next.udata, true);
  bool ok = !result && slot >= 0 && survivor >= 0 && (survivor == slot) == reuse;
  if (!reuse && find(kq, old.ident, old.filter, old.udata, true) >= 0) ok = false;
  while (g_kqs[kq].knote_head) drop(g_kqs[kq].knote_head - 1);
  printf("Mach EV_DELETE %s specific=%d: %s\n", reuse ? "reuse" : "prepend", specific, ok ? "ok" : "FAIL");
  return ok;
}
}  // namespace kevent
}  // namespace idroid

int main() {
  alarm(10);
  bool ok = true;
  for (bool reuse : {false, true})
    for (bool specific : {false, true}) ok &= idroid::kevent::busy_delete(reuse, specific);
  return ok ? 0 : 1;
}
