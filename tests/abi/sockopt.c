// SPDX-License-Identifier: GPL-3.0-or-later

// Socket options that are read back: SO_NOSIGPIPE, the receive timeout, the type, the buffer
// sizes; and a closed descriptor. A buffer size reads back as it was set, up to
// kern.ipc.maxsockbuf, where Linux reads back twice what it kept. That limit is the machine's
// (XNU lowers its 8 MiB on a small mbuf pool: 6 MiB on a Mac in CI), so a size above it is
// recorded against the sysctl, not as a number.
#include <errno.h>
#include <limits.h>
#include <netinet/in.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/time.h>

#include "abi.h"

static void get_int(const char* key, int fd, int opt) {
  int value = 0x5a5a5a5a;
  socklen_t len = sizeof value;
  errno = 0;
  int r = getsockopt(fd, SOL_SOCKET, opt, &value, &len);
  if (r) REC(key, "r=%d errno=%d", r, errno);
  else REC(key, "r=0 len=%u value=%d", len, value);
}

static void set_int(const char* key, int fd, int opt, int value) {
  errno = 0;
  int r = setsockopt(fd, SOL_SOCKET, opt, &value, sizeof value);
  REC(key, "r=%d errno=%d", r, r ? errno : 0);
}

int main(void) {
  int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  get_int("NOSIGPIPE of a new socket", fd, SO_NOSIGPIPE);
  set_int("set NOSIGPIPE 0", fd, SO_NOSIGPIPE, 0);
  get_int("NOSIGPIPE after 0", fd, SO_NOSIGPIPE);
  set_int("set NOSIGPIPE 1", fd, SO_NOSIGPIPE, 1);
  get_int("NOSIGPIPE after 1", fd, SO_NOSIGPIPE);
  set_int("set NOSIGPIPE 5", fd, SO_NOSIGPIPE, 5);
  get_int("NOSIGPIPE after 5", fd, SO_NOSIGPIPE);
  set_int("set NOSIGPIPE 0 again", fd, SO_NOSIGPIPE, 0);
  get_int("NOSIGPIPE after 0 again", fd, SO_NOSIGPIPE);
  get_int("TYPE of a datagram socket", fd, SO_TYPE);
  get_int("ERROR of a new socket", fd, SO_ERROR);

  // The timeout as a timeval whose padding is not zero (a time every tick length holds).
  struct timeval tv;
  memset(&tv, 0xaa, sizeof tv);
  tv.tv_sec = 1;
  tv.tv_usec = 500000;
  errno = 0;
  int r = setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  REC("set RCVTIMEO", "r=%d errno=%d", r, r ? errno : 0);
  struct timeval got = {0, 0};
  socklen_t len = sizeof got;
  r = getsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &got, &len);
  REC("RCVTIMEO", "r=%d len=%u sec=%lld usec=%d", r, len, (long long)got.tv_sec, (int)got.tv_usec);
  errno = 0;
  r = setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, 4);
  REC("set RCVTIMEO, 4 bytes", "r=%d errno=%d", r, r ? errno : 0);

  set_int("set RCVBUF 100000", fd, SO_RCVBUF, 100000);
  get_int("RCVBUF after 100000", fd, SO_RCVBUF);
  set_int("set RCVBUF 1", fd, SO_RCVBUF, 1);
  get_int("RCVBUF after 1", fd, SO_RCVBUF);
  set_int("set RCVBUF INT_MAX", fd, SO_RCVBUF, INT_MAX);
  int most = 0, value = 0;
  size_t most_len = sizeof most;
  int sr = sysctlbyname("kern.ipc.maxsockbuf", &most, &most_len, NULL, 0);
  REC("kern.ipc.maxsockbuf", "r=%d len=%zu", sr, most_len);
  len = sizeof value;
  r = getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &value, &len);
  REC("RCVBUF after INT_MAX", "r=%d len=%u %s", r, len,
      value == most ? "kern.ipc.maxsockbuf" : value > most ? "above kern.ipc.maxsockbuf" : "below it");
  set_int("set RCVBUF 0", fd, SO_RCVBUF, 0);
  set_int("set RCVBUF -1", fd, SO_RCVBUF, -1);
  set_int("set SNDBUF 50000", fd, SO_SNDBUF, 50000);
  get_int("SNDBUF after 50000", fd, SO_SNDBUF);
  errno = 0;
  r = setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &tv, 2);
  REC("set SNDBUF, 2 bytes", "r=%d errno=%d", r, r ? errno : 0);

  close(fd);
  get_int("ERROR of a closed descriptor", fd, SO_ERROR);
  set_int("set NOSIGPIPE on a closed descriptor", fd, SO_NOSIGPIPE, 1);
  ABI_END();
  return 0;
}
