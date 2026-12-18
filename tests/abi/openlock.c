// SPDX-License-Identifier: GPL-3.0-or-later
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/mman.h>

#include "abi.h"

static void attempt(const char *key, const char *name, int flags) {
  int fd = open(name, O_RDWR | O_NONBLOCK | flags);
  REC(key, "opened %d errno %d", fd >= 0, fd < 0 ? errno : 0);
  if (fd >= 0) close(fd);
}

int main(void) {
  char name[] = "/tmp/openlock.XXXXXX";
  int fd = mkstemp(name);
  if (fd < 0 || write(fd, "abc", 3) != 3) return 1;
  close(fd);
  int reader = open(name, O_RDONLY | O_SHLOCK | O_NONBLOCK);
  if (reader < 0) return 1;
  attempt("another reader", name, O_SHLOCK);
  attempt("exclusive", name, O_EXLOCK);
  attempt("exclusive truncate", name, O_EXLOCK | O_TRUNC);
  struct stat st;
  if (fstat(reader, &st)) return 1;
  REC("length", "%lld", (long long)st.st_size);
  void *map = mmap(NULL, getpagesize(), PROT_READ, MAP_SHARED, reader, 0);
  if (map == MAP_FAILED) return 1;
  int retained = dup(reader);
  if (retained < 0) return 1;
  close(reader);
  attempt("mapped with duplicate", name, O_EXLOCK);
  close(retained);
  if (*(volatile char *)map != 'a') return 1;
  attempt("mapped after last close", name, O_EXLOCK);
  if (munmap(map, getpagesize())) return 1;
  int writer = open(name, O_RDWR | O_EXLOCK | O_NONBLOCK);
  if (writer < 0) return 1;
  attempt("reader during write", name, O_SHLOCK);
  int alias = dup(writer);
  close(writer);
  attempt("writer still open", name, O_EXLOCK);
  close(alias);
  attempt("last close", name, O_EXLOCK);
  fd = open(name, O_RDONLY | O_EXLOCK | O_NONBLOCK | O_TRUNC);
  if (fd < 0 || fstat(fd, &st)) return 1;
  REC("truncate after release", "length %lld readonly %d", (long long)st.st_size,
      (fcntl(fd, F_GETFL) & O_ACCMODE) == O_RDONLY);
  close(fd);
  fd = open("/tmp", O_RDONLY | O_EXLOCK | O_NONBLOCK | O_TRUNC);
  REC("directory", "opened %d errno %d", fd >= 0, fd < 0 ? errno : 0);
  if (fd >= 0) close(fd);
  unlink(name);
  ABI_END();
  return 0;
}
