// SPDX-License-Identifier: GPL-3.0-or-later
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/xattr.h>

#include "abi.h"

int main(void) {
  char name[] = "/tmp/xattrlist.XXXXXX";
  int fd = mkstemp(name);
  if (fd < 0) return 1;
  // macOS can add metadata to a new file. Compare the growth, not
  // the total, and never depend on the order in which names are listed.
  ssize_t initial = flistxattr(fd, NULL, 0, 0);
  if (initial < 0) return 1;
  const char a[] = "org.example.a", b[] = "org.example.second";
  if (fsetxattr(fd, a, "a", 1, 0, 0) || fsetxattr(fd, b, "b", 1, 0, 0)) return 1;
  ssize_t size = listxattr(name, NULL, 0, XATTR_NOFOLLOW);
  REC("size", "%zd", size - initial);
  char names[512];
  ssize_t n = flistxattr(fd, names, 1, 0);
  REC("short", "result %zd errno %d", n, n < 0 ? errno : 0);
  n = listxattr(name, names, sizeof names, 0);
  int found = 0;
  for (ssize_t i = 0; i < n; i += strlen(names + i) + 1) {
    if (!strncmp(names + i, "idroid.", 7)) return 1;
    if (!strcmp(names + i, a)) found |= 1;
    if (!strcmp(names + i, b)) found |= 2;
  }
  REC("names", "bytes %zd both %d", n - initial, found == 3);
  char link[128];
  snprintf(link, sizeof link, "%s-link", name);
  if (symlink(name, link)) return 1;
  int saved = open(link, O_RDONLY | O_SYMLINK);
  if (saved < 0 || unlink(link)) return 1;
  n = flistxattr(saved, names, sizeof names, 0);
  int target = 0;
  for (ssize_t i = 0; i < n; i += strlen(names + i) + 1)
    if (!strcmp(names + i, a)) target = 1;
  REC("held link", "ok %d target %d", n >= 0, target);
  close(saved);
  if (unlink(name) || fremovexattr(fd, a, 0)) return 1;
  n = flistxattr(fd, NULL, 0, 0);
  REC("one left", "bytes %zd", n - initial);
  close(fd);
  n = listxattr(name, NULL, 0, 0);
  REC("missing", "result %zd errno %d", n, n < 0 ? errno : 0);
  ABI_END();
  return 0;
}
