// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of live display refresh rate selection, wire encoding, validation, and clamping.
//   scripts/test-host.sh
#include <cstdint>
#include <cstdio>
#include <limits>

#include "../../kernel/display_link.h"

namespace {

int failures;

void check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok" : "FAIL", what);
  if (!ok) ++failures;
}

void test_refresh_rate_conversion() {
  check(display_refresh_period_ns(120.0f) == 8333333, "120 Hz converts to 8333333 ns");
  check(display_refresh_period_ns(90.0f) == 11111111, "90 Hz converts to 11111111 ns");
  check(display_refresh_period_ns(60.0f) == 16666666, "60 Hz converts to 16666666 ns");
  check(display_refresh_period_ns(59.94f) == 16683350, "59.94 Hz converts to 16683350 ns");
  check(display_refresh_period_ns(30.0f) == 33333333, "30 Hz lower bound converts to 33333333 ns");
  check(display_refresh_period_ns(480.0f) == 2083333, "480 Hz upper bound converts to 2083333 ns");

  check(display_refresh_period_ns(0.0f) == 0, "0 Hz rejected");
  check(display_refresh_period_ns(-60.0f) == 0, "negative Hz rejected");
  check(display_refresh_period_ns(1.0f) == 0, "1 Hz LTPO idle reading rejected");
  check(display_refresh_period_ns(29.5f) == 0, "below-30 Hz rejected");
  check(display_refresh_period_ns(480.5f) == 0, "above-480 Hz rejected");
  check(display_refresh_period_ns(std::numeric_limits<float>::quiet_NaN()) == 0, "NaN Hz rejected");
  check(display_refresh_period_ns(std::numeric_limits<float>::infinity()) == 0, "+Inf Hz rejected");
  check(display_refresh_period_ns(-std::numeric_limits<float>::infinity()) == 0, "-Inf Hz rejected");
}

void test_refresh_rate_selection() {
  const float nan = std::numeric_limits<float>::quiet_NaN();

  // Launch at idle with an LTPO 60 Hz dip on a 120 Hz panel must not latch 60 Hz.
  check(display_choose_refresh_hz(120.0f, 60.0f, 0.0f, 0, 0) == 120.0f,
        "launch LTPO dip keeps 120 Hz mode");

  // Idle LTPO dips while already at 120 Hz must not relax ADPF.
  check(display_choose_refresh_hz(120.0f, 60.0f, 120.0f, 0, 0) == 120.0f,
        "idle 60 Hz LTPO dip ignored");
  check(display_choose_refresh_hz(120.0f, 30.0f, 120.0f, 0, 0) == 120.0f,
        "idle 30 Hz LTPO dip ignored");
  check(display_choose_refresh_hz(120.0f, 10.0f, 120.0f, 0, 0) == 120.0f,
        "sub-30 Hz LTPO dip falls back to mode");

  // Explicit Android thermal or battery-saver cap accepts lower live rate immediately.
  check(display_choose_refresh_hz(120.0f, 60.0f, 120.0f, 1, 0) == 60.0f,
        "thermal or power-save cap accepts 60 Hz render rate");

  // Sub-30 Hz LTPO idle keeps an active explicit cap, but resets uncapped state to mode.
  check(display_choose_refresh_hz(120.0f, 10.0f, 60.0f, 1, 0) == 60.0f,
        "10 Hz LTPO idle preserves active 60 Hz cap");
  check(display_choose_refresh_hz(120.0f, 24.0f, 60.0f, 1, 0) == 60.0f,
        "24 Hz LTPO idle preserves active 60 Hz cap");
  check(display_choose_refresh_hz(120.0f, 10.0f, 60.0f, 0, 0) == 120.0f,
        "sub-30 Hz LTPO idle resets uncapped 60 Hz state to 120 Hz mode");

  // Vendor thermal cap while frames are flowing (even when ThermalStatus reports NONE) relaxes to 60 Hz.
  check(display_choose_refresh_hz(120.0f, 60.0f, 120.0f, 0, 1) == 60.0f,
        "active-frame render cap accepts 60 Hz");

  // Brief idle pause while thermally capped holds 60 Hz instead of bouncing to 120 Hz or dipping further.
  check(display_choose_refresh_hz(120.0f, 60.0f, 60.0f, 0, 0) == 60.0f,
        "idle pause preserves accepted 60 Hz cap");
  check(display_choose_refresh_hz(120.0f, 30.0f, 60.0f, 0, 0) == 60.0f,
        "idle dip below accepted 60 Hz cap keeps 60 Hz");

  // Partial and full upward recovery apply immediately, even while idle.
  check(display_choose_refresh_hz(120.0f, 90.0f, 60.0f, 0, 0) == 90.0f,
        "partial upward recovery 60 -> 90 Hz applies while idle");
  check(display_choose_refresh_hz(120.0f, 60.0f, 30.0f, 0, 0) == 60.0f,
        "partial upward recovery 30 -> 60 Hz applies while idle");
  check(display_choose_refresh_hz(120.0f, 60.0f, 90.0f, 0, 0) == 90.0f,
        "idle dip 90 -> 60 Hz keeps 90 Hz");
  check(display_choose_refresh_hz(120.0f, 60.0f, 90.0f, 1, 0) == 60.0f,
        "explicit cap steps down 90 -> 60 Hz");
  check(display_choose_refresh_hz(120.0f, 120.0f, 60.0f, 0, 0) == 120.0f,
        "recovery to 120 Hz restores mode immediately");

  // Live jitter slightly above mode is bounded to mode.
  check(display_choose_refresh_hz(120.0f, 120.5f, 120.0f, 0, 1) == 120.0f,
        "live rate above mode clamps to mode");

  // Switching to a 60 Hz external display immediately drops from 120 Hz to 60 Hz.
  check(display_choose_refresh_hz(60.0f, 60.0f, 120.0f, 0, 0) == 60.0f,
        "60 Hz external display lowers from 120 Hz");
  check(display_choose_refresh_hz(60.0f, 10.0f, 120.0f, 0, 0) == 60.0f,
        "60 Hz mode bounds previous 120 Hz rate on sub-30 Hz live reading");
  check(display_choose_refresh_hz(60.0f, 10.0f, 120.0f, 1, 0) == 60.0f,
        "60 Hz mode bounds previous 120 Hz rate even while capped");

  // Invalid inputs and out-of-range modes (e.g. 24p TV).
  check(display_choose_refresh_hz(24.0f, 24.0f, 120.0f, 0, 1) == 0.0f,
        "24 Hz display outside 30..480 range returns 0");
  check(display_choose_refresh_hz(120.0f, nan, 120.0f, 1, 1) == 120.0f,
        "NaN live rate falls back to valid mode");
  check(display_choose_refresh_hz(nan, 60.0f, 120.0f, 0, 0) == 60.0f,
        "NaN mode falls back to valid live rate");
  check(display_choose_refresh_hz(nan, nan, 120.0f, 0, 0) == 0.0f,
        "invalid mode and live rate return 0");
}

void test_display_switch_transitions() {
  DisplayRefreshState st{};
  int switched = 0;

  // Active 30 Hz external display (id 2).
  check(display_update_refresh_state(&st, 2, 30.0f, 30.0f, 0, 1, &switched) == 30.0f && switched == 1,
        "external 30 Hz display initializes refresh state");

  // Switching back to 120 Hz phone (id 0) while LTPO is idle at 60 Hz must discard 30 Hz and stale flow.
  check(display_update_refresh_state(&st, 0, 120.0f, 60.0f, 0, 1, &switched) == 120.0f && switched == 1,
        "switching from 30 Hz external to idle 120 Hz phone restores 120 Hz mode");
  check(display_update_refresh_state(&st, 0, 120.0f, 60.0f, 0, 0, &switched) == 120.0f && switched == 0,
        "subsequent idle polls on phone stay at 120 Hz");

  // Same-display active-frame cap relaxes to 60 Hz, holds across brief idle, steps up on partial
  // recovery, and clears on deep sub-30 Hz LTPO idle when uncapped.
  check(display_update_refresh_state(&st, 0, 120.0f, 60.0f, 0, 1, &switched) == 60.0f && switched == 0,
        "same-display active-frame cap relaxes to 60 Hz");
  check(display_update_refresh_state(&st, 0, 120.0f, 60.0f, 0, 0, &switched) == 60.0f && switched == 0,
        "same-display idle pause keeps 60 Hz cap");
  check(display_update_refresh_state(&st, 0, 120.0f, 90.0f, 0, 0, &switched) == 90.0f && switched == 0,
        "same-display idle partial recovery steps 60 -> 90 Hz");
  check(display_update_refresh_state(&st, 0, 120.0f, 10.0f, 0, 0, &switched) == 120.0f && switched == 0,
        "same-display uncapped sub-30 Hz LTPO idle resets to 120 Hz");

  // Switching from 60 Hz external display to an explicitly capped 120 Hz phone accepts 60 Hz and
  // keeps it across sub-30 Hz LTPO idle until the cap lifts.
  check(display_update_refresh_state(&st, 3, 60.0f, 60.0f, 0, 0, &switched) == 60.0f && switched == 1,
        "60 Hz external display updates state");
  check(display_update_refresh_state(&st, 0, 120.0f, 60.0f, 1, 0, &switched) == 60.0f && switched == 1,
        "switching to capped 120 Hz phone accepts 60 Hz");
  check(display_update_refresh_state(&st, 0, 120.0f, 10.0f, 1, 0, &switched) == 60.0f && switched == 0,
        "capped phone keeps 60 Hz across 10 Hz LTPO idle");
  check(display_update_refresh_state(&st, 0, 120.0f, 10.0f, 0, 0, &switched) == 120.0f && switched == 0,
        "lifting cap during 10 Hz LTPO idle restores 120 Hz");
}

void test_frame_flow_detection() {
  constexpr int64_t kMs = 1000000LL;
  const int64_t base = 1000 * kMs;

  // 60 fps (5 gaps = 83.3 ms) and 45 fps (5 gaps = 111.1 ms) count as actively flowing.
  check(display_frames_flowing(base, base + 83 * kMs, base + 93 * kMs) == 1,
        "60 fps stream counts as flowing");
  check(display_frames_flowing(base, base + 111 * kMs, base + 131 * kMs) == 1,
        "45 fps stream counts as flowing");

  // 30 fps (5 gaps = 166.7 ms) and 24 fps (5 gaps = 208.3 ms) video do not latch silent caps.
  check(display_frames_flowing(base, base + 167 * kMs, base + 177 * kMs) == 0,
        "30 fps video does not count as flowing");
  check(display_frames_flowing(base, base + 208 * kMs, base + 218 * kMs) == 0,
        "24 fps video does not count as flowing");

  // Post-scroll LTPO idle (> 50 ms after newest frame) is not flowing.
  check(display_frames_flowing(base, base + 83 * kMs, base + 143 * kMs) == 0,
        "60 ms after last frame no longer counts as flowing");

  // Unfilled ring buffer and non-monotonic timestamps are rejected.
  check(display_frames_flowing(0, base + 83 * kMs, base + 93 * kMs) == 0,
        "unfilled ring buffer rejected");
  check(display_frames_flowing(base + 100 * kMs, base + 80 * kMs, base + 90 * kMs) == 0,
        "inverted oldest/newest rejected");
  check(display_frames_flowing(base, base + 83 * kMs, base + 80 * kMs) == 0,
        "now before newest rejected");
}

void test_packet_encoding_and_validation() {
  int64_t parsed = -1;
  const DisplayPacket p60 = display_make_refresh_packet(16666666);
  check(p60.magic == kDisplayRefresh && p60.a == 16666666u && p60.b == 0u && p60.c == 0u && p60.d == 0u,
        "60 Hz packet packs magic and low/high words");
  check(display_parse_refresh_packet(&p60, &parsed) == 1 && parsed == 16666666,
        "60 Hz packet parses back");

  const DisplayPacket p30 = display_make_refresh_packet(33333333);
  check(display_parse_refresh_packet(&p30, &parsed) == 1 && parsed == 33333333,
        "30 Hz max valid period parses back");

  const DisplayPacket p480 = display_make_refresh_packet(2083333);
  check(display_parse_refresh_packet(&p480, &parsed) == 1 && parsed == 2083333,
        "480 Hz min valid period parses back");

  // Null safety and non-refresh packets.
  check(display_parse_refresh_packet(nullptr, &parsed) == 0, "null packet rejected");
  check(display_parse_refresh_packet(&p60, nullptr) == 1, "null output pointer allowed");

  parsed = 12345;
  const DisplayPacket pzero = display_make_refresh_packet(0);
  check(display_parse_refresh_packet(&pzero, &parsed) == 0 && parsed == 12345,
        "zero period rejected without mutating output");

  const DisplayPacket showing = {kDisplayShowing, 1, 1, kDisplayVersion, 0};
  check(display_parse_refresh_packet(&showing, &parsed) == 0 && parsed == 12345,
        "non-refresh magic rejected without mutating output");

  // Out-of-range periods must be rejected without clobbering existing state.
  const DisplayPacket too_short = {kDisplayRefresh, kDisplayRefreshPeriodMinNs - 1, 0, 0, 0};
  check(display_parse_refresh_packet(&too_short, &parsed) == 0 && parsed == 12345,
        "below-min period rejected");

  const DisplayPacket too_long = {kDisplayRefresh, kDisplayRefreshPeriodMaxNs + 1, 0, 0, 0};
  check(display_parse_refresh_packet(&too_long, &parsed) == 0 && parsed == 12345,
        "above-max period rejected");

  const DisplayPacket one_sec = {kDisplayRefresh, 1000000000u, 0, 0, 0};
  check(display_parse_refresh_packet(&one_sec, &parsed) == 0 && parsed == 12345,
        "1 Hz period rejected");

  const DisplayPacket high_bits = {kDisplayRefresh, 0, 1, 0, 0};
  check(display_parse_refresh_packet(&high_bits, &parsed) == 0 && parsed == 12345,
        "high-32-bit overflow period rejected");

  const DisplayPacket max_u64 = {kDisplayRefresh, 0xffffffffu, 0xffffffffu, 0, 0};
  check(display_parse_refresh_packet(&max_u64, &parsed) == 0 && parsed == 12345,
        "UINT64_MAX period rejected");
}

void test_period_clamping() {
  constexpr int64_t k120Hz = 8333333;
  constexpr int64_t k60Hz = 16666666;
  check(display_clamp_period_ns(k120Hz, 0) == k120Hz, "unset display period preserves guest period");
  check(display_clamp_period_ns(k120Hz, k120Hz) == k120Hz, "matching 120 Hz stays 120 Hz");
  check(display_clamp_period_ns(k120Hz, k60Hz) == k60Hz, "60 Hz thermal cap relaxes 120 Hz guest target");
  check(display_clamp_period_ns(k60Hz, k120Hz) == k60Hz, "120 Hz display never tightens 60 Hz guest target");
  check(display_clamp_period_ns(0, k60Hz) == 0, "zero guest period stays disabled");
  check(display_clamp_period_ns(-1, k60Hz) == -1, "negative guest period stays unchanged");
}

}  // namespace

int main() {
  test_refresh_rate_conversion();
  test_refresh_rate_selection();
  test_display_switch_transitions();
  test_frame_flow_detection();
  test_packet_encoding_and_validation();
  test_period_clamping();
  if (failures) {
    fprintf(stderr, "%d failed\n", failures);
    return 1;
  }
  printf("all passed\n");
  return 0;
}
