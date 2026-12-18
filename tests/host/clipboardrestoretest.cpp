// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../guest/installer/clipboard_restore.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

void check(bool ok, const char *msg) {
  if (!ok) {
    std::fprintf(stderr, "clipboardrestoretest: FAIL: %s\n", msg);
    std::exit(1);
  }
}

void test_restore_previous_app() {
  ClipboardRestoreState st{};
  char target[128];

  clipboard_restore_begin(&st, "com.apple.mobilenotes", "dev.idroid.install");
  check(st.active, "records displacement from Notes");

  auto action = clipboard_restore_finish(&st, "dev.idroid.install", target, sizeof target);
  check(action == kClipboardRestoreApp, "restores previous app");
  check(std::strcmp(target, "com.apple.mobilenotes") == 0, "restores exact bundle ID");
  check(!st.active, "state cleared after restore");

  // Second restore is a safe no-op.
  action = clipboard_restore_finish(&st, "dev.idroid.install", target, sizeof target);
  check(action == kClipboardRestoreNone, "second restore is a no-op");
}

void test_restore_home_screen() {
  ClipboardRestoreState st{};
  char target[128];

  const char *homes[] = {nullptr, "", "com.apple.springboard"};
  for (const char *home : homes) {
    clipboard_restore_begin(&st, home, "dev.idroid.install");
    check(st.active, "records displacement from Home Screen");
    auto action = clipboard_restore_finish(&st, "dev.idroid.install", target, sizeof target);
    check(action == kClipboardRestoreHome, "returns to Home Screen");
    check(target[0] == 0, "out_app stays empty for Home Screen");
  }
}

void test_keep_helper_when_already_open() {
  ClipboardRestoreState st{};
  char target[128];

  clipboard_restore_begin(&st, "dev.idroid.install", "dev.idroid.install");
  check(!st.active, "does not track when user already opened iDroid Assistant");

  auto action = clipboard_restore_finish(&st, "dev.idroid.install", target, sizeof target);
  check(action == kClipboardRestoreNone, "leaves user-opened helper in place");
}

void test_skip_restore_after_manual_navigation() {
  ClipboardRestoreState st{};
  char target[128];

  clipboard_restore_begin(&st, "com.apple.Music", "dev.idroid.install");
  // User manually switched to Safari before transfer finished.
  auto action = clipboard_restore_finish(&st, "com.apple.mobilesafari", target, sizeof target);
  check(action == kClipboardRestoreNone, "never overrides manual app switch");
  check(!st.active, "clears state even when skipped");

  clipboard_restore_begin(&st, "com.apple.Music", "dev.idroid.install");
  // User manually went Home before transfer finished.
  action = clipboard_restore_finish(&st, nullptr, target, sizeof target);
  check(action == kClipboardRestoreNone, "never overrides manual return Home");
}

void test_repeated_open_preserves_original_screen() {
  ClipboardRestoreState st{};
  char target[128];

  clipboard_restore_begin(&st, "com.apple.mobilesafari", "dev.idroid.install");
  // Second open arrives while helper is still frontmost.
  clipboard_restore_begin(&st, "dev.idroid.install", "dev.idroid.install");
  check(st.active, "stays active across repeated open");

  auto action = clipboard_restore_finish(&st, "dev.idroid.install", target, sizeof target);
  check(action == kClipboardRestoreApp, "still restores original app");
  check(std::strcmp(target, "com.apple.mobilesafari") == 0, "preserves original Safari bundle ID");
}

void test_legacy_clip_and_bounds() {
  ClipboardRestoreState st{};
  char target[128];

  clipboard_restore_begin(&st, "com.apple.Music", "dev.idroid.clip");
  auto action = clipboard_restore_finish(&st, "dev.idroid.clip", target, sizeof target);
  check(action == kClipboardRestoreApp && std::strcmp(target, "com.apple.Music") == 0,
        "legacy dev.idroid.clip restores previous app");

  char huge[200];
  std::memset(huge, 'a', sizeof huge - 1);
  huge[sizeof huge - 1] = 0;
  clipboard_restore_begin(&st, huge, "dev.idroid.install");
  check(!st.active, "rejects overlong previous bundle ID cleanly");

  clipboard_restore_begin(&st, "com.apple.Music", huge);
  check(!st.active, "rejects overlong helper bundle ID cleanly");

  clipboard_restore_begin(&st, "com.apple.Music", "dev.idroid.install");
  char tiny[4];
  action = clipboard_restore_finish(&st, "dev.idroid.install", tiny, sizeof tiny);
  check(action == kClipboardRestoreNone && tiny[0] == 0, "rejects tiny output buffer cleanly");
}

}  // namespace

int main() {
  test_restore_previous_app();
  test_restore_home_screen();
  test_keep_helper_when_already_open();
  test_skip_restore_after_manual_navigation();
  test_repeated_open_preserves_original_screen();
  test_legacy_clip_and_bounds();
  std::puts("clipboardrestoretest: ok");
  return 0;
}
