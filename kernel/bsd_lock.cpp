// SPDX-License-Identifier: GPL-3.0-or-later

// fcntl's advisory record locks. Darwin and the host have the same lock model - a
// lock belongs to the process for the plain commands and to the open file description
// for the F_OFD_* ones - so each command is the host's fcntl with Darwin's struct
// flock converted. Only the owner pid a query reports is the guest's to say.
#include "bsd_lock.h"

#include <fcntl.h>
#include <time.h>

#include <cerrno>
#include <cstring>

#include "darwin.h"
#include "proc.h"
#include "threads.h"
#include "vm.h"

namespace idroid::trap {

namespace d = idroid::darwin;

namespace {

template <typename T>
T* gp(uint64_t addr) { return reinterpret_cast<T*>(addr); }

}  // namespace

Sys do_fcntl_lock(int fd, int cmd, uint64_t arg) {
  // Darwin's struct flock: start, len, pid, type (1 read, 2 unlock, 3 write), whence.
  struct DFlock { int64_t start, len; int32_t pid; int16_t type, whence; } df;
  if (!vm::range_in_guest(arg, sizeof df)) return Sys::fail(d::EFAULT_);
  memcpy(&df, gp<uint8_t>(arg), sizeof df);
  struct flock64 lf {};
  // An unknown type must never become an unlock. XNU also accepts
  // F_UNLCK in a query, where only a conflicting writer is reported.
  switch (df.type) {
    case 1: lf.l_type = F_RDLCK; break;
    case 2: lf.l_type = (cmd == 7 || cmd == 92) ? F_RDLCK : F_UNLCK; break;
    case 3: lf.l_type = F_WRLCK; break;
    default:
      if (fcntl(fd, F_GETFD) < 0) return Sys::fail(d::err(errno));
      return Sys::fail(d::EINVAL_);
  }
  lf.l_whence = df.whence;
  lf.l_start = df.start;
  lf.l_len = df.len;
  lf.l_pid = 0;
  int lcmd = cmd == 7 ? F_GETLK64 : cmd == 8 ? F_SETLK64 : cmd == 9 ? F_SETLKW64
           : cmd == 90 ? F_OFD_SETLK : cmd == 91 ? F_OFD_SETLKW : F_OFD_GETLK;
  if (cmd == 10 || cmd == 93) {
    // struct flocktimeout: the flock, then a timespec. Linux has no timed lock wait:
    // cap each sleep at 5 ms and count actual elapsed time since the first conflict.
    struct { int64_t sec, nsec; } to;
    if (!vm::range_in_guest(arg + sizeof df, sizeof to)) return Sys::fail(d::EFAULT_);
    memcpy(&to, gp<uint8_t>(arg + sizeof df), sizeof to);
    // Widen before scaling the guest's 64-bit seconds; keep sub-ms timeouts intact.
    const auto timeout_ns = static_cast<__int128>(to.sec) * 1000000000 + to.nsec;
    int64_t start_ns = -1;
    lcmd = cmd == 10 ? F_SETLK64 : F_OFD_SETLK;
    for (;;) {
      if (fcntl(fd, lcmd, &lf) == 0) return Sys::ok();
      if (errno != EAGAIN && errno != EACCES) return Sys::fail(d::err(errno));
      timespec now;
      clock_gettime(CLOCK_MONOTONIC, &now);
      const int64_t ns = now.tv_sec * 1000000000LL + now.tv_nsec;
      if (start_ns < 0) start_ns = ns;
      const auto left = timeout_ns - (ns - start_ns);
      if (left <= 0) return Sys::fail(d::ETIMEDOUT_);
      constexpr long kPollNs = 5000000;
      const timespec delay{0, left < kPollNs ? static_cast<long>(left) : kPollNs};
      int nr;
      {
        threads::BlockingGuard bg;
        nr = nanosleep(&delay, nullptr);
      }
      if (nr < 0 && errno != EINTR) return Sys::fail(d::err(errno));
    }
  }
  {
    threads::BlockingGuard bg(lcmd == F_SETLKW64 || lcmd == F_OFD_SETLKW);
    if (fcntl(fd, lcmd, &lf) != 0) return Sys::fail(d::err(errno));
  }
  if (cmd == 7 || cmd == 92) {
    df.type = lf.l_type == F_RDLCK ? 1 : lf.l_type == F_WRLCK ? 3 : 2;
    df.whence = lf.l_whence;
    df.start = lf.l_start;
    df.len = lf.l_len;
    // XNU reports the owner process's pid, and -1 for a lock it cannot name one for
    // (an OFD or flock lock). The host's pid is not the guest's.
    df.pid = lf.l_pid > 0 ? proc::guest_pid_of(lf.l_pid) : lf.l_pid;
    memcpy(gp<uint8_t>(arg), &df, sizeof df);
  }
  return Sys::ok();
}

}  // namespace idroid::trap
