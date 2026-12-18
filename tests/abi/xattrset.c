// SPDX-License-Identifier: GPL-3.0-or-later
#include <errno.h>
#include <stdlib.h>
#include <sys/xattr.h>

#include "abi.h"

static void result(const char *key, int ret) {
  REC(key, "result %d errno %d", ret, ret < 0 ? errno : 0);
}

int main(void) {
  char path[] = "/tmp/xattrset.XXXXXX";
  int fd = mkstemp(path);
  if (fd < 0) return 1;
  const char *name = "org.example.value";
  result("missing", fsetxattr(fd, name, "x", 1, 0, XATTR_REPLACE));
  result("create", setxattr(path, name, "a", 1, 0, XATTR_CREATE | XATTR_NOFOLLOW));
  result("exists", fsetxattr(fd, name, "b", 1, 0, XATTR_CREATE));
  char value = 0;
  if (getxattr(path, name, &value, 1, 0, 0) != 1) return 1;
  REC("after duplicate", "%c", value);
  result("replace", setxattr(path, name, "c", 1, 0, XATTR_REPLACE));
  result("both", fsetxattr(fd, name, "d", 1, 0, XATTR_CREATE | XATTR_REPLACE));
  if (fgetxattr(fd, name, &value, 1, 0, 0) != 1) return 1;
  REC("after replace", "%c", value);
  unlink(path);
  close(fd);
  ABI_END();
  return 0;
}
