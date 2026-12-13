// SPDX-License-Identifier: GPL-3.0-or-later

// Verifies /dev/idroid-mic is restricted to audiomxd (other guest processes receive EACCES).
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

int main(void) {
  int bad = 0;
  int modes[3] = {O_RDONLY, O_WRONLY, O_RDWR};
  for (int i = 0; i < 3; ++i) {
    errno = 0;
    int fd = open("/dev/idroid-mic", modes[i] | O_NONBLOCK | O_CLOEXEC);
    if (fd >= 0 || errno != EACCES) {
      fprintf(stderr, "micaccess: mode %d gave fd=%d errno=%d (expected -1, EACCES=%d)\n",
              i, fd, errno, EACCES);
      if (fd >= 0) close(fd);
      bad = 1;
    }
  }
  puts(bad ? "FAILED" : "done");
  return bad;
}
