// SPDX-License-Identifier: GPL-3.0-or-later
#include <errno.h>
#include <stdlib.h>

#include "abi.h"

static void seek(int fd, const char *key, off_t start, int whence) {
  off_t pos = lseek(fd, start, whence);
  REC(key, "offset %lld errno %d", (long long)pos, pos < 0 ? errno : 0);
}

int main(void) {
  char name[] = "/tmp/seekdata.XXXXXX";
  int fd = mkstemp(name);
  if (fd < 0) return 1;
  unlink(name);
  // A single extent avoids depending on allocation block size or hole punching.
  if (write(fd, "data", 4) != 4) return 1;
  seek(fd, "first data", 0, SEEK_DATA);
  seek(fd, "inside data", 2, SEEK_DATA);
  seek(fd, "implicit hole", 0, SEEK_HOLE);
  seek(fd, "current offset", 0, SEEK_CUR);
  seek(fd, "data beyond end", 5, SEEK_DATA);
  seek(fd, "hole beyond end", 5, SEEK_HOLE);
  close(fd);
  ABI_END();
  return 0;
}
