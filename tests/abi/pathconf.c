// SPDX-License-Identifier: GPL-3.0-or-later
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <stdlib.h>

#include "abi.h"

static void result(const char *key, long value) {
  REC(key, "value %ld errno %d", value, value < 0 ? errno : 0);
}

int main(void) {
  char name[] = "/tmp/pathconf.XXXXXX";
  int fd = mkstemp(name);
  if (fd < 0) return 1;
  result("file", pathconf(name, _PC_NAME_MAX));
  result("name characters", pathconf(name, _PC_NAME_CHARS_MAX));
  result("file size bits", fpathconf(fd, _PC_FILESIZEBITS));
  if (unlink(name)) return 1;
  result("gone", pathconf(name, _PC_NAME_MAX));
  result("open after unlink", fpathconf(fd, _PC_NAME_MAX));
  result("unknown", fpathconf(fd, 9999));
  close(fd);
  result("closed", fpathconf(fd, _PC_NAME_MAX));
  if (mkfifo(name, 0600)) return 1;
  fd = open(name, O_RDONLY | O_NONBLOCK);
  if (fd < 0) return 1;
  result("fifo path", pathconf(name, _PC_LINK_MAX));
  result("fifo fd", fpathconf(fd, _PC_LINK_MAX));
  close(fd);
  unlink(name);
  int p[2];
  if (pipe(p)) return 1;
  result("atomic writes", fpathconf(p[1], _PC_PIPE_BUF));
  result("pipe name", fpathconf(p[0], _PC_NAME_MAX));
  close(p[0]);
  close(p[1]);
  ABI_END();
  return 0;
}
