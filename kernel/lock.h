// SPDX-License-Identifier: GPL-3.0-or-later

// A small lock for kernel tables, usable from the trap handler (guest code never
// holds it, so a guest thread cannot be interrupted while holding it).
#pragma once
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <ctime>

#include "log.h"

namespace idroid {

inline long futex_call(void* addr, int op, int val, const struct timespec* ts = nullptr) {
  return syscall(SYS_futex, addr, op, val, ts, nullptr, 0);
}

class Lock {
 public:
  void lock() {
    int c = 0;
    if (__builtin_expect(s_.compare_exchange_strong(c, 1, std::memory_order_acquire), 1)) return;
    // Preserve host errno across contended futex waits so callers in syscall helpers never see EAGAIN/EINTR.
    const int saved_errno = errno;
    if (c != 2) c = s_.exchange(2, std::memory_order_acquire);
    int waits = 0;
    while (c != 0) {
      // Waits are bounded only for diagnosis: a lock held for seconds is a kernel bug.
      struct timespec ts{5, 0};
      if (futex_call(&s_, FUTEX_WAIT_PRIVATE, 2, &ts) != 0 && errno == ETIMEDOUT && ++waits == 1)
        logf("ikernel: kernel lock %p held > 5 s (waiter tid %d)", static_cast<void*>(this),
             static_cast<int>(gettid()));
      c = s_.exchange(2, std::memory_order_acquire);
    }
    errno = saved_errno;
  }
  void unlock() {
    if (__builtin_expect(s_.exchange(0, std::memory_order_release) == 2, 0)) {
      const int saved_errno = errno;
      futex_call(&s_, FUTEX_WAKE_PRIVATE, 1);
      errno = saved_errno;
    }
  }

 private:
  std::atomic<int> s_{0};
};

struct Hold {
  explicit Hold(Lock& l) : l_(l) { l_.lock(); }
  ~Hold() { l_.unlock(); }
  Hold(const Hold&) = delete;
  Hold& operator=(const Hold&) = delete;
  Lock& l_;
};

}  // namespace idroid
