// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of identity::configure_display (built for Android, run on the device): every
// mode the app's PhoneDisplay can pass as --phone-display is one ikernel accepts, so no
// choice in Settings stops iOS from booting, and modes it cannot make are refused.
//   scripts/test-host.sh
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

#include "../../kernel/identity.h"
#include "../../kernel/path.h"

namespace idroid {
uint32_t g_log_mask = 0;
void logf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc(10, stderr);
}
[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  abort();
}
}  // namespace idroid

using namespace idroid;

static int failures;

// PhoneDisplay.WIDTHS, in app/src/dev/idroid/panel/PhoneDisplay.java.
static const int kWidths[] = {320, 346, 360, 390, 406, 460, 520};

// The mode PhoneDisplay makes for these points and scale on a panel of shortSide x longSide
// (0 x 0: no panel known), as its constructor works it out.
static std::string phone_display(int points, int scale, int shortSide, int longSide) {
  float ratio = shortSide > 0 ? static_cast<float>(longSide) / shortSide : 0;
  if (ratio < 844.0f / 390 || ratio > 21.0f / 9) ratio = 844.0f / 390;
  int height = 2 * static_cast<int>(std::lround(points * ratio / 2)) * scale;
  char spec[32];
  snprintf(spec, sizeof spec, "%dx%d@%d", points * scale, height, scale);
  return spec;
}

static void expect(const std::string& spec, bool want) {
  bool got = identity::configure_display(spec.c_str());
  if (got != want) {
    fprintf(stderr, "FAIL %s: %s, want %s\n", spec.c_str(), got ? "accepted" : "refused",
            want ? "accepted" : "refused");
    ++failures;
  } else {
    printf("ok %s %s\n", spec.c_str(), got ? "accepted" : "refused");
  }
}

int main() {
  const char* tmp = getenv("TMPDIR");
  if (!tmp || !*tmp) tmp = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  char root[256];
  snprintf(root, sizeof root, "%s/identitytest.XXXXXX", tmp);
  char* dir = mkdtemp(root);
  if (!dir) {
    perror("mkdtemp");
    return 1;
  }
  std::string caches = std::string(dir) + "/System/Library/Caches/idroid";
  for (const char* sub : {"/System", "/System/Library", "/System/Library/Caches", "/System/Library/Caches/idroid"})
    mkdir((std::string(dir) + sub).c_str(), 0755);
  if (FILE* f = fopen((caches + "/identity").c_str(), "w")) {
    fputs("machine=iPhone15,2\n", f);
    fclose(f);
  }
  path::set_root(dir);

  // Every width at both backing scales: the stock aspect (no panel), the Galaxy A56's
  // 1080 x 2340 (19.5:9), a 20:9 phone and the 21:9 limit.
  const int panels[][2] = {{0, 0}, {1080, 2340}, {1080, 2400}, {1080, 2520}};
  for (int points : kWidths)
    for (int scale = 2; scale <= 3; ++scale)
      for (const auto& p : panels) expect(phone_display(points, scale, p[0], p[1]), true);

  // 360 pt at 3x on a 1080 x 2340 panel is the panel's own pixels.
  if (phone_display(360, 3, 1080, 2340) != "1080x2340@3") {
    fprintf(stderr, "FAIL 360 pt on 1080 x 2340: %s\n", phone_display(360, 3, 1080, 2340).c_str());
    ++failures;
  }
  if (!identity::configure_display("1080x2340@3") || identity::display_scale() != 3 ||
      identity::get().panel_width != 1080 || identity::get().panel_height != 2340) {
    fprintf(stderr, "FAIL 1080x2340@3 does not set the panel\n");
    ++failures;
  }

  // What PhoneDisplay never makes.
  expect("1080x2340@4", false);   // no 4x
  expect("1083x2340@3", false);   // not a width it offers
  expect("1110x2406@3", false);   // 370 pt: not offered
  expect("1080x2342@3", false);   // an odd height in points
  expect("1080x2334@3", false);   // shorter than the stock aspect
  expect("1080x2526@3", false);   // longer than 21:9
  expect("1080x02340@3", false);  // not written as PhoneDisplay writes it

  std::error_code error;
  std::filesystem::remove_all(dir, error);
  if (failures) {
    fprintf(stderr, "identitytest: %d failures\n", failures);
    return 1;
  }
  printf("identitytest: done\n");
  return 0;
}
