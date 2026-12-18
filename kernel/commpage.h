// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once
#include <cstdint>

namespace idroid::commpage {
// Maps and fills both commpages. Call after vm::reserve_all().
void install();
// mach_timebase_info: ticks * numer / denom = nanoseconds.
inline constexpr uint64_t kTimebaseNumer = 125, kTimebaseDenom = 3;
inline constexpr uint64_t kFrequency = 24000000;
// Nanoseconds in `ticks` timebase ticks, held at UINT64_MAX (about 584 years) instead of
// wrapping, so a far-away deadline never turns into a short sleep.
constexpr uint64_t ticks_to_ns_saturating(uint64_t ticks) {
  const __uint128_t ns = static_cast<__uint128_t>(ticks) * kTimebaseNumer / kTimebaseDenom;
  return ns > UINT64_MAX ? UINT64_MAX : static_cast<uint64_t>(ns);
}
struct Scale {
  uint64_t mul_int;
  uint64_t mul_frac;
};
constexpr Scale make_scale(uint64_t rate) {
  if (!rate) return {0, 0};
  return {kFrequency / rate,
          static_cast<uint64_t>((static_cast<__uint128_t>(kFrequency % rate) << 64) / rate)};
}
constexpr uint64_t scale_ticks(uint64_t elapsed, Scale s) {
  const uint64_t frac = static_cast<uint64_t>((static_cast<__uint128_t>(elapsed) * s.mul_frac) >> 64);
  return elapsed * s.mul_int + frac;
}
uint64_t frequency();
uint64_t absolute_time();
void update_fast_time(bool allow);
// Moves the CPU quiescent counter on when its time has come. Called on guest traps (trap.cpp).
void quiescent_tick();
// CNTVCT_EL0 ticks per second. Validate CNTFRQ_EL0 against CLOCK_MONOTONIC_RAW before
// forking, since some hosts return inconsistent values across reads.
uint64_t host_frequency();
uint64_t reported_frequency();  // original register sample for diagnostics
}  // namespace idroid::commpage
