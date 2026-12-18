// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdbool.h>
#include <stdint.h>

static const int64_t kMaxFirstAgeMs = 2 * 60 * 1000;

struct HostFixState {
  bool initialized;
  uint32_t sent;
};

struct HostFixAction {
  bool initialize;
  bool simulate;
};

// Run on the main thread. The first recent fix initializes Location Services
// even if an accessory got there first. Keep checking the age until we start
// simulating, even if the bridge has already initialized Location Services.
static inline struct HostFixAction host_fix(struct HostFixState* state, uint32_t generation,
                                            int64_t age_ms, bool paused, bool resuming) {
  struct HostFixAction action = {0};
  if (!generation || (!state->sent && age_ms > kMaxFirstAgeMs)) return action;
  if (!state->initialized) {
    state->initialized = true;
    action.initialize = true;
  }
  if (paused) return action;
  // The disconnect timer can read a newer fix while a previous one is queued.
  if (state->sent && (int32_t)(generation - state->sent) < 0) return action;
  if (!resuming && generation == state->sent) return action;
  state->sent = generation;
  action.simulate = true;
  return action;
}
