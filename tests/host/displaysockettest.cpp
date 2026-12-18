// SPDX-License-Identifier: GPL-3.0-or-later
// Local, isolated display link: a parent panel and a child host. No Android window.
#include "../../gpu/host/display_socket.hpp"
#include "../../kernel/display_link.h"

#include <cassert>
#include <cstdio>
#include <sys/eventfd.h>
#include <sys/resource.h>
#include <sys/wait.h>

using display_socket::connect_parent;
using display_socket::direct_parent;

static int listen_at(const char* name) {
  int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  assert(fd >= 0);
  sockaddr_un sa = {};
  sa.sun_family = AF_UNIX;
  memcpy(sa.sun_path + 1, name, strlen(name));
  assert(bind(fd, reinterpret_cast<sockaddr*>(&sa), offsetof(sockaddr_un, sun_path) + 1 + strlen(name)) == 0);
  assert(listen(fd, 1) == 0);
  return fd;
}

static void transfer(int fd, DisplayPacket packet, int fence) {
  iovec data = {&packet, sizeof packet};
  alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))] = {};
  msghdr msg = {};
  msg.msg_iov = &data;
  msg.msg_iovlen = 1;
  msg.msg_control = control;
  msg.msg_controllen = sizeof control;
  auto* c = CMSG_FIRSTHDR(&msg);
  c->cmsg_level = SOL_SOCKET;
  c->cmsg_type = SCM_RIGHTS;
  c->cmsg_len = CMSG_LEN(sizeof(int));
  memcpy(CMSG_DATA(c), &fence, sizeof fence);
  assert(sendmsg(fd, &msg, MSG_NOSIGNAL) == sizeof packet);
}

static int receive(int fd, DisplayPacket expected) {
  DisplayPacket packet = {};
  iovec data = {&packet, sizeof packet};
  alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))] = {};
  msghdr msg = {};
  msg.msg_iov = &data;
  msg.msg_iovlen = 1;
  msg.msg_control = control;
  msg.msg_controllen = sizeof control;
  assert(recvmsg(fd, &msg, MSG_CMSG_CLOEXEC) == sizeof packet);
  assert(!memcmp(&packet, &expected, sizeof packet) && !(msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC)));
  auto* c = CMSG_FIRSTHDR(&msg);
  assert(c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS && c->cmsg_len == CMSG_LEN(sizeof(int)));
  assert(!CMSG_NXTHDR(&msg, c));
  int fence;
  memcpy(&fence, CMSG_DATA(c), sizeof fence);
  return fence;
}

int main() {
  alarm(10);
  const char* relay = "/app/libidroidrelay.so";
  assert(!direct_parent(nullptr, relay) && !direct_parent("0", relay));
  assert(!direct_parent("01", relay) && !direct_parent("1", "libidroidrelay.so"));
  assert(!direct_parent("1", "run-as package relay") && !direct_parent("1", "/bin/sh /libidroidrelay.so"));
  char name[80];
  snprintf(name, sizeof name, "display-test-%d", getpid());
  const int server = listen_at(name);
  const pid_t pid = fork();
  assert(pid >= 0);
  if (!pid) {
    close(server);
    const pid_t owner = direct_parent("1", relay);
    assert(owner == getppid());
    // Disabling the opt-in must still select the relay with a matching listener.
    const auto disabled = connect_parent(direct_parent("0", relay), name);
    assert(disabled.fd == -1 && !disabled.retry);
    const auto retired = connect_parent(getpid(), name);
    assert(retired.fd == -1 && !retired.retry);  // Original parent gone: legacy relay.

    // Resource pressure during setup must not select a different transport.
    // Limit just this child, restoring the soft limit before testing recovery.
    struct rlimit saved;
    assert(getrlimit(RLIMIT_NOFILE, &saved) == 0);
    const struct rlimit limited = {0, saved.rlim_max};
    assert(setrlimit(RLIMIT_NOFILE, &limited) == 0);
    const auto unavailable = connect_parent(owner, name);
    assert(setrlimit(RLIMIT_NOFILE, &saved) == 0);
    assert(unavailable.fd == -1 && unavailable.retry);
    char too_long[sizeof(sockaddr_un::sun_path) + 1];
    memset(too_long, 'x', sizeof too_long - 1);
    too_long[sizeof too_long - 1] = 0;
    assert(connect_parent(owner, too_long).retry);

    // A different process with the right UID must get neither frames nor a relay fallback.
    char other[80];
    snprintf(other, sizeof other, "display-other-%d", getpid());
    assert(connect_parent(owner, other).retry);  // No listener yet.
    const int sibling = listen_at(other);
    const auto wrong = connect_parent(owner, other);
    assert(wrong.fd == -1 && wrong.retry);
    int rejected = accept(sibling, nullptr, nullptr);
    char b;
    assert(rejected >= 0 && recv(rejected, &b, 1, 0) == 0);
    close(rejected);
    close(sibling);

    for (unsigned i = 1; i <= 2; ++i) {
      auto link = connect_parent(owner, name);
      assert(link.fd >= 0 && !link.retry && (fcntl(link.fd, F_GETFD) & FD_CLOEXEC));
      assert(!(fcntl(link.fd, F_GETFL) & O_NONBLOCK));
      int fence = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
      assert(fence >= 0);
      transfer(link.fd, {kDisplayFrame, 1, 2, i, kDisplayAcquireFence | kDisplayReleaseFences}, fence);
      close(fence);
      int released = receive(link.fd, {kDisplayReleased, i, kDisplayReleaseFence, 0, 0});
      assert(eventfd_write(released, i) == 0);
      close(released);
      assert(recv(link.fd, &b, 1, 0) == 0);
      close(link.fd);
    }
    const auto rollback = connect_parent(direct_parent(nullptr, relay), name);
    assert(rollback.fd == -1 && !rollback.retry);
    _exit(0);
  }
  for (unsigned i = 1; i <= 2; ++i) {
    int fd = accept(server, nullptr, nullptr);
    assert(fd >= 0);
    int acquired = receive(fd, {kDisplayFrame, 1, 2, i, kDisplayAcquireFence | kDisplayReleaseFences});
    eventfd_t value;
    assert(eventfd_read(acquired, &value) < 0 && errno == EAGAIN);
    close(acquired);
    int release = eventfd(0, EFD_CLOEXEC);
    transfer(fd, {kDisplayReleased, i, kDisplayReleaseFence, 0, 0}, release);
    assert(eventfd_read(release, &value) == 0 && value == i);
    close(release);
    close(fd);
  }
  close(server);
  int status = 0;
  assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
  puts("display socket: ok");
}
