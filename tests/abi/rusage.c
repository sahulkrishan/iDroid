// SPDX-License-Identifier: GPL-3.0-or-later

// getrusage and wait4's rusage count what a process and its waited-for children used: the
// shell's `time` prints them. Only relations are recorded (CPU time spent shows, the
// maximum resident size is in bytes), not values. A process that has had no child has no
// children's usage, whatever the kernel ran for it (an O_EXLOCK open under ikernel runs a
// helper process of its own).
#include "abi.h"
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <time.h>

// 200 ms of this thread's CPU time (not of the clock: a test descheduled meanwhile still
// spends it), bounded by an iteration count (tests/abi/thread_selfusage.c).
static void burn(void) {
  uint64_t start = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID), now = start;
  volatile uint64_t sink = 0;
  for (uint64_t i = 0; i < 4000000000ull && now - start < 200000000ull; i++) {
    sink += i * 7;
    if ((i & 0x3FFF) == 0) now = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
  }
}

static double secs(struct timeval tv) { return tv.tv_sec + tv.tv_usec / 1e6; }

int main(void) {
  struct rusage ru;

  // No child yet, after a locked open.
  char path[] = "/tmp/abi-rusage-XXXXXX";
  int fd = mkstemp(path);
  int locked = fd >= 0 ? open(path, O_RDONLY | O_EXLOCK | O_NONBLOCK) : -1;
  REC("locked open", "%d", locked >= 0);
  if (locked >= 0) close(locked);
  if (fd >= 0) { close(fd); unlink(path); }
  int r = getrusage(RUSAGE_CHILDREN, &ru);
  REC("children before any child", "%d", r);
  REC("children before any child, nothing used", "%d",
      ru.ru_utime.tv_sec == 0 && ru.ru_utime.tv_usec == 0 && ru.ru_stime.tv_sec == 0 && ru.ru_stime.tv_usec == 0 &&
          ru.ru_maxrss == 0);

  burn();
  REC("self", "%d", getrusage(RUSAGE_SELF, &ru));
  REC("self user time shows", "%d", secs(ru.ru_utime) >= 0.1);
  REC("self usec in range", "%d", ru.ru_utime.tv_usec >= 0 && ru.ru_utime.tv_usec < 1000000);
  REC("self maxrss in bytes", "%d", ru.ru_maxrss > (1 << 20) && ru.ru_maxrss < (1ll << 40));

  pid_t pid = fork();
  if (pid == 0) {
    burn();
    _exit(0);
  }
  struct rusage child;
  int st;
  REC("wait4", "%d", wait4(pid, &st, 0, &child) == pid);
  REC("wait4 child user time shows", "%d", secs(child.ru_utime) >= 0.1);
  REC("children", "%d", getrusage(RUSAGE_CHILDREN, &ru));
  REC("children user time shows", "%d", secs(ru.ru_utime) >= 0.1);

  // A child waited for without asking for its usage counts all the same.
  struct rusage before = ru;
  pid = fork();
  if (pid == 0) {
    burn();
    _exit(0);
  }
  REC("waitpid", "%d", waitpid(pid, &st, 0) == pid);
  getrusage(RUSAGE_CHILDREN, &ru);
  REC("children after waitpid grew", "%d", secs(ru.ru_utime) >= secs(before.ru_utime) + 0.1);

  errno = 0;
  r = getrusage(5, &ru);
  int e = errno;
  REC("bad who", "%d errno %d", r, e);
  ABI_END();
  return 0;
}
