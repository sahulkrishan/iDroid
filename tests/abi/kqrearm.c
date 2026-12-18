// SPDX-License-Identifier: GPL-3.0-or-later
#include <sys/event.h>
#include <sys/socket.h>

#include "abi.h"

static int next(int q, int filter) {
  struct kevent event;
  struct timespec wait = {1, 0};
  int n = kevent(q, NULL, 0, &event, 1, &wait);
  return n == 1 && event.filter == filter && !(event.flags & EV_ERROR) && event.data > 0;
}

// Leave the socket ready. Only an explicit change to this filter should
// report it again, even if no new bytes arrive between calls.
static void check(const char *key, int filter) {
  int s[2], q = kqueue();
  if (q < 0 || socketpair(AF_UNIX, SOCK_STREAM, 0, s) || write(s[1], "abc", 3) != 3) return;
  struct kevent change, event;
  struct timespec now = {0};
  int results[4];
  int flags[] = {EV_ADD | EV_CLEAR, EV_ADD | EV_CLEAR, EV_ENABLE, EV_DISABLE, EV_ENABLE};
  for (int i = 0, j = 0; i < 5; i++) {
    EV_SET(&change, s[0], filter, flags[i], 0, 0, NULL);
    if (kevent(q, &change, 1, NULL, 0, NULL)) return;
    if (flags[i] != EV_DISABLE) results[j++] = next(q, filter);
  }
  REC(key, "initial %d re-add %d enable %d re-enable %d extra %d", results[0], results[1],
      results[2], results[3], kevent(q, NULL, 0, &event, 1, &now));
  close(q);
  close(s[0]);
  close(s[1]);
}

int main(void) {
  check("read", EVFILT_READ);
  check("write", EVFILT_WRITE);
  ABI_END();
  return 0;
}
