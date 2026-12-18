// SPDX-License-Identifier: GPL-3.0-or-later

// kernel/sensors.cpp: the location fix kept in the shared arena. Invalid fixes are dropped;
// a fix made before the one kept (providers deliver out of order) does not replace it; the
// age is counted from when Android made the fix (CLOCK_BOOTTIME), a fix from the future
// counting as made now.
#include <atomic>
#include <cstdarg>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <thread>
#include <unistd.h>

#include "../../kernel/sensors.h"
#include "../../kernel/shm.h"
#include "../../kernel/signals.h"

namespace idroid {
// Force a caught signal just after the pending check, before FUTEX_WAIT.
static bool inject, other_signal;
static std::atomic<int> rechecks{0};
bool guest_signal_has_pending(ThreadHost* th) {
  const bool pending = th->pending_sigs != 0;
  if (inject) {
    inject = false;
    th->pending_sigs = 1;
    if (th->location_wait) shm::wake_all(th->location_wait);
  }
  if (other_signal) {
    other_signal = false;
    // A different reader received the signal. Only its pending bit changed.
    shm::wake_all(th->location_wait);
  }
  ++rechecks;
  return pending;
}

void logf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
}
[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
  abort();
}
}  // namespace idroid

using namespace idroid;

static int failures = 0;

static void check(bool cond, const char* msg) {
  printf("%s: %s\n", msg, cond ? "ok" : "FAILED");
  if (!cond) ++failures;
}

static int64_t boottime_ns() {
  timespec ts;
  clock_gettime(CLOCK_BOOTTIME, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}

static sensors::Report report(double latitude, int64_t at) {
  sensors::Report r{};
  r.fix.latitude = latitude;
  r.fix.longitude = 121.0;
  r.fix.horizontal_accuracy = 10;
  r.fix.vertical_accuracy = -1;
  r.fix.speed = -1;
  r.fix.course = -1;
  r.boottime_ns = at;
  return r;
}

static void unrelated_deadline(uint32_t seen) {
  ThreadHost th{};
  sensors::Fix wf{};
  uint32_t wgen = 0;
  int64_t wage = 0;
  rechecks = 0;
  std::atomic<int64_t> unrelated_at{0};
  const int64_t timeout_start = boottime_ns();
  std::thread unrelated([&] {
    const auto ready_by = boottime_ns() + 2000000000LL;
    while (!__atomic_load_n(&th.location_wait, __ATOMIC_ACQUIRE) && boottime_ns() < ready_by) usleep(1000);
    // Wake after a substantial part of the original one-second deadline.
    // Restarting a full timeout here would take about 1.6 s, not 1 s.
    usleep(600000);
    if (auto* word = __atomic_load_n(&th.location_wait, __ATOMIC_ACQUIRE)) {
      unrelated_at.store(boottime_ns(), std::memory_order_release);
      shm::wake_all(word);
    }
  });
  const bool timed_out = !sensors::wait_location(seen, 1000, &wf, &wgen, &wage, &th);
  const int64_t timeout_end = boottime_ns();
  unrelated.join();
  const int64_t wake_at = unrelated_at.load(std::memory_order_acquire);
  const int64_t timeout_elapsed = timeout_end - timeout_start;
  check(timed_out && rechecks >= 2 && !th.location_wait &&
            wake_at >= timeout_start + 500000000 && wake_at < timeout_end &&
            timeout_elapsed >= 900000000 && timeout_elapsed < 1400000000,
        "another reader's signal preserves the original timeout deadline");
  if (timeout_elapsed >= 1400000000)
    printf("  delayed-wake elapsed %lld ms (expected under 1400)\n", static_cast<long long>(timeout_elapsed / 1000000));
}

int main(int argc, char** argv) {
  shm::init();
  sensors::init();
  if (argc == 2 && !strcmp(argv[1], "--deadline-only")) {
    sensors::report_location(report(1, boottime_ns()));
    unrelated_deadline(1);
    return failures ? 1 : 0;
  }
  sensors::Fix f;
  uint32_t generation = 0;
  int64_t age = 0;
  check(!sensors::location(&f, &generation, &age), "no fix before the first");

  sensors::Report bad = report(91, boottime_ns());
  sensors::report_location(bad);
  check(!sensors::location(&f, &generation, &age), "a latitude past 90 is dropped");

  const int64_t now = boottime_ns();
  sensors::report_location(report(10, now - 30 * 1000000000LL));
  check(sensors::location(&f, &generation, &age) && generation == 1 && f.latitude == 10,
        "the first fix is kept");
  check(age >= 30000 && age < 40000, "its age counts from when Android made it");

  sensors::report_location(report(20, now - 10 * 1000000000LL));
  check(sensors::location(&f, &generation, &age) && generation == 2 && f.latitude == 20,
        "a newer fix replaces it");

  sensors::report_location(report(30, now - 20 * 1000000000LL));
  check(sensors::location(&f, &generation, &age) && generation == 2 && f.latitude == 20,
        "an older fix delivered later does not");

  sensors::report_location(report(40, boottime_ns() + 3600 * 1000000000LL));
  check(sensors::location(&f, &generation, &age) && generation == 3 && f.latitude == 40 && age < 5000,
        "a fix from the future counts as made now");

  // wait_location times out cleanly when generation has not advanced.
  sensors::Fix wf{};
  uint32_t wgen = 0;
  int64_t wage = 0;
  check(!sensors::wait_location(3, 20, &wf, &wgen, &wage),
        "wait_location returns false on timeout without new fix");

  // wait_location wakes immediately via futex when a fresh fix arrives (well before timeout).
  const int64_t wait_start_ns = boottime_ns();
  std::thread poster([] {
    usleep(30000);
    sensors::report_location(report(31.2304, boottime_ns()));
  });
  bool woke = sensors::wait_location(3, 1500, &wf, &wgen, &wage);
  const int64_t elapsed_ms = (boottime_ns() - wait_start_ns) / 1000000;
  poster.join();
  check(woke && wgen == 4 && wf.latitude > 31.23 && wf.latitude < 31.24 && elapsed_ms < 500,
        "wait_location wakes via futex on fresh report before timeout");

  // A report can arrive after the guest reads a generation but before it
  // calls the blocking sysctl. A zero timeout must still see that report.
  check(sensors::wait_location(3, 0, &wf, &wgen, &wage) && wgen == 4,
        "wait_location sees a fix published before waiting");
  check(!sensors::wait_location(4, 0, &wf, &wgen, &wage),
        "wait_location does not replay a consumed generation");

  ThreadHost th{};
  inject = true;
  const int64_t start = boottime_ns();
  check(!sensors::wait_location(4, 1500, &wf, &wgen, &wage, &th) && !inject &&
            th.pending_sigs && !th.location_wait && boottime_ns() - start < 500000000,
        "signal between pending check and sleep invalidates the wait");
  const int64_t retry = boottime_ns();
  check(!sensors::wait_location(4, 1500, &wf, &wgen, &wage, &th) && !th.location_wait &&
            boottime_ns() - retry < 500000000,
        "a signal already pending prevents the wait");
  check(sensors::location(&wf, &wgen, &wage) && wgen == 4,
        "signal wake did not publish a new location");

  th.pending_sigs = 0;
  other_signal = true;
  rechecks = 0;
  std::thread next([] {
    // Force the unrelated wake before publication, even on a busy runner.
    // Bound the handshake so a lost wake fails the test instead of hanging it.
    const auto deadline = boottime_ns() + 2000000000LL;
    while (rechecks.load() < 2 && boottime_ns() < deadline) usleep(1000);
    sensors::report_location(report(42, boottime_ns()));
  });
  check(sensors::wait_location(4, 1500, &wf, &wgen, &wage, &th) && wgen == 5 &&
            !th.location_wait && rechecks >= 2,
        "another reader's signal does not end the wait before a fix");
  next.join();
  unrelated_deadline(5);

  if (failures) {
    printf("%d failed\n", failures);
    return 1;
  }
  printf("done\n");
  return 0;
}
