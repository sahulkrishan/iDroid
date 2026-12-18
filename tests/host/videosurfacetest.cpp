// SPDX-License-Identifier: GPL-3.0-or-later

// Interrupt a real SCM_RIGHTS handoff while a simulated decoder owns
// the buffer. The next pool user overwrites both planes on return.
#include "../../kernel/video_surface.h"
#include "../../kernel/fileport.h"
#include "../../kernel/trap.h"

#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#include <atomic>
#include <cassert>
#include <cstdio>
#include <thread>

using namespace idroid::avc;

enum class End { Normal, BeforeClaim, BetweenPlanes, Timeout, Fork };

static void transfer(End end) {
  int link[2];
  assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, link));
  int ram = static_cast<int>(syscall(SYS_memfd_create, "test", 1));
  assert(ram >= 0 && !ftruncate(ram, 16));
  std::atomic<bool> reused{false};
  if (end == End::Timeout) {
    timeval timeout{0, 100000};
    assert(!setsockopt(link[0], SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout));
  }
  std::thread guest([&] {
    auto result = write_surface(link[0], ram, 4, 8);
    assert(result == (end == End::Normal ? Transfer::Complete : Transfer::Failed));
    assert(pwrite(ram, "new", 3, 4) == 3 && pwrite(ram, "new", 3, 12) == 3);
    reused = true;
  });

  // Fork after sendmsg but before recvmsg, so only the guest's pipe ends
  // exist in our fd table. Keep the child alive until the transfer returns.
  int gate[2];
  pid_t child = -1;
  if (end == End::Fork) {
    pollfd ready{link[1], POLLIN, 0};
    assert(poll(&ready, 1, 3000) == 1);
    assert(!pipe(gate));
    idroid::trap::open_before_fork();
    child = fork();
    idroid::trap::open_after_fork(child == 0);
    assert(child >= 0);
    if (!child) {
      close(gate[1]);
      char byte;
      _exit(read(gate[0], &byte, 1) == 0 ? 0 : 1);
    }
    close(gate[0]);
  }

  uint8_t bytes[9];
  iovec io{bytes, sizeof bytes};
  int fds[2];
  alignas(cmsghdr) char control[CMSG_SPACE(sizeof fds)]{};
  msghdr msg{};
  msg.msg_iov = &io;
  msg.msg_iovlen = 1;
  msg.msg_control = control;
  msg.msg_controllen = sizeof control;
  assert(recvmsg(link[1], &msg, MSG_WAITALL) == sizeof bytes);
  auto hdr = CMSG_FIRSTHDR(&msg);
  assert(hdr && hdr->cmsg_type == SCM_RIGHTS && hdr->cmsg_len == CMSG_LEN(sizeof fds));
  memcpy(fds, CMSG_DATA(hdr), sizeof fds);
  assert(bytes[0] == 1 && bytes[4] == 4 && bytes[8] == 8);
  uint8_t token;
  if (end == End::BeforeClaim) {
    shutdown(link[0], SHUT_RDWR);
    guest.join();
    assert(read(fds[0], &token, 1) == 0);
  } else {
    assert(read(fds[0], &token, 1) == 1 && token == 1);
    assert(pwrite(fds[1], "old", 3, 4) == 3);
    if (end == End::BetweenPlanes || end == End::Fork) shutdown(link[0], SHUT_RDWR);
    if (end != End::Normal) {
      usleep(end == End::Timeout ? 200000 : 30000);
      assert(!reused);
    }
    assert(pwrite(fds[1], "old", 3, 12) == 3);
  }
  close(fds[0]);
  close(fds[1]);
  if (child > 0) {
    for (int i = 0; !reused && i < 200; ++i) usleep(10000);
    int status;
    bool completed = reused && waitpid(child, &status, WNOHANG) == 0;
    close(gate[1]);
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(completed);
  }
  if (end == End::Normal) {
    uint32_t ack = __builtin_bswap32(1u);
    assert(write(link[1], &ack, sizeof ack) == sizeof ack);
  }
  if (guest.joinable()) guest.join();
  char plane[3];
  for (int pos : {4, 12}) assert(pread(ram, plane, 3, pos) == 3 && !memcmp(plane, "new", 3));
  close(ram);
  close(link[0]);
  close(link[1]);
}

int main() {
  rlimit files;
  assert(!getrlimit(RLIMIT_NOFILE, &files));
  if (files.rlim_cur < idroid::fileport::kPrivate + 2) {
    files.rlim_cur = idroid::fileport::kPrivate + 2;
    assert(!setrlimit(RLIMIT_NOFILE, &files));
  }
  for (End end : {End::Normal, End::BeforeClaim, End::BetweenPlanes, End::Timeout, End::Fork}) transfer(end);
  puts("ok video surface cancellation");
}
