// SPDX-License-Identifier: GPL-3.0-or-later

// The commpage's CPU quiescent counter (kernel/commpage.cpp): it moves on traps, not faster
// than once in 4 ms however many threads and forked processes trap, a token as dispatch_once
// keeps it becomes "done for everybody", and the guest cannot write the page.
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#include "../../kernel/commpage.h"
#include "../../kernel/cpu_topo.h"
#include "../../kernel/log.h"
#include "../../kernel/quiescent.h"
#include "../../kernel/vm.h"

extern "C" {
extern uint64_t g_fast_time_mul_int;
extern uint64_t g_fast_time_mul_frac;
extern uint32_t g_fast_time_mode;
}

// What commpage.cpp needs of the rest of ikernel.
namespace idroid {
uint32_t g_log_mask = 0;
void logf(const char*, ...) {}
void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vprintf(fmt, ap);
  va_end(ap);
  printf("\n");
  exit(1);
}
bool probes_configured() { return false; }
namespace vm {
void mark(uint64_t, uint64_t, bool) {}
}  // namespace vm
}  // namespace idroid

using namespace idroid;

namespace {

int g_fails;

void check(bool ok, const char* what) {
  printf("  %-60s %s\n", what, ok ? "ok" : "FAIL");
  if (!ok) ++g_fails;
}

uint64_t counter() { return __atomic_load_n(reinterpret_cast<uint64_t*>(vm::kCommpage + 0x180), __ATOMIC_ACQUIRE); }

double ms() {
  timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

// A token whose work is done holds the counter and the mark 2 below it; it may become ~0 when
// the counter has moved by four.
uint64_t done_token() { return counter() << 2 | 2; }
bool for_everybody(uint64_t token) { return counter() - (token >> 2) >= 4; }

// Steps as two threads may take them, with the times given: 1000 ticks a second, an interval of 4.
void test_order() {
  constexpr uint64_t kHz = 1000;
  std::atomic<uint64_t> steps{0};
  quiescent::Pace pace{0};
  quiescent::Claim a, b;
  const bool first = quiescent::claim(steps, pace, 4, kHz, &a);
  // The first thread stops here, before its step can be seen, and goes on at 8.
  check(first && !quiescent::claim(steps, pace, 8, kHz, &b), "nobody steps while a step is being made");
  quiescent::publish(steps, pace, a, [] { return 8; });
  check(steps == 1 && !quiescent::claim(steps, pace, 10, kHz, &b), "a late step puts off the next one");
  check(quiescent::claim(steps, pace, 12, kHz, &b), "which is due 4 ms after it could be seen");
  // This one dies with its step: somebody takes it over after a second, and it is made once.
  check(!quiescent::claim(steps, pace, 500, kHz, &a) && quiescent::claim(steps, pace, 1014, kHz, &a),
        "a step left behind is taken over after a second");
  quiescent::publish(steps, pace, a, [] { return 1014; });
  quiescent::publish(steps, pace, b, [] { return 1016; });
  check(steps == 2 && !quiescent::claim(steps, pace, 1016, kHz, &a), "and made once, if its thread comes back");
}

void trap_for(double time) {
  for (const double end = ms() + time; ms() < end;) commpage::quiescent_tick();
}

void test_fast_time_scale() {
  const uint64_t rates[] = {24000000, 19200000, 25600000, 26000000, 13000000, 38400000, 62500000};
  bool exact_ok = true, mono_ok = true, long_ok = true;
  for (uint64_t rate : rates) {
    const commpage::Scale s = commpage::make_scale(rate);
    const bool exact_rate = (rate == 24000000 || rate == 19200000 || rate == 25600000);
    uint64_t prev = 0;
    for (uint64_t e = 0; e < 2048; ++e) {
      const uint64_t got = commpage::scale_ticks(e, s);
      const uint64_t want = static_cast<uint64_t>((static_cast<__uint128_t>(e) * commpage::kFrequency) / rate);
      if (got < prev) mono_ok = false;
      prev = got;
      const uint64_t diff = got > want ? got - want : want - got;
      if (exact_rate ? diff != 0 : diff > 1) exact_ok = false;
    }
    const uint64_t ten_years = rate * 86400ull * 3650ull;
    const uint64_t got10 = commpage::scale_ticks(ten_years, s);
    const uint64_t want10 =
        static_cast<uint64_t>((static_cast<__uint128_t>(ten_years) * commpage::kFrequency) / rate);
    const uint64_t diff10 = got10 > want10 ? got10 - want10 : want10 - got10;
    if (exact_rate ? diff10 != 0 : diff10 > 1) long_ok = false;
  }
  check(exact_ok && mono_ok && long_ok, "fast_time scale is monotonic and exact across SoC rates");
}

bool cluster_pages_match(const cpu_topo::Info& topo) {
  const uint8_t want_clusters = cpu_topo::cluster_count(topo);
  const int limit = topo.total < 256 ? topo.total : 256;
  for (uint64_t addr : {vm::kCommpage, vm::kCommpageRo}) {
    const auto* p = reinterpret_cast<const uint8_t*>(addr);
    if (p[0x02F] != want_clusters) return false;
    bool seen0 = false, seen1 = false;
    for (int c = 0; c < 256; ++c) {
      const uint8_t cid = p[0x200 + c];
      if (cid >= want_clusters) return false;
      const uint8_t want = (topo.heterogeneous && c < limit && CPU_ISSET(c, &topo.p_mask)) ? 1 : 0;
      if (cid != want) return false;
      if (c < limit) {
        if (cid == 0) seen0 = true;
        if (cid == 1) seen1 = true;
      }
    }
    if (topo.heterogeneous && topo.total <= 256 && (!seen0 || !seen1)) return false;
  }
  return true;
}

}  // namespace

int main() {
  test_fast_time_scale();
  test_order();
  commpage::install();
  check(g_fast_time_mode == 1, "fast_time is active on this host counter rate");
  check(!memcmp(reinterpret_cast<void*>(vm::kCommpage), "commpage 64-bit", 16) &&
            !memcmp(reinterpret_cast<void*>(vm::kCommpageRo), "commpage 64-bit", 16),
        "both pages are there");
  check(cluster_pages_match(cpu_topo::info()),
        "commpage cluster count and CPU-to-cluster map agree");

  uint64_t token = done_token();
  for (int i = 0; i < 100; ++i) commpage::quiescent_tick();
  check(!for_everybody(token), "a token is not for everybody at once");
  for (int i = 0; i < 5; ++i) {
    usleep(5000);
    commpage::quiescent_tick();
  }
  check(for_everybody(token), "five traps, 5 ms apart: it is");

  token = counter();
  usleep(100000);
  commpage::quiescent_tick();
  check(counter() == token + 1, "one trap is one step, however late");

  double start = ms();
  uint64_t from = counter();
  std::vector<std::thread> threads;
  for (int i = 0; i < 8; ++i) threads.emplace_back([] { trap_for(400); });
  for (auto& t : threads) t.join();
  uint64_t steps = counter() - from;
  check(steps >= 20 && steps <= (ms() - start) / 4 + 1, "eight threads: no faster than every 4 ms");

  int status = -1;
  from = counter();
  pid_t child = fork();
  if (child == 0) {
    trap_for(100);
    _exit(counter() - from >= 5 ? 0 : 1);
  }
  const bool went = child > 0 && waitpid(child, &status, 0) == child && status == 0;
  check(went && counter() - from >= 5, "a forked process moves the counter for both");

  start = ms();
  from = counter();
  child = fork();
  if (child == 0) {
    trap_for(200);
    _exit(0);
  }
  trap_for(200);
  check(child > 0 && waitpid(child, &status, 0) == child && status == 0, "both at once: the other one ends well");
  steps = counter() - from;
  check(steps >= 10 && steps <= (ms() - start) / 4 + 1, "and the pace is one for the two");

  from = counter();
  child = fork();
  if (child == 0) {
    commpage::install();  // it runs a program
    const bool fresh = counter() == 0;
    trap_for(50);
    _exit(fresh && counter() >= 2 ? 0 : 1);
  }
  waitpid(child, &status, 0);
  check(status == 0 && counter() == from, "a program has a counter of its own");

  child = fork();
  if (child == 0) {
    auto make_pol = [](long khz, const char* list) {
      cpu_topo::Policy pol{};
      pol.max_khz = khz;
      CPU_ZERO(&pol.mask);
      cpu_topo::parse_cpu_list(list, &pol.mask, &pol.count);
      return pol;
    };
    const cpu_topo::Policy het_pols[] = {make_pol(1800000, "0-3"), make_pol(2800000, "4-7")};
    cpu_topo::g_initialized = true;
    cpu_topo::g_info = cpu_topo::classify(8, het_pols, 2);
    commpage::install();
    const bool het_ok = cluster_pages_match(cpu_topo::g_info);

    cpu_topo::g_info = cpu_topo::classify(8, nullptr, 0);
    commpage::install();
    const bool hom_ok = cluster_pages_match(cpu_topo::g_info);
    _exit(het_ok && hom_ok ? 0 : 1);
  }
  check(child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
        "heterogeneous and homogeneous installs keep cluster map consistent");

  child = fork();
  if (child == 0) {
    signal(SIGSEGV, SIG_DFL);
    *reinterpret_cast<volatile uint64_t*>(vm::kCommpage + 0x180) = 1;
    _exit(0);
  }
  waitpid(child, &status, 0);
  check(WIFSIGNALED(status), "the guest cannot write it");

  // Ticks to nanoseconds (the wait trap's sleep length): exact where it fits, and held at the
  // maximum, never wrapped to something short, for a deadline too far away to count.
  check(commpage::ticks_to_ns_saturating(0) == 0, "0 ticks are 0 ns");
  check(commpage::ticks_to_ns_saturating(3) == 125, "3 ticks are 125 ns");
  check(commpage::ticks_to_ns_saturating(commpage::kFrequency) == 1000000000ull, "one second of ticks is a second");
  const uint64_t edge = UINT64_MAX / 125 * 3;  // largest tick count whose result still fits
  check(commpage::ticks_to_ns_saturating(edge) == static_cast<uint64_t>(static_cast<__uint128_t>(edge) * 125 / 3),
        "the largest count that fits is exact");
  const uint64_t far[] = {edge + 3, 1ull << 62, 0xF000000000000000ull, UINT64_MAX - 1, UINT64_MAX};
  for (uint64_t t : far)
    check(commpage::ticks_to_ns_saturating(t) == UINT64_MAX, "a far count holds at the maximum");
  check(commpage::ticks_to_ns_saturating(1ull << 59) > 1000000000ull * 3600 * 24 * 365 * 100,
        "a count that wrapped in 64 bits to a short sleep does not");

  printf(g_fails ? "%d failures\n" : "done\n", g_fails);
  return g_fails != 0;
}
