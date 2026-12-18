// SPDX-License-Identifier: GPL-3.0-or-later
#include <sys/socket.h>
#include <sys/time.h>

#include "abi.h"

static void timeout(int s[2], int option, const char *key) {
  struct timeval limit = {1, 500000}, got = {0};
  socklen_t size = sizeof got;
  int alias = dup(s[0]);
  int set = setsockopt(s[0], SOL_SOCKET, option, &limit, sizeof limit);
  int get = getsockopt(alias, SOL_SOCKET, option, &got, &size);
  REC(key, "set %d get %d len %u sec %lld usec %d", set, get, size, (long long)got.tv_sec, got.tv_usec);
  close(alias);
}

static void pending(int fd, const char *key) {
  int bytes = -1;
  socklen_t size = sizeof bytes;
  int r = getsockopt(fd, SOL_SOCKET, SO_NREAD, &bytes, &size);
  REC(key, "get %d len %u bytes %d", r, size, bytes);
}

int main(void) {
  int s[2];
  char buf[8];
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, s)) return 1;
  timeout(s, SO_RCVTIMEO, "receive timeout");
  timeout(s, SO_SNDTIMEO, "send timeout");
  if (write(s[1], "hello", 5) != 5) return 1;
  pending(s[0], "before read");
  if (read(s[0], buf, 2) != 2) return 1;
  pending(s[0], "after partial read");
  if (read(s[0], buf, 3) != 3) return 1;
  pending(s[0], "drained");
  close(s[0]);
  close(s[1]);
  ABI_END();
  return 0;
}
