// SPDX-License-Identifier: GPL-3.0-or-later

// Datagrams on a privileged loopback port, as iOS's resolver at 127.0.0.1:53 has them
// (mDNSResponder's queries, #210): the port binds, both ends see 127.0.0.1 addresses, an
// answer wakes a kqueue registered before the first query, and a new server takes the port
// once the last one is gone. A client may ask before the server is there and again on the
// same socket, be bound already, have a receive time limit, read its answer through a
// duplicate of the socket (made before or after its query), or stay connected across its
// server's restart; a loopback port of the host's own stays the host's. Every wait is bounded.
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/event.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <signal.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

static struct sockaddr_in loopback(int port) {
  struct sockaddr_in a = {.sin_len = sizeof a, .sin_family = AF_INET, .sin_port = htons(port),
                          .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  return a;
}

static int server(int port) {
  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  struct sockaddr_in addr = loopback(port);
  if (fd < 0 || bind(fd, (struct sockaddr*)&addr, sizeof addr) != 0) {
    printf("bind 127.0.0.1:%d: errno %d\n", port, errno);
    if (fd >= 0) close(fd);
    return -1;
  }
  return fd;
}

static int is_loopback(const struct sockaddr_in* a, socklen_t len, int port) {
  return len == sizeof *a && a->sin_len == sizeof *a && a->sin_family == AF_INET &&
         a->sin_addr.s_addr == htonl(INADDR_LOOPBACK) && (port < 0 ? a->sin_port != 0 : a->sin_port == htons(port));
}

static int ready(int fd) {
  struct pollfd p = {.fd = fd, .events = POLLIN};
  return poll(&p, 1, 3000) == 1;
}

static int send_to(int fd, const char* what, int port) {
  struct sockaddr_in to = loopback(port);
  ssize_t n = sendto(fd, what, strlen(what), 0, (struct sockaddr*)&to, sizeof to);
  if (n == (ssize_t)strlen(what)) return 1;
  printf("sendto 127.0.0.1:%d: %zd errno %d\n", port, n, errno);
  return 0;
}

// The server takes a query from a client whose own name it learns; 0 where it does not.
static int take(int srv, int cl, const char* what, struct sockaddr_in* from, socklen_t* from_len) {
  char buf[16] = {0};
  *from_len = sizeof *from;
  if (!ready(srv)) {
    printf("server: no query\n");
    return 0;
  }
  ssize_t n = recvfrom(srv, buf, sizeof buf, 0, (struct sockaddr*)from, from_len);
  if (n != (ssize_t)strlen(what) || memcmp(buf, what, n) || !is_loopback(from, *from_len, -1)) {
    printf("server: recvfrom %zd, from family %u port %u\n", n, from->sin_family, ntohs(from->sin_port));
    return 0;
  }
  struct sockaddr_in self;
  socklen_t self_len = sizeof self;
  if (getsockname(cl, (struct sockaddr*)&self, &self_len) != 0 || !is_loopback(&self, self_len, ntohs(from->sin_port))) {
    printf("client: getsockname is not the server's sender\n");
    return 0;
  }
  return 1;
}

// The client reads the server's answer from port `port`.
static int answer(int cl, int with_msg, int port) {
  char buf[16] = {0};
  struct sockaddr_in peer = {0};
  socklen_t peer_len = sizeof peer;
  ssize_t n = -1;
  if (!ready(cl)) {
    printf("client: no answer\n");
    return 0;
  }
  if (with_msg) {
    struct iovec iov = {buf, sizeof buf};
    struct msghdr msg = {.msg_name = &peer, .msg_namelen = sizeof peer, .msg_iov = &iov, .msg_iovlen = 1};
    n = recvmsg(cl, &msg, 0);
    peer_len = msg.msg_namelen;
  } else {
    n = recvfrom(cl, buf, sizeof buf, 0, (struct sockaddr*)&peer, &peer_len);
  }
  if (n != 6 || memcmp(buf, "answer", 6) || !is_loopback(&peer, peer_len, port)) {
    printf("client: %s %zd, from family %u port %u\n", with_msg ? "recvmsg" : "recvfrom", n,
           peer.sin_family, ntohs(peer.sin_port));
    return 0;
  }
  return 1;
}

static int reply(int srv, const struct sockaddr_in* to, socklen_t to_len) {
  if (sendto(srv, "answer", 6, 0, (const struct sockaddr*)to, to_len) == 6) return 1;
  printf("server: sendto errno %d\n", errno);
  return 0;
}

// One query and its answer between a new client and the server, the answer waking a kqueue.
static int exchange(int srv, int with_msg, int flags) {
  int ok = 0;
  int cl = socket(AF_INET, SOCK_DGRAM, 0);
  int kq = kqueue();
  struct kevent64_s ev = {.ident = (uint64_t)cl, .filter = EVFILT_READ, .flags = EV_ADD | flags};
  struct timespec none = {0, 0}, wait = {3, 0};
  struct sockaddr_in from;
  socklen_t from_len;
  if (cl < 0 || kq < 0 || kevent64(kq, &ev, 1, 0, 0, 0, &none) != 0) {
    printf("client: setup errno %d\n", errno);
  } else if (send_to(cl, "query", 53) && take(srv, cl, "query", &from, &from_len) && reply(srv, &from, from_len)) {
    if (kevent64(kq, 0, 0, &ev, 1, 0, &wait) != 1 || ev.ident != (uint64_t)cl ||
        ev.filter != EVFILT_READ || (ev.flags & EV_ERROR))
      printf("client: no read event for the answer\n");
    else
      ok = answer(cl, with_msg, 53);
  }
  if (kq >= 0) close(kq);
  if (cl >= 0) close(cl);
  return !ok;
}

// A client asks a port with no server yet (the datagram is lost, as UDP's), then again on
// the same socket once the server is there.
static int early_client(void) {
  int ok = 0, srv = -1;
  int cl = socket(AF_INET, SOCK_DGRAM, 0);
  struct sockaddr_in from;
  socklen_t from_len;
  if (cl >= 0 && send_to(cl, "early", 853) && (srv = server(853)) >= 0) {
    struct pollfd p = {.fd = srv, .events = POLLIN};
    if (poll(&p, 1, 0) != 0) printf("server: a query from before it was there\n");
    else ok = send_to(cl, "again", 853) && take(srv, cl, "again", &from, &from_len) &&
              reply(srv, &from, from_len) && answer(cl, 0, 853);
  }
  if (srv >= 0) close(srv);
  if (cl >= 0) close(cl);
  if (!ok) printf("a client before its server: failed\n");
  return !ok;
}

// A client bound to a port of its own before it asks.
static int bound_client(int srv) {
  int ok = 0;
  int cl = socket(AF_INET, SOCK_DGRAM, 0);
  struct sockaddr_in any = loopback(0), from;
  socklen_t from_len;
  if (cl >= 0 && bind(cl, (struct sockaddr*)&any, sizeof any) == 0)
    ok = send_to(cl, "bound", 53) && take(srv, cl, "bound", &from, &from_len) && reply(srv, &from, from_len) &&
         answer(cl, 1, 53);
  if (cl >= 0) close(cl);
  if (!ok) printf("a bound client: failed\n");
  return !ok;
}

// A client's receive time limit, set before its query, ends a wait for an answer that does
// not come. The wait runs in a child the test ends after 5 seconds, should the limit be gone.
static int time_limit(int srv) {
  int ok = 0;
  int cl = socket(AF_INET, SOCK_DGRAM, 0);
  struct timeval limit = {0, 300000};
  struct sockaddr_in from;
  socklen_t from_len;
  if (cl >= 0 && setsockopt(cl, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit) == 0 &&
      send_to(cl, "silent", 53) && take(srv, cl, "silent", &from, &from_len)) {
    struct timeval got = {0};
    socklen_t got_len = sizeof got;
    int fds[2];
    pid_t child;
    if (getsockopt(cl, SOL_SOCKET, SO_RCVTIMEO, &got, &got_len) != 0 || got.tv_sec != 0 || got.tv_usec < 300000 || got.tv_usec >= 310000) {
      printf("client: SO_RCVTIMEO reads %ld.%06d\n", (long)got.tv_sec, (int)got.tv_usec);
    } else if (pipe(fds) != 0 || (child = fork()) < 0) {
      printf("client: no child: errno %d\n", errno);
    } else if (child == 0) {
      // A signal may end the wait before the limit does (EINTR), as on any timed socket.
      char buf[8];
      ssize_t n = recv(cl, buf, sizeof buf, 0);
      char result = n < 0 && (errno == EAGAIN || errno == EINTR) ? 'y' : 'n';
      write(fds[1], &result, 1);
      _exit(0);
    } else {
      close(fds[1]);
      struct pollfd p = {.fd = fds[0], .events = POLLIN};
      char result = 0;
      if (poll(&p, 1, 5000) != 1 || read(fds[0], &result, 1) != 1) {
        printf("client: recv still waiting after 5 s\n");
        kill(child, SIGKILL);
      }
      waitpid(child, NULL, 0);
      close(fds[0]);
      ok = result == 'y';
      if (result == 'n') printf("client: recv did not end with EAGAIN\n");
    }
  }
  if (cl >= 0) close(cl);
  if (!ok) printf("a receive time limit: failed\n");
  return !ok;
}

// A client hands its socket to a duplicate and closes the first descriptor before the answer.
static int duplicate(int srv) {
  int ok = 0, dup_fd = -1;
  int cl = socket(AF_INET, SOCK_DGRAM, 0);
  struct sockaddr_in from;
  socklen_t from_len;
  if (cl >= 0 && send_to(cl, "dup", 53) && take(srv, cl, "dup", &from, &from_len) && (dup_fd = dup(cl)) >= 0) {
    close(cl);
    cl = -1;
    ok = reply(srv, &from, from_len) && answer(dup_fd, 0, 53);
  }
  if (cl >= 0) close(cl);
  if (dup_fd >= 0) close(dup_fd);
  if (!ok) printf("an answer through a duplicate: failed\n");
  return !ok;
}

// A client duplicates its socket before its first query and reads the answer through the
// other descriptor.
static int alias(int srv) {
  int ok = 0, other = -1;
  int cl = socket(AF_INET, SOCK_DGRAM, 0);
  struct sockaddr_in any = loopback(0), from;
  socklen_t from_len;
  if (cl >= 0 && bind(cl, (struct sockaddr*)&any, sizeof any) == 0 && (other = dup(cl)) >= 0 &&
      fcntl(other, F_SETFD, FD_CLOEXEC) == 0 && fcntl(cl, F_SETFL, O_NONBLOCK) == 0)
    ok = send_to(cl, "alias", 53) && fcntl(other, F_GETFD) == FD_CLOEXEC && fcntl(cl, F_GETFD) == 0 &&
         (fcntl(other, F_GETFL) & O_NONBLOCK) && take(srv, other, "alias", &from, &from_len) && reply(srv, &from, from_len) &&
         answer(other, 0, 53);
  if (cl >= 0) close(cl);
  if (other >= 0) close(other);
  if (!ok) printf("an answer through an earlier duplicate: failed\n");
  return !ok;
}

// A connected client keeps sending to its port across its server's restart (send, then write).
static int connected(void) {
  int ok = 0, srv = server(854);
  int cl = socket(AF_INET, SOCK_DGRAM, 0);
  struct sockaddr_in to = loopback(854), from;
  socklen_t from_len;
  if (srv >= 0 && cl >= 0 && connect(cl, (struct sockaddr*)&to, sizeof to) == 0 && send(cl, "c1", 2, 0) == 2 &&
      take(srv, cl, "c1", &from, &from_len) && reply(srv, &from, from_len) && answer(cl, 0, 854)) {
    // Short-lived clients must not evict the first client's destination.
    for (int i = 0; i < 40; ++i) {
      int other = socket(AF_INET, SOCK_DGRAM, 0);
      if (other < 0 || connect(other, (struct sockaddr*)&to, sizeof to)) return 1;
      close(other);
    }
    close(srv);
    if ((srv = server(854)) >= 0) {
      ssize_t n = write(cl, "c2", 2);
      if (n != 2) printf("client: write after the restart: %zd errno %d\n", n, errno);
      else ok = take(srv, cl, "c2", &from, &from_len) && reply(srv, &from, from_len) && answer(cl, 1, 854);
    }
  }
  if (srv >= 0) close(srv);
  if (cl >= 0) close(cl);
  if (!ok) printf("a connected client across a restart: failed\n");
  return !ok;
}

// A loopback port above 1023 is the host's: a datagram to it reaches the socket bound there.
static int host_port(void) {
  int ok = 0;
  int srv = socket(AF_INET, SOCK_DGRAM, 0), cl = socket(AF_INET, SOCK_DGRAM, 0);
  struct sockaddr_in addr = loopback(0), from;
  socklen_t len = sizeof addr, from_len;
  if (srv >= 0 && cl >= 0 && bind(srv, (struct sockaddr*)&addr, sizeof addr) == 0 &&
      getsockname(srv, (struct sockaddr*)&addr, &len) == 0 && ntohs(addr.sin_port) >= 1024 &&
      send_to(cl, "host", ntohs(addr.sin_port)) && ready(srv)) {
    // The client is the host's too: bound to the wildcard address, not named 127.0.0.1.
    char buf[8] = {0};
    from_len = sizeof from;
    ok = recvfrom(srv, buf, sizeof buf, 0, (struct sockaddr*)&from, &from_len) == 4 && !memcmp(buf, "host", 4) &&
         is_loopback(&from, from_len, -1);
  }
  if (srv >= 0) close(srv);
  if (cl >= 0) close(cl);
  if (!ok) printf("a host loopback port: failed\n");
  return !ok;
}

int main(void) {
  int bad = 0;
  int srv = server(53);
  if (srv < 0) {
    puts("FAILED");
    return 1;
  }
  struct sockaddr_in name;
  socklen_t name_len = sizeof name;
  if (getsockname(srv, (struct sockaddr*)&name, &name_len) != 0 || !is_loopback(&name, name_len, 53)) {
    printf("server: getsockname is not 127.0.0.1:53\n");
    bad = 1;
  }
  // A shared memory object must not open or unlink the private UDP listener.
  int object = shm_open("udp53", O_RDWR | O_CREAT | O_EXCL, 0600);
  if (object < 0 || shm_unlink("udp53") != 0) {
    printf("server: independent shared memory name: errno %d\n", errno);
    bad = 1;
  }
  if (object >= 0) close(object);
  bad |= exchange(srv, 0, 0);
  bad |= exchange(srv, 1, 0);
  bad |= exchange(srv, 0, EV_CLEAR);
  bad |= bound_client(srv);
  bad |= time_limit(srv);
  bad |= duplicate(srv);
  bad |= alias(srv);
  close(srv);
  bad |= connected();
  bad |= early_client();
  bad |= host_port();
  // The port is free again once its server has closed it.
  srv = server(53);
  if (srv < 0) bad = 1;
  else {
    bad |= exchange(srv, 0, 0);
    close(srv);
  }
  printf("loopback datagrams on a privileged port: %s\n", bad ? "failed" : "ok");
  puts(bad ? "FAILED" : "done");
  return bad;
}
