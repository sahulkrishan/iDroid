// SPDX-License-Identifier: GPL-3.0-or-later

// Loopback needs no external network. Pass a port to also fetch a local HTTP test page.
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <mach/mach.h>
#include <sys/fileport.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

enum { ip_out_if = 0x25e0 };  // Darwin private IP_OUT_IF

// Darwin arm64 layouts and constants from net/if_mib.h, net/route.h and sys/sockio.h.
// The iOS SDK omits the routing headers. No external connection is required.
static int interfaces(void) {
  struct ifaddrs* list;
  if (getifaddrs(&list)) { perror("getifaddrs"); return 1; }
  int loop = 0, link = 0, bad = 0;
  uint32_t ip = 0, mask = 0;
  for (struct ifaddrs* i = list; i; i = i->ifa_next) {
    if (!i->ifa_addr) continue;
    if (!strcmp(i->ifa_name, "lo0") && i->ifa_addr->sa_family == AF_INET)
      loop = ((struct sockaddr_in*)i->ifa_addr)->sin_addr.s_addr == htonl(INADDR_LOOPBACK) &&
             i->ifa_dstaddr && ((struct sockaddr_in*)i->ifa_dstaddr)->sin_addr.s_addr == htonl(INADDR_LOOPBACK);
    if (strcmp(i->ifa_name, "en0")) continue;
    if (i->ifa_addr->sa_family == AF_LINK) link = 1;
    if (i->ifa_addr->sa_family == AF_INET) {
      ip = ((struct sockaddr_in*)i->ifa_addr)->sin_addr.s_addr;
      if (i->ifa_netmask) mask = ((struct sockaddr_in*)i->ifa_netmask)->sin_addr.s_addr;
    }
  }
  freeifaddrs(list);
  unsigned index = if_nametoindex("en0");
  bad |= !link || !loop || index != 4 || if_nametoindex("lo0") != 1;
  printf("interfaces: lo0 %d en0 %u addr %08x mask %08x\n", loop, index, ntohl(ip), ntohl(mask));

  const char* key = "net.link.generic.system.ifcount";
  int mib[6] = {0}, expected[] = {4, 18, 0, 1, 1}, count = 0;
  size_t len = sizeof count, n = 6;
  bad |= sysctlbyname(key, &count, &len, NULL, 0) || count != 4;
  bad |= sysctlnametomib(key, mib, &n) || n != 5 || memcmp(mib, expected, sizeof expected);
  int all[] = {4, 18, 0, 3, 0, 1};
  unsigned char data[360] = {};
  len = 0;
  bad |= sysctl(all, 6, NULL, &len, NULL, 0) || len != sizeof data;
  len = sizeof data;
  bad |= sysctl(all, 6, data, &len, NULL, 0) || len != sizeof data ||
         memcmp(data, "lo0", 4) || memcmp(data + 180, "en0", 4);
  int route[] = {CTL_NET, PF_ROUTE, 0, AF_INET, 2, 2};
  len = sizeof data;
  bad |= sysctl(route, 6, data, &len, NULL, 0) || (len && (len != 140 || data[4] != index));
  if (len == 140) printf("default gateway %u.%u.%u.%u\n", data[112], data[113], data[114], data[115]);

  size_t gateway_len = len;
  route[4] = 1;  // NET_RT_DUMP includes directly attached defaults
  route[5] = 0;
  len = sizeof data;
  bad |= sysctl(route, 6, data, &len, NULL, 0) || (len && data[4] != index);
  if (gateway_len) {
    bad |= len != 140 || !(data[8] & 2) || data[109] != AF_INET;
  } else if (len) {
    bad |= len != 144 || (data[8] & 2) || data[109] != AF_LINK || data[110] != index;
    printf("direct default link %u\n", data[110]);
  }

  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0) return 1;
  struct __attribute__((packed)) { int32_t size; void* buf; } conf = {47, data};
  memset(data, 0xaa, sizeof data);
  bad |= ioctl(fd, 0xc00c6924ul, &conf) || conf.size != 32 || memcmp(data, "lo0", 4) || data[32] != 0xaa;
  conf.size = sizeof data;
  bad |= ioctl(fd, 0xc00c6924ul, &conf) || conf.size != (ip ? 64 : 32);
  if (ip) bad |= memcmp(data + 32, "en0", 4) || memcmp(data + 52, &ip, sizeof ip);
  memset(data, 0, sizeof data);
  memcpy(data, "en0", 3);
  bad |= ioctl(fd, 0xc02c6938ul, data) || data[16] != 0x20;
  if (mask) bad |= ioctl(fd, 0xc0206925ul, data) || memcmp(data + 20, &mask, 4);
  bad |= ioctl(fd, 0xc0206922ul, data) != -1 || errno != EADDRNOTAVAIL;
  bad |= ioctl(fd, 0xc0206950ul, data) || ioctl(fd, 0xc080696eul, data);
  bad |= ioctl(fd, 0xc030694cul, data) || data[16] != (1500 & 255) || data[44] != 64;
  close(fd);
  printf("interface queries: %s\n", bad ? "failed" : "ok");
  return bad;
}

// A route reply follows the socket through dup and fork, including after the
// original descriptor closes. A timeout bounds the test if there is no reply.
static int routing_socket(void) {
  int orig = socket(PF_ROUTE, SOCK_RAW, 0);
  if (orig < 0) { perror("PF_ROUTE"); return 1; }
  // Reuse a closed kqueue's number. Fork must not close the replacement.
  int fd = kqueue();
  if (fd < 0 || close(fd) || dup2(orig, fd) != fd) { close(orig); return 1; }
  close(orig);
  uint8_t query[92] = {92, 0, 5, 4};
  if (write(fd, query, 1) != -1 || errno != EINVAL) { close(fd); return 1; }
  pid_t child = fork();
  if (child < 0) { close(fd); return 1; }
  if (!child) _exit(write(fd, query, sizeof query) == sizeof query ? 0 : 1);
  int status = 0;
  struct pollfd ready = {.fd = fd, .events = POLLIN};
  int bad = waitpid(child, &status, 0) != child || status || poll(&ready, 1, 3000) != 1 ||
            read(fd, query, sizeof query) != sizeof query || !(query[8] & 0x40) ||
            memcmp(query + 16, &child, sizeof child);
  // A full acknowledgement queue must fail instead of silently dropping a reply.
  int i = 0;
  while (i < 8192 && write(fd, query, sizeof query) == sizeof query) ++i;
  bad |= i == 8192 || (errno != EAGAIN && errno != ENOBUFS);
  close(fd);
  printf("routing socket: %s\n", bad ? "failed" : "ok");
  return bad;
}

// so_cinforeq64 in Darwin's sys/socket_private.h.
struct ConnInfo {
  uint32_t cid, flags, index;
  int32_t error;
  void* src;
  uint32_t src_len, pad;
  void* dst;
  uint32_t dst_len, aux_type;
  void* aux;
  uint32_t aux_len, pad2;
};

// A bound TCP port without a listener reliably refuses the connection.
static int refused(void) {
  int server = socket(AF_INET, SOCK_STREAM, 0), fd = socket(AF_INET, SOCK_STREAM, 0);
  struct sockaddr_in addr = {.sin_len = sizeof addr, .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  socklen_t size = sizeof addr;
  struct pollfd ready = {fd, POLLOUT, 0};
  struct ConnInfo info = {};
  int error = 0;
  socklen_t len = sizeof error;
  int bad = server < 0 || fd < 0 || bind(server, (struct sockaddr*)&addr, size) ||
            getsockname(server, (struct sockaddr*)&addr, &size) || fcntl(fd, F_SETFL, O_NONBLOCK) ||
            connect(fd, (struct sockaddr*)&addr, size) != -1 || errno != EINPROGRESS ||
            poll(&ready, 1, 3000) != 1 || ioctl(fd, 0xc0407398ul, &info) != -1 ||
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len) || error != ECONNREFUSED ||
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len) || error;
  if (server >= 0) close(server);
  if (fd >= 0) close(fd);
  printf("pending connection error: %s\n", bad ? "failed" : "ok");
  return bad;
}

static int datagram(struct sockaddr* addr);
static int sockopts_and_close_reuse(void);
static int listener(void);
static int through_dup(int edge);
static int http(int port);
static int multicast_and_pktinfo(void);

int main(int argc, char** argv) {
  struct sockaddr_in v4 = {.sin_len = sizeof v4, .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  struct sockaddr_in6 v6 = {.sin6_len = sizeof v6, .sin6_family = AF_INET6, .sin6_addr = IN6ADDR_LOOPBACK_INIT};
  int bad = datagram((struct sockaddr*)&v4) | datagram((struct sockaddr*)&v6) | sockopts_and_close_reuse() |
            listener() | through_dup(0) | through_dup(1) | interfaces() | routing_socket() | refused() |
            multicast_and_pktinfo();
  if (argc == 2) bad |= http(atoi(argv[1]));
  puts(bad ? "FAILED" : "done");
  return bad;
}

static int multicast_and_pktinfo(void) {
  int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (fd < 0) return 1;

  int on = 1;
  if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on) != 0) { close(fd); return 1; }
  if (setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &on, sizeof on) != 0) { close(fd); return 1; }
  unsigned char ttl = 4, loop = 1;
  if (setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl) != 0) { close(fd); return 1; }
  if (setsockopt(fd, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof loop) != 0) { close(fd); return 1; }

  struct ip_mreq mreq = {};
  mreq.imr_multiaddr.s_addr = inet_addr("239.255.255.250");
  mreq.imr_interface.s_addr = htonl(INADDR_ANY);
  // IP_ADD_MEMBERSHIP requires a non-loopback or multicast-capable host route; accept EADDRNOTAVAIL/ENODEV in sandboxed CI.
  if (setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof mreq) != 0 &&
      errno != EADDRNOTAVAIL && errno != ENODEV && errno != ENETUNREACH) {
    perror("IP_ADD_MEMBERSHIP");
    close(fd);
    return 1;
  }
  close(fd);

  // Verify IP_PKTINFO / IP_RECVIF / IP_RECVTTL round-trip via sendmsg/recvmsg on loopback.
  int rx = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (rx < 0) return 1;
  if (setsockopt(rx, IPPROTO_IP, IP_PKTINFO, &on, sizeof on) != 0 ||
      setsockopt(rx, IPPROTO_IP, IP_RECVIF, &on, sizeof on) != 0 ||
      setsockopt(rx, IPPROTO_IP, IP_RECVTTL, &on, sizeof on) != 0) {
    perror("setsockopt pktinfo/recvif/recvttl");
    close(rx);
    return 1;
  }
  struct sockaddr_in lo = {.sin_len = sizeof lo, .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  socklen_t lolen = sizeof lo;
  if (bind(rx, (struct sockaddr*)&lo, sizeof lo) != 0 ||
      getsockname(rx, (struct sockaddr*)&lo, &lolen) != 0) {
    perror("bind/getsockname loopback");
    close(rx);
    return 1;
  }

  int tx = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (tx < 0) { close(rx); return 1; }
  char payload[4] = {'m', 'd', 'n', 's'};
  struct iovec siov = {payload, sizeof payload};
  char scbuf[CMSG_SPACE(sizeof(struct in_pktinfo))] = {};
  struct msghdr smsg = {.msg_name = &lo, .msg_namelen = sizeof lo, .msg_iov = &siov, .msg_iovlen = 1,
                        .msg_control = scbuf, .msg_controllen = sizeof scbuf};
  struct cmsghdr* sc = CMSG_FIRSTHDR(&smsg);
  sc->cmsg_level = IPPROTO_IP;
  sc->cmsg_type = IP_PKTINFO;
  sc->cmsg_len = CMSG_LEN(sizeof(struct in_pktinfo));
  struct in_pktinfo spi = {.ipi_ifindex = 1, .ipi_spec_dst = {.s_addr = htonl(INADDR_LOOPBACK)}};
  memcpy(CMSG_DATA(sc), &spi, sizeof spi);
  if (sendmsg(tx, &smsg, 0) != sizeof payload) {
    perror("sendmsg IP_PKTINFO");
    close(tx);
    close(rx);
    return 1;
  }

  char rbuf[16] = {};
  char rcbuf[256] = {};
  struct iovec riov = {rbuf, sizeof rbuf};
  struct msghdr rmsg = {.msg_iov = &riov, .msg_iovlen = 1, .msg_control = rcbuf, .msg_controllen = sizeof rcbuf};
  ssize_t rn = recvmsg(rx, &rmsg, 0);
  close(tx);
  close(rx);
  if (rn != sizeof payload || memcmp(rbuf, payload, sizeof payload) != 0) {
    puts("recvmsg payload mismatch");
    return 1;
  }
  int saw_pktinfo = 0, saw_recvif = 0, saw_ttl = 0;
  for (struct cmsghdr* c = CMSG_FIRSTHDR(&rmsg); c; c = CMSG_NXTHDR(&rmsg, c)) {
    if (c->cmsg_level != IPPROTO_IP) continue;
    if (c->cmsg_type == IP_PKTINFO && c->cmsg_len >= CMSG_LEN(sizeof(struct in_pktinfo))) {
      struct in_pktinfo rpi;
      memcpy(&rpi, CMSG_DATA(c), sizeof rpi);
      if (rpi.ipi_ifindex == 1) saw_pktinfo = 1;
    } else if (c->cmsg_type == IP_RECVIF && c->cmsg_len >= CMSG_LEN(sizeof(struct sockaddr_dl))) {
      const struct sockaddr_dl* sdl = (const struct sockaddr_dl*)CMSG_DATA(c);
      if (sdl->sdl_family == AF_LINK && sdl->sdl_index == 1) saw_recvif = 1;
    } else if (c->cmsg_type == IP_RECVTTL && c->cmsg_len >= CMSG_LEN(1)) {
      unsigned char rttl = *(const unsigned char*)CMSG_DATA(c);
      if (rttl > 0) saw_ttl = 1;
    }
  }
  if (!saw_pktinfo || !saw_recvif || !saw_ttl) {
    printf("missing rx cmsgs pktinfo=%d recvif=%d ttl=%d\n", saw_pktinfo, saw_recvif, saw_ttl);
    return 1;
  }
  printf("multicast and pktinfo: ok\n");
  return 0;
}

static int sockopts_and_close_reuse(void) {
  int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (fd < 0) return 1;
  // Dirty padding in Darwin struct timeval must not fail setsockopt(SO_RCVTIMEO) on Linux.
  struct timeval tv;
  memset(&tv, 0xaa, sizeof tv);
  tv.tv_sec = 1;
  tv.tv_usec = 250000;
  if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv) != 0) return 1;
  struct timeval got = {0, 0};
  socklen_t len = sizeof got;
  // (Linux keeps the timeout in ticks, rounded up: 252 ms at 250 Hz.)
  if (getsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &got, &len) != 0 || len != sizeof got ||
      got.tv_sec != 1 || got.tv_usec < 250000 || got.tv_usec >= 260000) return 1;
  int nosig = 0;
  len = sizeof nosig;
  if (setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &nosig, sizeof nosig) != 0 ||
      getsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &nosig, &len) != 0 || nosig != 1) return 1;
  // Closing an fd with a registered knote must drop it so a reused fd never fires the old knote.
  int kq = kqueue();
  if (kq < 0) return 1;
  struct kevent64_s ev = {.ident = (uint64_t)fd, .filter = EVFILT_WRITE, .flags = EV_ADD, .udata = 0xdeadbeef};
  if (kevent64(kq, &ev, 1, NULL, 0, 0, NULL) != 0) return 1;
  close(fd);
  if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &nosig, &len) == 0 || errno != EBADF) return 1;
  int reused = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (reused < 0) return 1;
  struct timespec zero = {0, 50000000};
  int n = kevent64(kq, NULL, 0, &ev, 1, 0, &zero);
  close(reused);
  close(kq);
  if (n != 0) return 1;
  return 0;
}

// A listening socket takes a connection from this device: readable once one waits, and the
// connection has the listener's O_NONBLOCK and the peer's address in Darwin's layout.
static int listener(void) {
  int ls = socket(AF_INET, SOCK_STREAM, 0);
  struct sockaddr_in addr = {.sin_len = sizeof addr, .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_ANY)};
  socklen_t size = sizeof addr;
  if (ls < 0 || fcntl(ls, F_SETFL, O_NONBLOCK) || bind(ls, (struct sockaddr*)&addr, size) || listen(ls, 4) ||
      getsockname(ls, (struct sockaddr*)&addr, &size)) { perror("listen"); return 1; }
  struct sockaddr_storage from;
  socklen_t len = sizeof from;
  if (accept(ls, (struct sockaddr*)&from, &len) != -1 || errno != EWOULDBLOCK) { perror("accept, nothing waiting"); return 1; }
  int kq = kqueue();
  struct kevent64_s ev = {.ident = ls, .filter = EVFILT_READ, .flags = EV_ADD};
  struct timespec none = {0, 50000000}, wait = {3, 0};
  if (kevent64(kq, &ev, 1, &ev, 1, 0, &none) != 0) { printf("TCP listen: readable with nothing waiting\n"); return 1; }
  int c = socket(AF_INET, SOCK_STREAM, 0);
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (c < 0 || connect(c, (struct sockaddr*)&addr, sizeof addr)) { perror("connect"); return 1; }
  if (kevent64(kq, NULL, 0, &ev, 1, 0, &wait) != 1 || ev.filter != EVFILT_READ || ev.data < 1) {
    printf("TCP listen: not readable with a connection waiting\n");
    return 1;
  }
  len = sizeof from;
  int s = accept(ls, (struct sockaddr*)&from, &len);
  struct sockaddr_in* peer = (struct sockaddr_in*)&from;
  if (s < 0 || len != sizeof *peer || peer->sin_len != sizeof *peer || peer->sin_family != AF_INET ||
      peer->sin_addr.s_addr != htonl(INADDR_LOOPBACK) || !(fcntl(s, F_GETFL) & O_NONBLOCK)) {
    printf("TCP listen: accept %d len %u family %u\n", s, len, peer->sin_family);
    return 1;
  }
  char buf[8];
  struct pollfd p = {s, POLLIN, 0};
  int bad = write(c, "ping", 4) != 4 || poll(&p, 1, 2000) != 1 || read(s, buf, sizeof buf) != 4 || memcmp(buf, "ping", 4);
  struct sockaddr_in dst;
  struct ConnInfo info = {.dst = &dst, .dst_len = sizeof dst};
  bad |= ioctl(c, 0xc0407398ul, &info) || info.index != 1 || info.error || !(info.flags & 2) ||
         info.src_len != sizeof dst || info.dst_len != sizeof dst || dst.sin_family != AF_INET ||
         dst.sin_port != addr.sin_port || dst.sin_addr.s_addr != addr.sin_addr.s_addr;
  printf("TCP listen: %s\n", bad ? "failed" : "ok");
  close(s);
  close(c);
  close(ls);
  close(kq);
  return bad;
}

// A stream socket connected or put to listen through a duplicate descriptor wakes the read
// and write filters registered on the original one: the unconnected state is the socket's,
// not the fd's. Until then both stay quiet, as XNU's do.
static int through_dup(int edge) {
  struct sockaddr_in addr = {.sin_len = sizeof addr, .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  socklen_t size = sizeof addr;
  struct timespec none = {0, 50000000}, wait = {3, 0};
  struct kevent64_s ev, cev[2];
  int kq = kqueue(), ls = socket(AF_INET, SOCK_STREAM, 0), ls2 = -1;
  int c = -1, c2 = -1, s = -1, seen = 0, bad = 1;
  if (edge) {
    fileport_t port;
    if (ls < 0 || fileport_makeport(ls, &port)) { perror("TCP through dup: fileport"); goto out; }
    ls2 = fileport_makefd(port);
    mach_port_deallocate(mach_task_self(), port);
  } else if (ls >= 0) {
    ls2 = dup(ls);
  }
  if (kq < 0 || ls2 < 0 || fcntl(ls, F_SETFL, O_NONBLOCK) || bind(ls, (struct sockaddr*)&addr, size) ||
      getsockname(ls, (struct sockaddr*)&addr, &size)) { perror("TCP through dup: setup"); goto out; }
  ev = (struct kevent64_s){.ident = (uint64_t)ls, .filter = EVFILT_READ, .flags = EV_ADD | EV_ONESHOT};
  if (kevent64(kq, &ev, 1, &ev, 1, 0, &none) != 0) { printf("TCP through dup: unconnected listener readable\n"); goto out; }
  c = socket(AF_INET, SOCK_STREAM, 0);
  c2 = c >= 0 ? dup(c) : -1;
  if (c2 < 0) { perror("TCP through dup: dup"); goto out; }
  if (edge) {
    // Watch a duplicate, close the original, and connect via another alias.
    close(c);
    c = fcntl(c2, F_DUPFD, 32);
    if (c < 0) { perror("TCP through dup: F_DUPFD"); goto out; }
  }
  cev[0] = (struct kevent64_s){.ident = (uint64_t)c, .filter = EVFILT_READ, .flags = EV_ADD | (edge ? EV_CLEAR : 0)};
  cev[1] = (struct kevent64_s){.ident = (uint64_t)c, .filter = EVFILT_WRITE, .flags = EV_ADD | (edge ? EV_CLEAR : EV_ONESHOT)};
  if (kevent64(kq, cev, 2, cev, 2, 0, &none) != 0) { printf("TCP through dup: unconnected client ready\n"); goto out; }
  if (listen(ls2, 4) || connect(c2, (struct sockaddr*)&addr, sizeof addr)) { perror("TCP through dup: connect"); goto out; }
  // The listener readable and the client writable, in either order; each fires once.
  for (int i = 0; i < 2 && kevent64(kq, NULL, 0, &ev, 1, 0, &wait) == 1; ++i) {
    if (ev.flags & (EV_ERROR | EV_EOF)) goto out;
    if (ev.ident == (uint64_t)ls && ev.filter == EVFILT_READ) seen |= 1;
    else if (ev.ident == (uint64_t)c && ev.filter == EVFILT_WRITE) seen |= 2;
  }
  if (seen != 3) { printf("TCP through dup: after connect, ready %d of 3\n", seen); goto out; }
  if (edge && kevent64(kq, NULL, 0, &ev, 1, 0, &none) != 0) { printf("TCP through dup: replayed write\n"); goto out; }
  if ((s = accept(ls, NULL, NULL)) < 0 || write(s, "x", 1) != 1) { perror("TCP through dup: accept"); goto out; }
  if (kevent64(kq, NULL, 0, &ev, 1, 0, &wait) != 1 || ev.ident != (uint64_t)c || ev.filter != EVFILT_READ ||
      (ev.flags & (EV_ERROR | EV_EOF)) || ev.data != 1) { printf("TCP through dup: client not readable\n"); goto out; }
  bad = 0;
out:
  printf("TCP through dup%s: %s\n", edge ? " (EV_CLEAR)" : "", bad ? "failed" : "ok");
  if (s >= 0) close(s);
  if (c2 >= 0) close(c2);
  if (c >= 0) close(c);
  if (ls2 >= 0) close(ls2);
  if (ls >= 0) close(ls);
  if (kq >= 0) close(kq);
  return bad;
}

static int datagram(struct sockaddr* addr) {
  int fd = socket(addr->sa_family, SOCK_DGRAM, IPPROTO_UDP);
  socklen_t size = addr->sa_len;
  if (fd < 0 || bind(fd, addr, size) || getsockname(fd, addr, &size)) { perror("bind"); return 1; }
  if (addr->sa_family == AF_INET) {
    int index = -1, tos = 0x20, actual = 0;
    socklen_t n = sizeof index;
    if (getsockopt(fd, IPPROTO_IP, ip_out_if, &index, &n) || index ||
        setsockopt(fd, IPPROTO_IP, IP_TOS, &tos, sizeof tos) ||
        getsockopt(fd, IPPROTO_IP, IP_TOS, &actual, &n) || actual != tos) return 1;
  }
  char buf[16];
  struct sockaddr_storage from;
  socklen_t len = sizeof from;
  struct pollfd p = {fd, POLLIN, 0};
  int bad = sendto(fd, "ping", 4, 0, addr, size) != 4 || poll(&p, 1, 2000) != 1 ||
            recvfrom(fd, buf, sizeof buf, 0, (struct sockaddr*)&from, &len) != 4 ||
            memcmp(buf, "ping", 4) || len != size || memcmp(&from, addr, len);
  printf("UDP family %u: %s\n", addr->sa_family, bad ? "failed" : "ok");
  close(fd);
  return bad;
}

static int http(int port) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  struct sockaddr_in addr = {.sin_len = sizeof addr, .sin_family = AF_INET, .sin_port = htons(port),
                             .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  sa_endpoints_t ep = {.sae_dstaddr = (struct sockaddr*)&addr, .sae_dstaddrlen = sizeof addr};
  if (fd < 0 || fcntl(fd, F_SETFL, O_NONBLOCK)) return 1;
  // Network.framework registers the private EVFILT_SOCK before connecting.
  enum { sock_filter = -13, connected = 0x800, disconnected = 0x1000 };
  int kq = kqueue();
  struct kevent64_s ev = {.ident = fd, .filter = sock_filter, .flags = EV_ADD | EV_ONESHOT,
                          .fflags = connected | disconnected};
  if (kevent64(kq, &ev, 1, NULL, 0, 0, NULL)) return 1;
  if (connectx(fd, &ep, 0, 0, NULL, 0, NULL, NULL) && errno != EINPROGRESS) { perror("connectx"); return 1; }
  struct timespec timeout = {3, 0};
  struct kevent64_s read_event = {.ident = fd, .filter = EVFILT_READ, .flags = EV_ADD};
  if (kevent64(kq, &read_event, 1, &ev, 1, 0, &timeout) != 1 ||
      ev.filter != sock_filter || ev.fflags != connected) return 1;
  int error = -1;
  socklen_t len = sizeof error;
  struct pollfd p = {fd, POLLOUT, 0};
  if (poll(&p, 1, 3000) != 1 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len) || error) return 1;
  int index = 0;
  if (getsockopt(fd, IPPROTO_IP, ip_out_if, &index, &len) || len != sizeof index || index != 4) return 1;
  const char request[] = "GET / HTTP/1.0\r\nHost: localhost\r\n\r\n";
  struct iovec parts[] = {{(void*)request, 4}, {(void*)(request + 4), sizeof request - 5}};
  struct msghdr msg = {.msg_iov = parts, .msg_iovlen = 2};
  if (sendmsg(fd, &msg, 0) != sizeof request - 1) return 1;
  char response[256] = {0};
  p.events = POLLIN;
  if (kevent64(kq, NULL, 0, &ev, 1, 0, &timeout) != 1 || ev.filter != EVFILT_READ) return 1;
  close(kq);
  size_t used = 0;
  while (used < 12) {
    if (poll(&p, 1, 3000) != 1) return 1;
    struct iovec dst = {response + used, sizeof response - 1 - used};
    struct msghdr reply = {.msg_iov = &dst, .msg_iovlen = 1};
    ssize_t n = recvmsg(fd, &reply, 0);
    if (n <= 0) return 1;
    used += n;
  }
  printf("HTTP: %.12s\n", response);
  close(fd);
  return strncmp(response, "HTTP/", 5) || strncmp(response + 9, "200", 3);
}
