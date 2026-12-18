// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <cstdint>

namespace idroid {

// The guest requests a refresh. Keep a steady number of extra refreshes when
// delivery repeatedly misses it. A reduction costs a picture, so demand more
// evidence to reduce than to raise. All calls are under the frame-info lock.
// Times are CLOCK_MONOTONIC nanoseconds. Zero denotes a missing timestamp.
class FramePace {
 public:
  static constexpr uint64_t kWayNs = 2 * (1000000000ull / 60);
  static constexpr uint32_t kDeepest = 7;

  static uint32_t most(uint64_t period) {
    if (!period) return 0;
    const uint64_t whole = (kWayNs + period / 8) / period;
    return whole < 2 ? 0 : static_cast<uint32_t>(std::min<uint64_t>(whole - 1, kDeepest));
  }

  // Retain the target as it was at issue. Feedback can arrive several swaps
  // later, after a phase change, or after a different queue depth was chosen.
  uint64_t not_before(uint32_t swap, uint64_t asked, uint64_t given, uint64_t lead, uint64_t period) {
    if (!period || !asked || !lead) return 0;
    if (period != period_ || given < given_ || given - given_ >= 120 * period) {
      *this = {};
      period_ = period;
    } else if (given - given_ >= 4 * period) {
      // A gap is a cheap opportunity to step down, but only if several
      // preceding frames had room. Idling alone says nothing about load.
      if (later_ && spare_ >= 4) --later_;
      clear_votes();
      for (auto& f : pending_) f = {};
    }
    given_ = given;
    pending_[swap % kSlots] = {swap, later_, asked, given, lead, 0};
    const uint64_t target = asked + later_ * period;
    return target > period / 4 ? target - period / 4 : 0;
  }

  // Old hosts cannot timestamp sendmsg. Their reply provides a rough
  // readiness estimate for recovery only, never a transit sample.
  void returned(uint32_t swap, uint64_t now) {
    auto& f = pending_[swap % kSlots];
    if (f.swap == swap && f.asked) f.reply = now;
  }

  // age = glass - host sendmsg, transit = max(app preparation, GPU ready)
  // - host sendmsg. Only transit excludes the wait for the chosen refresh.
  // Only the host can safely pair the image with a swap.
  void shown(uint32_t swap, uint64_t glass, uint64_t age, uint64_t transit,
             bool has_slack = false, int64_t slack = 0) {
    auto& slot = pending_[swap % kSlots];
    if (!slot.asked || slot.swap != swap) return;
    const Pending f = slot;
    slot = {};
    if (!glass || glass <= last_ || glass < f.given || glass - f.given > 16 * period_) return;
    last_ = glass;
    const bool sent = age && age <= glass - f.given;
    const bool sample = sent && transit && transit < age && transit <= 2 * period_;
    if (sample) {
      samples_[next_] = transit;
      next_ = (next_ + 1) % kWindow;
      if (count_ < kWindow) ++count_;
      uint64_t sorted[kWindow];
      std::copy_n(samples_, count_, sorted);
      // Lower P90. One exceptional copy cannot set the budget on its own.
      const unsigned tail = (count_ - 1) * 9 / 10;
      std::nth_element(sorted, sorted + tail, sorted + count_);
      budget_ = sorted[tail];
      missing_ = 0;
    } else if (++missing_ >= kWindow) {
      budget_ = next_ = count_ = 0;
    }
    if (f.kept != later_) return;  // in flight before the last step

    const int64_t period = period_;
    const int64_t target = f.asked + later_ * period_;
    const bool late = int64_t(glass) > target + period / 2;
    const bool estimate = sent && count_ >= 4;
    const bool reply = f.reply >= f.given && f.reply <= glass;
    const int64_t ready = estimate ? glass - age + budget_ : reply ? f.reply : glass;
    const int64_t room = target - int64_t(f.lead) - ready;
    // A late presentation is direct evidence. Predict marginal misses
    // only with recent delivery samples. Do not count an uncertain reply.
    const bool miss = late || (estimate && room < 0) || (has_slack && slack < 0);
    const int64_t reserve = period / 12;
    const bool spare = (estimate || reply) && room >= period + reserve &&
                       (!has_slack || slack >= period + reserve);
    votes_ = ((votes_ << 1) | unsigned(miss)) & 0x3fu;
    spare_ = !miss && spare ? std::min(spare_ + 1, 16u) : 0;
    if (later_ < most(period_) && __builtin_popcount(votes_) >= 3) {
      ++later_;
      clear_votes();
    } else if (later_ && spare_ >= 16) {
      --later_;
      clear_votes();
    }
  }

  uint32_t later() const { return later_; }
  uint64_t budget_ns() const { return budget_; }

 private:
  void clear_votes() { votes_ = spare_ = 0; }
  struct Pending {
    uint32_t swap, kept;
    uint64_t asked, given, lead, reply;
  };
  static constexpr unsigned kSlots = 32, kWindow = 32;
  Pending pending_[kSlots]{};
  uint64_t samples_[kWindow]{};
  uint64_t period_ = 0, given_ = 0, last_ = 0, budget_ = 0;
  unsigned next_ = 0, count_ = 0, missing_ = 0;
  uint32_t later_ = 0, votes_ = 0, spare_ = 0;
};

}  // namespace idroid
