// SPDX-License-Identifier: GPL-3.0-or-later

// A NULL path is a bad guest pointer, not a kernel fault: path syscalls answer EFAULT.
#include <errno.h>
#include <fcntl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

#include "abi.h"

static void rec(const char* key, int r) {
  REC(key, "r=%d errno=%d", r, r ? errno : 0);
}

int main(void) {
  struct statfs sfs;
  errno = 0;
  rec("statfs null path", statfs(NULL, &sfs));
  struct stat st;
  errno = 0;
  rec("stat null path", stat(NULL, &st));
  errno = 0;
  rec("lstat null path", lstat(NULL, &st));
  errno = 0;
  rec("access null path", access(NULL, F_OK));
  errno = 0;
  rec("open null path", open(NULL, O_RDONLY));
  errno = 0;
  rec("mkdir null path", mkdir(NULL, 0755));
  errno = 0;
  rec("unlink null path", unlink(NULL));
  ABI_END();
  return 0;
}
