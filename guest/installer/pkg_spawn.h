// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef IDROID_PKG_SPAWN_H
#define IDROID_PKG_SPAWN_H

#include <fcntl.h>
#include <unistd.h>

#ifdef __cplusplus
extern "C" {
#endif

// Relocates *fd above minFd (with FD_CLOEXEC) so posix_spawn_file_actions_adddup2 and
// posix_spawn_file_actions_addclose on parent pipe endpoints never collide with or close
// forwarded child descriptors (STDIN=0, STDOUT=1, STDERR=2, APT::Status-Fd=5, APT::Keep-Fds=6).
static inline int pkgRelocateFdAbove(int* fd, int minFd) {
  if (!fd || *fd < 0 || *fd > minFd) return 0;
  int moved = fcntl(*fd, F_DUPFD_CLOEXEC, minFd + 1);
  if (moved < 0) return -1;
  close(*fd);
  *fd = moved;
  return 0;
}

static inline int pkgRelocatePipeAbove(int p[2], int minFd) {
  if (!p) return 0;
  if (pkgRelocateFdAbove(&p[0], minFd) != 0) return -1;
  if (pkgRelocateFdAbove(&p[1], minFd) != 0) return -1;
  return 0;
}

#ifdef __cplusplus
}
#endif

#endif  // IDROID_PKG_SPAWN_H
