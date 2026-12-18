// SPDX-License-Identifier: GPL-3.0-or-later
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "abi.h"

static void punch(int fd, const char *key, off_t offset, off_t length) {
  fpunchhole_t range = {.fp_offset = offset, .fp_length = length};
  int r = fcntl(fd, F_PUNCHHOLE, &range);
  REC(key, "result %d errno %d", r, r ? errno : 0);
}

int main(void) {
  char name[] = "/tmp/punch.XXXXXX";
  int fd = mkstemp(name);
  int ro = open(name, O_RDONLY);
  if (fd < 0 || ro < 0) return 1;
  unlink(name);
  enum { block = 16384 };
  static char data[3 * block], expected[3 * block];
  memset(data, 'x', sizeof data);
  memcpy(expected, data, sizeof data);
  memset(expected + block, 0, block);
  if (write(fd, data, sizeof data) != sizeof data) return 1;
  punch(ro, "read only", 0, block);
  punch(fd, "unaligned", 1, block);
  punch(fd, "negative", -block, block);
  punch(fd, "empty", 0, 0);
  punch(fd, "middle", block, block);
  punch(fd, "past end", 4 * block, block);
  struct stat st;
  if (fstat(fd, &st) || pread(fd, data, sizeof data, 0) != sizeof data) return 1;
  REC("contents", "size %lld position %lld only middle zero %d", (long long)st.st_size,
      (long long)lseek(fd, 0, SEEK_CUR), !memcmp(data, expected, sizeof data));
  close(ro);
  close(fd);
  ABI_END();
  return 0;
}
