// SPDX-License-Identifier: GPL-3.0-or-later

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>

#include "abi.h"

static int fd;

static int expected;

static void check_owner(void) {
  struct flock query = {.l_type = F_RDLCK, .l_whence = SEEK_SET};
  if (fcntl(fd, F_GETLK, &query)) _exit(2);
  if (query.l_type != expected || (expected != F_UNLCK && query.l_pid != getppid())) _exit(3);
  query = (struct flock){.l_type = F_UNLCK, .l_whence = SEEK_SET};
  if (fcntl(fd, F_GETLK, &query)) _exit(4);
  _exit(query.l_type == expected ? 0 : 5);
}

int main(void) {
  char path[] = "/tmp/locktype.XXXXXX";
  fd = mkstemp(path);
  if (fd < 0 || unlink(path)) return 1;
  struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
  if (fcntl(fd, F_SETLK, &lock)) return 1;
  lock.l_type = 0;
  int rc = fcntl(-1, F_SETLK, &lock);
  REC("invalid fd and type", "rc %d errno %d", rc, rc < 0 ? errno : 0);
  rc = fcntl(fd, F_SETLK, &lock);
  REC("unknown type", "rc %d errno %d", rc, rc < 0 ? errno : 0);
  expected = F_WRLCK;
  abi_child("writer survives invalid request", check_owner);
  lock.l_type = F_RDLCK;
  if (fcntl(fd, F_SETLK, &lock)) return 1;
  expected = F_UNLCK;
  abi_child("reader does not conflict", check_owner);
  lock.l_type = F_UNLCK;
  rc = fcntl(fd, F_GETLK, &lock);
  REC("query unlock", "rc %d errno %d", rc, rc < 0 ? errno : 0);
  lock.l_type = F_UNLCK;
  if (fcntl(fd, F_SETLK, &lock)) return 1;
  lock.l_type = -1;
  rc = fcntl(fd, F_OFD_SETLK, &lock);
  REC("invalid OFD type", "rc %d errno %d", rc, rc < 0 ? errno : 0);
  lock.l_type = F_UNLCK;
  rc = fcntl(fd, F_OFD_GETLK, &lock);
  REC("OFD query unlock", "rc %d errno %d", rc, rc < 0 ? errno : 0);
  close(fd);
  ABI_END();
  return 0;
}
