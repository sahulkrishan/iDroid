// SPDX-License-Identifier: GPL-3.0-or-later

// stty begins by reading a terminal's line discipline with TIOCGETD and setting TTYDISC
// with TIOCSETD. Homebrew's keypress wait calls stty, so these must behave as on XNU.
#include <errno.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/ttycom.h>
#include <unistd.h>
#include <util.h>

#include "abi.h"

static void call(const char* key, int fd, unsigned long req, int* ldisc) {
  int r = ioctl(fd, req, ldisc);
  REC(key, "r=%d errno=%d ldisc=%d", r, r ? errno : 0, ldisc ? *ldisc : -1);
}

int main(void) {
  int master = -1, slave = -1;
  int r = openpty(&master, &slave, NULL, NULL, NULL);
  REC("openpty", "r=%d errno=%d", r, r ? errno : 0);
  if (r) return 1;

  int ldisc = -1;
  call("master getd", master, TIOCGETD, &ldisc);
  ldisc = -1;
  call("slave getd", slave, TIOCGETD, &ldisc);
  ldisc = TTYDISC;
  call("master setd ttydisc", master, TIOCSETD, &ldisc);
  ldisc = -1;
  call("master getd after setd", master, TIOCGETD, &ldisc);
  call("master getd null", master, TIOCGETD, NULL);
  ldisc = TTYDISC;
  call("master setd null", master, TIOCSETD, NULL);

  // A descriptor that is not a terminal answers ENOTTY.
  int pipefd[2];
  if (pipe(pipefd)) return 1;
  ldisc = -1;
  call("pipe getd", pipefd[0], TIOCGETD, &ldisc);
  ldisc = TTYDISC;
  call("pipe setd", pipefd[0], TIOCSETD, &ldisc);

  close(pipefd[0]);
  close(pipefd[1]);
  close(slave);
  close(master);
  ABI_END();
  return 0;
}
