// SPDX-License-Identifier: GPL-3.0-or-later

// No limit reads back as RLIM_INFINITY, which Darwin spells INT64_MAX (Linux's is ~0):
// Chromium's V8 CHECKs that RLIMIT_DATA's is not negative. Only limits that are infinite on
// a Mac and on a phone alike are read, and set back to what they were.
#include "abi.h"
#include <stdint.h>
#include <sys/resource.h>

static const char* say(rlim_t v) {
  return v == RLIM_INFINITY ? "RLIM_INFINITY" : (int64_t)v < 0 ? "negative" : "finite";
}

int main(void) {
  REC("RLIM_INFINITY", "%#llx", (unsigned long long)RLIM_INFINITY);
  static const struct { int r; const char* cur; const char* max; } kLimits[] = {
      {RLIMIT_DATA, "data cur", "data max"},
      {RLIMIT_FSIZE, "fsize cur", "fsize max"},
      {RLIMIT_CPU, "cpu cur", "cpu max"},
  };
  for (unsigned i = 0; i < sizeof kLimits / sizeof kLimits[0]; i++) {
    struct rlimit rl;
    if (getrlimit(kLimits[i].r, &rl) != 0) {
      REC(kLimits[i].cur, "error");
      continue;
    }
    REC(kLimits[i].cur, "%s", say(rl.rlim_cur));
    REC(kLimits[i].max, "%s", say(rl.rlim_max));
  }
  // A finite soft limit and back to none: both read back as set.
  struct rlimit rl, set;
  getrlimit(RLIMIT_DATA, &rl);
  set = rl;
  set.rlim_cur = 1ull << 40;
  REC("set data finite", "%d", setrlimit(RLIMIT_DATA, &set));
  getrlimit(RLIMIT_DATA, &set);
  REC("data finite reads", "%d", set.rlim_cur == 1ull << 40);
  REC("set data back", "%d", setrlimit(RLIMIT_DATA, &rl));
  getrlimit(RLIMIT_DATA, &set);
  REC("data back reads", "%s", say(set.rlim_cur));
  ABI_END();
  return 0;
}
