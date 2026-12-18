// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

// Tracks the iOS screen displaced when Android opens the clipboard helper
// (iDroid Assistant or legacy iDroid Clip) for a text transfer, so the prior
// app or Home Screen can be restored once the transfer finishes without
// overriding manual navigation.
enum ClipboardRestoreAction {
  kClipboardRestoreNone = 0,
  kClipboardRestoreHome = 1,
  kClipboardRestoreApp = 2,
};

struct ClipboardRestoreState {
  bool active;
  char helper[128];
  char previous[128];
};

static inline bool clipboard_restore_is_home(const char *bundle) {
  return !bundle || !bundle[0] || strcmp(bundle, "com.apple.springboard") == 0;
}

static inline bool clipboard_restore_copy(char *dst, size_t cap, const char *src) {
  if (!dst || cap == 0) return false;
  if (!src) {
    dst[0] = 0;
    return true;
  }
  size_t len = strlen(src);
  if (len >= cap) return false;
  memcpy(dst, src, len + 1);
  return true;
}

static inline void clipboard_restore_reset(struct ClipboardRestoreState *state) {
  if (!state) return;
  state->active = false;
  state->helper[0] = 0;
  state->previous[0] = 0;
}

// Records what was frontmost right before opening `helper` for a clipboard transfer.
static inline void clipboard_restore_begin(struct ClipboardRestoreState *state,
                                           const char *frontmost,
                                           const char *helper) {
  if (!state || !helper || !helper[0]) return;
  // A repeated transfer while our already-opened helper is still in front must
  // keep the original screen to return to rather than forgetting it.
  if (state->active && frontmost && strcmp(frontmost, state->helper) == 0) {
    if (!clipboard_restore_copy(state->helper, sizeof state->helper, helper))
      clipboard_restore_reset(state);
    return;
  }
  // If the user explicitly opened the helper beforehand, leave it open.
  if (frontmost && strcmp(frontmost, helper) == 0) {
    clipboard_restore_reset(state);
    return;
  }
  char next_helper[sizeof state->helper];
  char next_previous[sizeof state->previous];
  if (!clipboard_restore_copy(next_helper, sizeof next_helper, helper)) {
    clipboard_restore_reset(state);
    return;
  }
  const char *prev = clipboard_restore_is_home(frontmost) ? "" : frontmost;
  if (!clipboard_restore_copy(next_previous, sizeof next_previous, prev)) {
    clipboard_restore_reset(state);
    return;
  }
  memcpy(state->helper, next_helper, sizeof state->helper);
  memcpy(state->previous, next_previous, sizeof state->previous);
  state->active = true;
}

// Consumes pending restore state once Android finishes the clipboard transfer.
// Restores only if the helper we opened is still frontmost.
static inline enum ClipboardRestoreAction clipboard_restore_finish(
    struct ClipboardRestoreState *state,
    const char *current_frontmost,
    char *out_app,
    size_t out_cap) {
  if (out_app && out_cap > 0) out_app[0] = 0;
  if (!state || !state->active) return kClipboardRestoreNone;

  char helper[sizeof state->helper];
  char previous[sizeof state->previous];
  memcpy(helper, state->helper, sizeof helper);
  memcpy(previous, state->previous, sizeof previous);
  clipboard_restore_reset(state);

  if (!current_frontmost || strcmp(current_frontmost, helper) != 0)
    return kClipboardRestoreNone;
  if (!previous[0]) return kClipboardRestoreHome;
  if (!clipboard_restore_copy(out_app, out_cap, previous))
    return kClipboardRestoreNone;
  return kClipboardRestoreApp;
}
