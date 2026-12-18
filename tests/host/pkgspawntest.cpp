// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../guest/installer/pkg_spawn.h"

#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

namespace {

int failures = 0;

void check(bool ok, const char* what) {
  if (!ok) {
    fprintf(stderr, "FAIL %s\n", what);
    ++failures;
  } else {
    printf("ok %s\n", what);
  }
}

}  // namespace

int main() {
  // Force pipe allocation into low descriptor slots (5 and 6) and verify relocation above 6
  // preserves pipe I/O and FD_CLOEXEC while freeing fds 5 and 6 for APT::Status-Fd=5 / Keep-Fds=6.
  close(5);
  close(6);
  int p1[2] = {-1, -1};
  int p2[2] = {-1, -1};
  check(pipe(p1) == 0 && pipe(p2) == 0, "create low pipes");
  bool hadLow = (p1[0] <= 6 || p1[1] <= 6 || p2[0] <= 6 || p2[1] <= 6);
  check(hadLow, "at least one pipe endpoint landed in <= 6");
  check(pkgRelocatePipeAbove(p1, 6) == 0 && pkgRelocatePipeAbove(p2, 6) == 0,
        "relocate pipes above fd 6");
  check(p1[0] > 6 && p1[1] > 6 && p2[0] > 6 && p2[1] > 6,
        "all relocated endpoints are >= 7");
  check((fcntl(p1[0], F_GETFD) & FD_CLOEXEC) != 0 && (fcntl(p1[1], F_GETFD) & FD_CLOEXEC) != 0,
        "relocated pipe endpoints carry FD_CLOEXEC");
  // Simulate child dup2 onto fd 5 and 6 followed by closing relocated parent endpoints:
  // fds 5 and 6 must stay open and deliver their exact payloads.
  check(dup2(p2[1], 5) == 5 && dup2(p1[1], 6) == 6, "dup2 onto APT fds 5 and 6");
  close(p1[1]);
  close(p2[1]);
  check(write(5, "pmstatus:dpkg:50\n", 17) == 17 && write(6, "finish:ok\n", 10) == 10,
        "APT fds 5 and 6 remain open after closing relocated pipe write ends");
  close(5);
  close(6);
  char buf1[32] = {}, buf2[32] = {};
  check(read(p2[0], buf2, sizeof buf2 - 1) == 17 && strcmp(buf2, "pmstatus:dpkg:50\n") == 0,
        "status fd 5 stream intact");
  check(read(p1[0], buf1, sizeof buf1 - 1) == 10 && strcmp(buf1, "finish:ok\n") == 0,
        "finish fd 6 stream intact");
  close(p1[0]);
  close(p2[0]);

  if (failures) {
    fprintf(stderr, "pkgspawntest: %d failed\n", failures);
    return 1;
  }
  printf("pkgspawntest: all ok\n");
  return 0;
}
