// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of the guest's MSG_OOB through kernel/bsd_net.cpp (built for Android, run on
// the device, or on arm64 Linux): Darwin's MSG_OOB is 0x1, as Linux's is, but the guest's
// send/receive flags are translated one by one and it was not among them, so a recv that
// asked for the urgent byte got ordinary stream data instead. Over a loopback TCP
// connection an urgent byte and a normal one are sent, and the guest's recv(MSG_OOB) must
// return the urgent one, as XNU's does.
//   scripts/test-host.sh
#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <string>

#include "../../kernel/gen/trap_names.inc"
#include "../../kernel/commpage.h"
#include "../../kernel/darwin.h"
#include "../../kernel/identity.h"
#include "../../kernel/path.h"
#include "../../kernel/proc.h"
#include "../../kernel/trap.h"
#include "../../kernel/vm.h"

static std::string test_root = "/";
static uint32_t route_addr;  // the IPv4 source address, 0 when there is no route
static int route_source = -1;
static uint64_t mock_time = 1000;

namespace idroid {
char g_exe_path[1024] = "/data/local/tmp/idroid/socktest";
uint32_t g_log_mask = 0;
void logf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc(10, stderr);
}
[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  abort();
}
namespace path {
const char* root() { return test_root.c_str(); }
const char* shm_dir() { return "/unused"; }
size_t root_len() { return 1; }
int resolve(const char* guest, bool, char* host_out, char*, const char*, bool) {
  snprintf(host_out, kMax, "%s", guest);
  return 0;
}
}  // namespace path
namespace memobj {
bool prepare_write(uint64_t, uint64_t) { return false; }
}  // namespace memobj
namespace kevent {
bool watch_network(int fd) {
  route_source = fd;
  return true;
}
void wake_timers() {}
void socket_waiting(int) {}
void socket_ready(int) {}
void socket_connecting(int) {}
void fd_replaced(int) {}
}  // namespace kevent
// bsd_net.cpp asks torch whether a socket fd is a writable /dev/idroid-torch descriptor, to
// refuse SCM_RIGHTS of its opener-scoped write access (kernel/torch.cpp). This test is not of
// torch, and no /dev/idroid-torch is opened here, so neither answer ever matches.
namespace torch {
bool is_inherited_writable(int) { return false; }
bool is_writable_fd(int) { return false; }
}  // namespace torch
namespace wifi {
bool enabled() { return false; }
int open_kev_socket() { return -1; }
void on_fd_closed(int) {}
}  // namespace wifi
namespace commpage {
uint64_t absolute_time() { return mock_time; }
}  // namespace commpage
namespace identity {
bool ios() { return false; }
}  // namespace identity
namespace proc {
Cred& cred() {
  static Cred c{};
  return c;
}
int32_t self_pid() { return 10; }
int32_t guest_pid_of(int32_t) { return -1; }
bool cred_of_pid(int32_t, Cred* out) {
  if (out) *out = cred();
  return true;
}
uint64_t start_abstime_of(int32_t) { return 500; }
int snapshot_net(NetSnapshot* out, int max_out) {
  if (!out || max_out < 1) return 0;
  NetSnapshot s{};
  s.pid = 42;
  s.uid = 501;
  snprintf(s.comm, sizeof s.comm, "demo");
  s.tcp_rx_bytes = 2048;
  s.tcp_tx_bytes = 512;
  s.tcp_rx_packets = 2;
  s.tcp_tx_packets = 1;
  out[0] = s;
  return 1;
}
}  // namespace proc
}  // namespace idroid

namespace idroid::trap {
bool net_call(int n, const uint64_t* a, Sys* out);
uint32_t net_ipv4_source() { return route_addr; }
bool copy_in(void* dst, uint64_t src, size_t n) {
  if (!vm::range_in_guest(src, n)) return false;
  memcpy(dst, reinterpret_cast<void*>(src), n);
  return true;
}
bool copy_out(uint64_t dst, const void* src, size_t n) {
  if (!vm::range_in_guest(dst, n)) return false;
  memcpy(reinterpret_cast<void*>(dst), src, n);
  return true;
}
}

using namespace idroid;
using namespace idroid::gen;

// The guest's memory is the host's here, at an address in the guest range.
static uint8_t* gmem;
static uint64_t G(size_t off) { return reinterpret_cast<uint64_t>(gmem + off); }
template <typename T>
static T* P(size_t off) { return reinterpret_cast<T*>(gmem + off); }

constexpr size_t kLen = 256, kAddr = 512, kPeer = 1024, kData = 1536;
static int failures;

static void check(const char* what, bool ok) {
  printf("%s: %s\n", what, ok ? "ok" : "FAILED");
  if (!ok) ++failures;
}

static bool guest_map() {
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif
  const uint64_t hints[] = {vm::kGuestLo, vm::kGuestLo + (1ull << 32), vm::kGuestLo + (1ull << 33)};
  for (uint64_t hint : hints) {
    void* p = mmap(reinterpret_cast<void*>(hint), 1 << 20, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (p != MAP_FAILED) {
      gmem = static_cast<uint8_t*>(p);
      return true;
    }
  }
  perror("mmap guest memory");
  return false;
}

static trap::Sys call(int n, std::initializer_list<uint64_t> args) {
  uint64_t a[8] = {};
  size_t i = 0;
  for (uint64_t v : args) a[i++] = v;
  trap::Sys r;
  if (!trap::net_call(n, a, &r)) return trap::Sys::fail(-1);
  return r;
}

// Darwin's sockaddr_in: a length byte, a family byte, then the port and address, the
// same as the host's after those two.
static void darwin_in(size_t off, uint16_t port, uint32_t addr) {
  uint8_t* p = gmem + off;
  memset(p, 0, 16);
  p[0] = 16;
  p[1] = 2;
  memcpy(p + 2, &port, 2);
  memcpy(p + 4, &addr, 4);
}

static bool readable(int fd, int ms = 0) {
  pollfd p{fd, POLLIN, 0};
  return poll(&p, 1, ms) == 1 && (p.revents & POLLIN);
}

// Publish the same rename as Android's NetworkLink. Stand in for epoll_main
// by dispatching the actual inotify event; no guest NECP call is involved.
static bool publish_route(bool up, uint32_t addr = 0x0a000001) {
  std::string file = test_root + "/../network-v4";
  std::string tmp = file + ".tmp";
  int fd = open(tmp.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0600);
  if (fd < 0) return false;
  close(fd);
  route_addr = up ? addr : 0;
  if (rename(tmp.c_str(), file.c_str())) return false;
  if (route_source < 0) return true;  // initial publication
  if (!readable(route_source, 1000)) return false;
  trap::necp_route_event();
  return true;
}

static void necp_monitor() {
  const char* tmp = getenv("TMPDIR");
  if (!tmp || !*tmp) tmp = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  char dir[4096];
  snprintf(dir, sizeof dir, "%s/idroid-necp-XXXXXX", tmp);
  if (!mkdtemp(dir)) { check("NECP temporary directory", false); return; }
  test_root = std::string(dir) + "/root";
  check("NECP offline network", mkdir(test_root.c_str(), 0700) == 0 && publish_route(false));
  const uint8_t params[] = {250, 4, 0, 0, 0, 0, 0, 0, 0};
  memcpy(gmem + kData, params, sizeof params);
  auto add = [](int fd) {
    return !call(B_necp_client_action, {uint64_t(fd), 1, G(kAddr), 16, G(kData), 9}).err;
  };
  auto consume = [](int fd, bool up) {
    // COPY_UPDATED_RESULT, wildcard. The first TLV holds the path flags.
    memset(gmem + kPeer, 0, 16);
    auto result = call(B_necp_client_action, {uint64_t(fd), 16, G(kPeer), 16, G(2048), 256});
    uint32_t flags = 0;
    memcpy(&flags, gmem + 2053, 4);
    // SATISFIED with IS_GLOBAL_INTERNET: a default route, not a local-only path.
    return !result.err && result.v0 >= 9 && gmem[2048] == 7 &&
           !!(flags & 0x20) == up && !!(flags & 0x100000) == up;
  };
  auto a = call(B_necp_open, {}), b = call(B_necp_open, {});
  int first = int(a.v0), second = int(b.v0);
  check("NECP clients on two descriptors", !a.err && !b.err && add(first) && add(first) && add(second));
  check("NECP initial results drained", consume(first, false) && readable(first) &&
        consume(first, false) && consume(second, false) && !readable(first) && !readable(second));
  check("NECP idle monitors wake on reconnect", publish_route(true) && readable(first) && readable(second));
  check("NECP all clients get the new route", consume(first, true) && readable(first) &&
        consume(first, true) && consume(second, true) && !readable(first) && !readable(second));
  check("NECP same route stays quiet", publish_route(true) && !readable(first) && !readable(second));
  check("NECP a new source on the same route wakes clients",
        publish_route(true, 0x0a000002) && readable(first) && readable(second));
  check("NECP all clients get the route's new source", consume(first, true) && readable(first) &&
        consume(first, true) && consume(second, true) && !readable(first) && !readable(second));
  int alias = dup(first);
  if (alias >= 0) trap::necp_duplicated(first, alias);
  // A brief route loss stays up within the 15-second grace period, recovers quietly,
  // and drops once the grace period expires.
  route_addr = 0;
  mock_time += 5 * commpage::kFrequency;
  trap::necp_route_tick();
  check("NECP transient route loss stays up", !readable(first) && !readable(second));
  route_addr = 0x0a000002;
  mock_time += 2 * commpage::kFrequency;
  trap::necp_route_tick();
  check("NECP transient route recovery stays quiet", !readable(first) && !readable(second));
  // No rename: the panel has stopped with an old network-v4 file in place.
  route_addr = 0;
  mock_time += 15 * commpage::kFrequency;
  trap::necp_route_tick();
  check("NECP stale panel file", readable(first) && readable(second) && consume(second, false));
  trap::necp_before_fork();
  pid_t child = fork();
  trap::necp_after_fork();
  if (child == 0) {
    trap::necp_reset(trap::NecpReset::Fork);
    _exit(consume(alias, false) && consume(alias, false) && !readable(alias) ? 0 : 1);
  }
  int status = 0;
  check("NECP child drains inherited alias", child > 0 && waitpid(child, &status, 0) == child &&
        WIFEXITED(status) && WEXITSTATUS(status) == 0 && !readable(first) && !consume(first, false));
  check("NECP parent wakes after child read", publish_route(true) && readable(first) &&
        consume(first, true) && consume(first, true) && consume(second, true));
  trap::net_fd_closed(first);
  close(first);
  int replacement = eventfd(0, EFD_NONBLOCK);
  check("NECP closed number reused", alias >= 0 && replacement == first);
  mock_time += 15 * commpage::kFrequency;
  check("NECP disconnect reaches only live descriptors", publish_route(false) &&
        !readable(replacement) && readable(alias) && readable(second) && consume(alias, false));
  trap::net_fd_closed(alias);
  trap::net_fd_closed(second);
  close(alias);
  close(second);
  close(replacement);
  check("NECP last close removes watch", fcntl(route_source, F_GETFD) == -1 && errno == EBADF);
  unlink((std::string(dir) + "/network-v4").c_str());
  rmdir(test_root.c_str());
  rmdir(dir);
  test_root = "/";
}

int main() {
  setvbuf(stdout, nullptr, _IONBF, 0);
  if (!guest_map()) return 1;
  necp_monitor();

  // A listener on the loopback and one connection to it.
  trap::Sys r = call(B_socket, {2, SOCK_STREAM, 0});
  int listener = static_cast<int>(r.v0);
  check("socket(AF_INET, SOCK_STREAM)", r.err == 0 && listener >= 0);
  darwin_in(kAddr, 0, htonl(INADDR_LOOPBACK));
  r = call(B_bind, {static_cast<uint64_t>(listener), G(kAddr), 16});
  check("bind(127.0.0.1:0)", r.err == 0);
  *P<uint32_t>(kLen) = 16;
  r = call(B_getsockname, {static_cast<uint64_t>(listener), G(kAddr), G(kLen)});
  uint16_t port = 0;
  memcpy(&port, gmem + kAddr + 2, sizeof port);
  check("getsockname", r.err == 0 && port != 0);
  r = call(B_listen, {static_cast<uint64_t>(listener), 8});
  check("listen", r.err == 0);

  int client = static_cast<int>(call(B_socket, {2, SOCK_STREAM, 0}).v0);
  darwin_in(kAddr, port, htonl(INADDR_LOOPBACK));
  r = call(B_connect, {static_cast<uint64_t>(client), G(kAddr), 16});
  check("connect to the listener", r.err == 0);
  *P<uint32_t>(kLen) = 16;
  r = call(B_accept, {static_cast<uint64_t>(listener), G(kPeer), G(kLen)});
  int server = static_cast<int>(r.v0);
  check("accept", r.err == 0 && server >= 0);

  // The urgent byte arrives first, then a normal one. A recv that asks for the urgent
  // byte must get it, not the normal byte that follows it in the stream.
  const char urgent = 'A', normal = 'B';
  check("send an urgent byte", send(client, &urgent, 1, MSG_OOB) == 1);
  check("send a normal byte", send(client, &normal, 1, 0) == 1);
  memset(gmem + kData, 0, 16);
  r = call(B_recvfrom, {static_cast<uint64_t>(server), G(kData), 4, 0x1 /* Darwin MSG_OOB */, 0, 0});
  check("recv(MSG_OOB) returns the urgent byte",
        r.err == 0 && r.v0 == 1 && *P<char>(kData) == urgent);

  close(server);
  close(client);
  close(listener);

  // Verify Darwin socket options and batched sendmsg_x / recvmsg_x datagrams.
  {
    int u = static_cast<int>(call(B_socket, {2, SOCK_DGRAM, 0}).v0);
    darwin_in(kAddr, 0, htonl(INADDR_LOOPBACK));
    r = call(B_bind, {static_cast<uint64_t>(u), G(kAddr), 16});
    *P<uint32_t>(kLen) = 16;
    call(B_getsockname, {static_cast<uint64_t>(u), G(kAddr), G(kLen)});
    check("UDP socket for batch/sockopt", u >= 0 && r.err == 0);

    // Mapped IP_TTL, advisory IP_BOUND_IF, and unknown option rejection.
    int ttl = 42, got = 0;
    *P<int>(kData) = ttl;
    r = call(B_setsockopt, {static_cast<uint64_t>(u), IPPROTO_IP, 4 /*IP_TTL*/, G(kData), sizeof(int)});
    *P<uint32_t>(kLen) = sizeof(int);
    auto r2 = call(B_getsockopt, {static_cast<uint64_t>(u), IPPROTO_IP, 4 /*IP_TTL*/, G(kData + 16), G(kLen)});
    got = *P<int>(kData + 16);
    check("IP_TTL round trip", r.err == 0 && r2.err == 0 && got == ttl);

    *P<int>(kData) = 4;
    r = call(B_setsockopt, {static_cast<uint64_t>(u), IPPROTO_IP, 25 /*IP_BOUND_IF*/, G(kData), sizeof(int)});
    *P<uint32_t>(kLen) = sizeof(int);
    r2 = call(B_getsockopt, {static_cast<uint64_t>(u), IPPROTO_IP, 25 /*IP_BOUND_IF*/, G(kData + 16), G(kLen)});
    check("advisory IP_BOUND_IF", r.err == 0 && r2.err == 0 && *P<int>(kData + 16) == 0);

    r = call(B_setsockopt, {static_cast<uint64_t>(u), IPPROTO_IP, 0x7f, G(kData), sizeof(int)});
    *P<uint32_t>(kLen) = sizeof(int);
    r2 = call(B_getsockopt, {static_cast<uint64_t>(u), IPPROTO_IP, 0x7f, G(kData + 16), G(kLen)});
    check("unknown sockopt refused", r.err == darwin::ENOPROTOOPT_ && r2.err == darwin::ENOPROTOOPT_);

    // sendmsg_x sends 2 datagrams; recvmsg_x with 3 slots receives 2 without blocking on the 3rd.
    struct MsghdrX {
      uint64_t name;
      uint32_t name_len, pad0;
      uint64_t iov;
      int32_t count, pad1;
      uint64_t control;
      uint32_t control_len, flags;
      uint64_t datalen;
    };
    static_assert(sizeof(MsghdrX) == 56);
    memcpy(gmem + 4096, "hello", 5);
    memcpy(gmem + 4112, "world!", 6);
    auto* siov = P<iovec>(4200);
    siov[0] = {gmem + 4096, 5};
    siov[1] = {gmem + 4112, 6};
    auto* smsg = P<MsghdrX>(4400);
    memset(smsg, 0, 2 * sizeof(MsghdrX));
    for (int i = 0; i < 2; ++i) {
      smsg[i].name = G(kAddr);
      smsg[i].name_len = 16;
      smsg[i].iov = G(4200 + i * sizeof(iovec));
      smsg[i].count = 1;
    }
    r = call(B_sendmsg_x, {static_cast<uint64_t>(u), G(4400), 2, 0});
    check("sendmsg_x batch of 2", r.err == 0 && r.v0 == 2 && smsg[0].datalen == 5 && smsg[1].datalen == 6);

    memset(gmem + 4608, 0, 64);
    auto* riov = P<iovec>(4736);
    for (int i = 0; i < 3; ++i) riov[i] = {gmem + 4608 + i * 16, 16};
    auto* rmsg = P<MsghdrX>(4864);
    memset(rmsg, 0, 3 * sizeof(MsghdrX));
    for (int i = 0; i < 3; ++i) {
      rmsg[i].iov = G(4736 + i * sizeof(iovec));
      rmsg[i].count = 1;
    }
    r = call(B_recvmsg_x, {static_cast<uint64_t>(u), G(4864), 3, 0});
    check("recvmsg_x partial batch of 2/3",
          r.err == 0 && r.v0 == 2 && rmsg[0].datalen == 5 && rmsg[1].datalen == 6 &&
          memcmp(gmem + 4608, "hello", 5) == 0 && memcmp(gmem + 4624, "world!", 6) == 0);
    close(u);
  }

  // Verify ntstat control socket subscription, REM_SRC suppression, and Exec peer cleanup.
  {
    r = call(B_socket, {32 /*PF_SYSTEM*/, SOCK_DGRAM, 2 /*SYSPROTO_CONTROL*/});
    int ctl = static_cast<int>(r.v0);
    check("socket(PF_SYSTEM, SYSPROTO_CONTROL)", r.err == 0 && ctl >= 0);
    // sockaddr_ctl: len=32, family=32, ss_sysaddr=2, sc_id=2 (com.apple.network.statistics)
    uint8_t sctl[32] = {};
    sctl[0] = 32;
    sctl[1] = 32;
    uint16_t sysaddr = 2;
    uint32_t sc_id = 2;
    memcpy(sctl + 2, &sysaddr, 2);
    memcpy(sctl + 4, &sc_id, 4);
    memcpy(gmem + kAddr, sctl, sizeof sctl);
    r = call(B_connect, {static_cast<uint64_t>(ctl), G(kAddr), sizeof sctl});
    check("connect(ntstat)", r.err == 0);

    // ADD_ALL_SRCS for TCP (provider 2), context=1
    uint8_t add_req[40] = {};
    uint64_t ctx = 1;
    uint32_t mtype = 1002;
    uint16_t mlen = 40;
    uint32_t prov = 2;
    memcpy(add_req + 0, &ctx, 8);
    memcpy(add_req + 8, &mtype, 4);
    memcpy(add_req + 12, &mlen, 2);
    memcpy(add_req + 32, &prov, 4);
    memcpy(gmem + kData, add_req, sizeof add_req);
    r = call(B_sendto, {static_cast<uint64_t>(ctl), G(kData), sizeof add_req, 0, 0, 0});
    check("ntstat ADD_ALL_SRCS", r.err == 0 && r.v0 == sizeof add_req);

    uint8_t pkt[1024] = {};
    ssize_t n1 = recv(ctl, pkt, sizeof pkt, MSG_DONTWAIT);
    uint32_t t1 = 0;
    uint64_t srcref = 0;
    if (n1 >= 32) {
      memcpy(&t1, pkt + 8, 4);
      memcpy(&srcref, pkt + 16, 8);
    }
    check("ntstat emits SRC_ADDED for pid 42", n1 == 32 && t1 == 10001 && srcref == ((2ull << 32) | 42u));
    ssize_t n2 = recv(ctl, pkt, sizeof pkt, MSG_DONTWAIT);
    uint32_t t2 = 0;
    if (n2 >= 16) memcpy(&t2, pkt + 8, 4);
    check("ntstat emits SUCCESS after ADD_ALL_SRCS", n2 == 16 && t2 == 0);

    // REM_SRC must keep the source suppressed on subsequent GET_UPDATE(ALL).
    uint8_t rem_req[24] = {};
    ctx = 2;
    mtype = 1003;
    mlen = 24;
    memcpy(rem_req + 0, &ctx, 8);
    memcpy(rem_req + 8, &mtype, 4);
    memcpy(rem_req + 12, &mlen, 2);
    memcpy(rem_req + 16, &srcref, 8);
    memcpy(gmem + kData, rem_req, sizeof rem_req);
    r = call(B_sendto, {static_cast<uint64_t>(ctl), G(kData), sizeof rem_req, 0, 0, 0});
    check("ntstat REM_SRC", r.err == 0);
    // Drain SRC_REMOVED + SUCCESS.
    recv(ctl, pkt, sizeof pkt, MSG_DONTWAIT);
    recv(ctl, pkt, sizeof pkt, MSG_DONTWAIT);

    uint8_t upd_req[24] = {};
    ctx = 3;
    mtype = 1007;  // GET_UPDATE
    mlen = 24;
    uint64_t all_ref = ~0ull;
    memcpy(upd_req + 0, &ctx, 8);
    memcpy(upd_req + 8, &mtype, 4);
    memcpy(upd_req + 12, &mlen, 2);
    memcpy(upd_req + 16, &all_ref, 8);
    memcpy(gmem + kData, upd_req, sizeof upd_req);
    r = call(B_sendto, {static_cast<uint64_t>(ctl), G(kData), sizeof upd_req, 0, 0, 0});
    check("ntstat GET_UPDATE after REM_SRC", r.err == 0);
    ssize_t n3 = recv(ctl, pkt, sizeof pkt, MSG_DONTWAIT);
    uint32_t t3 = 0;
    if (n3 >= 16) memcpy(&t3, pkt + 8, 4);
    check("REM_SRC suppresses re-announcement on GET_UPDATE", n3 == 16 && t3 == 0);

    // Exec reset must close the kernel peer end so a send to it fails with ECONNREFUSED.
    trap::necp_reset(trap::NecpReset::Exec);
    errno = 0;
    ssize_t s4 = send(ctl, "x", 1, MSG_DONTWAIT | MSG_NOSIGNAL);
    check("Exec closes ntstat peer", s4 < 0 && errno == ECONNREFUSED);
    close(ctl);
  }

  auto test_csum16 = [](const uint8_t* data, size_t len) -> uint16_t {
    uint32_t sum = 0;
    size_t i = 0;
    for (; i + 1 < len; i += 2) {
      uint16_t w = 0;
      memcpy(&w, data + i, 2);
      sum += w;
    }
    if (i < len) sum += data[i];
    while (sum >> 16) sum = (sum & 0xffffu) + (sum >> 16);
    return static_cast<uint16_t>(~sum);
  };

  struct DarwinMsghdr {
    uint64_t name;
    uint32_t name_len, pad0;
    uint64_t iov;
    int32_t count, pad1;
    uint64_t control;
    uint32_t control_len, flags;
  };
  static_assert(sizeof(DarwinMsghdr) == 48);

  // Verify IPv4 multicast options, individual receive-option getters, shared SocketMeta across
  // dup()/necp_duplicated(), and per-fd ancillary cmsg demux (IP_PKTINFO, IP_RECVDSTADDR,
  // IP_RECVIF sockaddr_dl, and 1-byte IP_RECVTTL).
  {
    int u = static_cast<int>(call(B_socket, {2, SOCK_DGRAM, 0}).v0);
    darwin_in(kAddr, 0, htonl(INADDR_LOOPBACK));
    r = call(B_bind, {static_cast<uint64_t>(u), G(kAddr), 16});
    *P<uint32_t>(kLen) = 16;
    call(B_getsockname, {static_cast<uint64_t>(u), G(kAddr), G(kLen)});
    check("UDP socket for cmsg/multicast", u >= 0 && r.err == 0);

    auto getopt_int = [&](int fd, int level, int opt) -> int {
      *P<uint32_t>(kLen) = 4;
      *P<int32_t>(kData + 32) = -1;
      auto gr = call(B_getsockopt, {static_cast<uint64_t>(fd), static_cast<uint64_t>(level),
                                    static_cast<uint64_t>(opt), G(kData + 32), G(kLen)});
      return gr.err == 0 ? *P<int32_t>(kData + 32) : -999;
    };

    // 1-byte IP_MULTICAST_TTL and 132-byte #pragma pack(4) MCAST_JOIN_GROUP / MCAST_LEAVE_GROUP on lo0 (ifindex 1).
    *P<uint8_t>(kData) = 3;
    r = call(B_setsockopt, {static_cast<uint64_t>(u), IPPROTO_IP, 10 /*IP_MULTICAST_TTL*/, G(kData), 1});
    check("IP_MULTICAST_TTL 1-byte set / int get", r.err == 0 && getopt_int(u, IPPROTO_IP, 10) == 3);

    uint8_t greq[132] = {};
    uint32_t lo_if = 1;
    memcpy(greq, &lo_if, 4);
    greq[4] = 16;
    greq[5] = 2;  // Darwin AF_INET
    uint32_t mdns_v4 = htonl(0xe00000fbu);  // 224.0.0.251
    memcpy(greq + 8, &mdns_v4, 4);
    memcpy(gmem + kData, greq, sizeof greq);
    r = call(B_setsockopt, {static_cast<uint64_t>(u), IPPROTO_IP, 80 /*MCAST_JOIN_GROUP*/, G(kData), sizeof greq});
    auto r2 = call(B_setsockopt, {static_cast<uint64_t>(u), IPPROTO_IP, 81 /*MCAST_LEAVE_GROUP*/, G(kData), sizeof greq});
    check("MCAST_JOIN_GROUP / MCAST_LEAVE_GROUP on lo0", r.err == 0 && r2.err == 0);

    // Individual receive-option getters and shared SocketMeta across dup().
    *P<int32_t>(kData) = 1;
    check("enable IP_RECVIF only", call(B_setsockopt, {static_cast<uint64_t>(u), IPPROTO_IP, 20, G(kData), 4}).err == 0);
    check("IP_RECVIF getter stays distinct from IP_RECVDSTADDR and IP_PKTINFO",
          getopt_int(u, IPPROTO_IP, 20) == 1 && getopt_int(u, IPPROTO_IP, 7) == 0 &&
              getopt_int(u, IPPROTO_IP, 26) == 0);

    int u_dup = dup(u);
    trap::necp_duplicated(u, u_dup);
    *P<int32_t>(kData) = 1;
    check("enable IP_RECVDSTADDR on dup alias",
          u_dup >= 0 && call(B_setsockopt, {static_cast<uint64_t>(u_dup), IPPROTO_IP, 7, G(kData), 4}).err == 0);
    check("dup alias shares receive-option mask with original fd",
          getopt_int(u, IPPROTO_IP, 20) == 1 && getopt_int(u, IPPROTO_IP, 7) == 1 &&
              getopt_int(u, IPPROTO_IP, 26) == 0);

    // Send one datagram and receive via original fd `u`: must see IP_RECVIF + IP_RECVDSTADDR, NOT IP_PKTINFO.
    memcpy(gmem + 4096, "dup!", 4);
    r = call(B_sendto, {static_cast<uint64_t>(u_dup), G(4096), 4, 0, G(kAddr), 16});
    *P<iovec>(4432) = {gmem + 4400, 16};
    memset(gmem + 4500, 0, 256);
    auto* rmsg = P<DarwinMsghdr>(4800);
    memset(rmsg, 0, sizeof *rmsg);
    rmsg->iov = G(4432);
    rmsg->count = 1;
    rmsg->control = G(4500);
    rmsg->control_len = 256;
    bool dup_rd = readable(u, 1000);
    auto rr = dup_rd ? call(B_recvmsg, {static_cast<uint64_t>(u), G(4800), 0}) : trap::Sys::fail(-1);
    bool saw_pkt = false, saw_dst = false, saw_if = false;
    if (rr.err == 0) {
      for (uint32_t at = 0; at + 12 <= rmsg->control_len;) {
        uint32_t clen = 0;
        int32_t clevel = 0, ctype = 0;
        memcpy(&clen, gmem + 4500 + at, 4);
        memcpy(&clevel, gmem + 4500 + at + 4, 4);
        memcpy(&ctype, gmem + 4500 + at + 8, 4);
        if (clen < 12 || at + clen > rmsg->control_len) break;
        if (clevel == IPPROTO_IP && ctype == 26) saw_pkt = true;
        if (clevel == IPPROTO_IP && ctype == 7) saw_dst = true;
        if (clevel == IPPROTO_IP && ctype == 20) saw_if = true;
        at += (clen + 3u) & ~3u;
      }
    }
    check("recvmsg across dup alias delivers IP_RECVIF+IP_RECVDSTADDR without IP_PKTINFO",
          dup_rd && rr.err == 0 && rr.v0 == 4 && saw_if && saw_dst && !saw_pkt);

    // Closing the duplicate leaves the surviving descriptor's shared state intact.
    trap::net_fd_closed(u_dup);
    close(u_dup);
    check("closing dup alias preserves surviving socket metadata",
          getopt_int(u, IPPROTO_IP, 20) == 1 && getopt_int(u, IPPROTO_IP, 7) == 1);

    // Enable IP_PKTINFO (26) and IP_RECVTTL (24) as well.
    *P<int32_t>(kData) = 1;
    check("enable IP_PKTINFO", call(B_setsockopt, {static_cast<uint64_t>(u), IPPROTO_IP, 26, G(kData), 4}).err == 0);
    check("enable IP_RECVTTL", call(B_setsockopt, {static_cast<uint64_t>(u), IPPROTO_IP, 24, G(kData), 4}).err == 0);
    *P<int32_t>(kData) = 37;
    check("set IP_TTL=37", call(B_setsockopt, {static_cast<uint64_t>(u), IPPROTO_IP, 4, G(kData), 4}).err == 0);

    // Send a datagram with an outbound Darwin IP_PKTINFO cmsg (ifindex=1 lo0, spec_dst=127.0.0.1).
    memcpy(gmem + 4096, "cmsg!", 5);
    *P<iovec>(4128) = {gmem + 4096, 5};
    uint8_t scmsg[24] = {};
    uint32_t sclen = 24;
    int32_t slevel = IPPROTO_IP, stype = 26 /*Darwin IP_PKTINFO*/;
    uint32_t sif = 1, sloop = htonl(INADDR_LOOPBACK);
    memcpy(scmsg + 0, &sclen, 4);
    memcpy(scmsg + 4, &slevel, 4);
    memcpy(scmsg + 8, &stype, 4);
    memcpy(scmsg + 12, &sif, 4);
    memcpy(scmsg + 16, &sloop, 4);
    memcpy(gmem + 4200, scmsg, sizeof scmsg);

    auto* smsg = P<DarwinMsghdr>(4300);
    memset(smsg, 0, sizeof *smsg);
    smsg->name = G(kAddr);
    smsg->name_len = 16;
    smsg->iov = G(4128);
    smsg->count = 1;
    smsg->control = G(4200);
    smsg->control_len = sizeof scmsg;
    r = call(B_sendmsg, {static_cast<uint64_t>(u), G(4300), 0});
    check("sendmsg with outbound IP_PKTINFO cmsg", r.err == 0 && r.v0 == 5);

    memset(gmem + 4400, 0, 16);
    *P<iovec>(4432) = {gmem + 4400, 16};
    memset(gmem + 4500, 0, 256);
    memset(rmsg, 0, sizeof *rmsg);
    rmsg->iov = G(4432);
    rmsg->count = 1;
    rmsg->control = G(4500);
    rmsg->control_len = 256;
    bool cmsg_rd = (r.err == 0 && readable(u, 1000));
    r = cmsg_rd ? call(B_recvmsg, {static_cast<uint64_t>(u), G(4800), 0}) : trap::Sys::fail(-1);

    bool got_pktinfo = false, got_dstaddr = false, got_recvif = false, got_recvttl = false;
    const uint8_t* cb = gmem + 4500;
    if (r.err == 0) {
      for (uint32_t at = 0; at + 12 <= rmsg->control_len;) {
        uint32_t clen = 0;
        int32_t clevel = 0, ctype = 0;
        memcpy(&clen, cb + at, 4);
        memcpy(&clevel, cb + at + 4, 4);
        memcpy(&ctype, cb + at + 8, 4);
        if (clen < 12 || at + clen > rmsg->control_len) break;
        const uint8_t* cd = cb + at + 12;
        if (clevel == IPPROTO_IP && ctype == 26 && clen == 24) {
          uint32_t gif = 0, gdst = 0;
          memcpy(&gif, cd, 4);
          memcpy(&gdst, cd + 8, 4);
          got_pktinfo = (gif == 1 && gdst == htonl(INADDR_LOOPBACK));
        } else if (clevel == IPPROTO_IP && ctype == 7 && clen == 16) {
          uint32_t gdst = 0;
          memcpy(&gdst, cd, 4);
          got_dstaddr = (gdst == htonl(INADDR_LOOPBACK));
        } else if (clevel == IPPROTO_IP && ctype == 20 && clen == 32) {
          uint16_t sdl_idx = 0;
          memcpy(&sdl_idx, cd + 2, 2);
          got_recvif = (cd[0] == 20 && cd[1] == 18 /*AF_LINK*/ && sdl_idx == 1 &&
                        memcmp(cd + 8, "lo0", 3) == 0);
        } else if (clevel == IPPROTO_IP && ctype == 24 && clen == 13) {
          got_recvttl = (cd[0] == 37);
        }
        at += (clen + 3u) & ~3u;
      }
    }
    check("recvmsg demuxes IP_PKTINFO, IP_RECVDSTADDR, IP_RECVIF(lo0), and 1-byte IP_RECVTTL",
          cmsg_rd && r.err == 0 && r.v0 == 5 && (rmsg->flags & 0x20u) == 0 &&
              got_pktinfo && got_dstaddr && got_recvif && got_recvttl);
    trap::net_fd_closed(u);
    close(u);
  }

  // Verify independent SO_REUSEADDR and SO_REUSEPORT tracking on SOCK_DGRAM.
  {
    int ru = static_cast<int>(call(B_socket, {2, SOCK_DGRAM, 0}).v0);
    auto set_so = [&](int opt, int val) {
      *P<int32_t>(kData) = val;
      return call(B_setsockopt, {static_cast<uint64_t>(ru), 0xffff, static_cast<uint64_t>(opt), G(kData), 4}).err == 0;
    };
    auto get_so = [&](int opt) -> int {
      *P<uint32_t>(kLen) = 4;
      *P<int32_t>(kData + 16) = -1;
      auto gr = call(B_getsockopt, {static_cast<uint64_t>(ru), 0xffff, static_cast<uint64_t>(opt), G(kData + 16), G(kLen)});
      return gr.err == 0 ? *P<int32_t>(kData + 16) : -1;
    };
    int host_reuseaddr = 0, host_reuseport = 0;
    socklen_t hl = sizeof(int);
    bool s1 = set_so(0x0004 /*SO_REUSEADDR*/, 1);
    bool s2 = set_so(0x0200 /*SO_REUSEPORT*/, 1);
    bool s3 = set_so(0x0200 /*SO_REUSEPORT*/, 0);
    getsockopt(ru, SOL_SOCKET, SO_REUSEADDR, &host_reuseaddr, &hl);
    hl = sizeof(int);
    getsockopt(ru, SOL_SOCKET, SO_REUSEPORT, &host_reuseport, &hl);
    check("disabling SO_REUSEPORT on SOCK_DGRAM keeps explicitly enabled SO_REUSEADDR",
          ru >= 0 && s1 && s2 && s3 && get_so(0x0004) == 1 && get_so(0x0200) == 0 &&
              host_reuseaddr != 0 && host_reuseport == 0);
    bool s4 = set_so(0x0004 /*SO_REUSEADDR*/, 0);
    hl = sizeof(int);
    getsockopt(ru, SOL_SOCKET, SO_REUSEADDR, &host_reuseaddr, &hl);
    check("disabling SO_REUSEADDR after SO_REUSEPORT clears host SO_REUSEADDR",
          s4 && get_so(0x0004) == 0 && host_reuseaddr == 0);

    // Re-enable SO_REUSEADDR, pass the UDP fd over AF_UNIX via SCM_RIGHTS (no SocketMeta on
    // the received descriptor), and verify SO_REUSEADDR survives getsockopt & SO_REUSEPORT=0.
    bool s5 = set_so(0x0004 /*SO_REUSEADDR*/, 1);
    int sp[2] = {-1, -1};
    bool scm_ok = false;
    if (s5 && socketpair(AF_UNIX, SOCK_DGRAM, 0, sp) == 0) {
      gmem[4096] = 'R';
      *P<iovec>(4128) = {gmem + 4096, 1};
      uint8_t sc[16] = {};
      uint32_t sclen = 16;
      int32_t slevel = 0xffff, stype = 1 /*SCM_RIGHTS*/;
      memcpy(sc + 0, &sclen, 4);
      memcpy(sc + 4, &slevel, 4);
      memcpy(sc + 8, &stype, 4);
      memcpy(sc + 12, &ru, 4);
      memcpy(gmem + 4200, sc, sizeof sc);
      auto* sm = P<DarwinMsghdr>(4300);
      memset(sm, 0, sizeof *sm);
      sm->iov = G(4128);
      sm->count = 1;
      sm->control = G(4200);
      sm->control_len = sizeof sc;
      auto rs = call(B_sendmsg, {static_cast<uint64_t>(sp[0]), G(4300), 0});
      if (rs.err == 0 && readable(sp[1], 1000)) {
        gmem[4400] = 0;
        *P<iovec>(4432) = {gmem + 4400, 1};
        memset(gmem + 4500, 0, 64);
        auto* rm = P<DarwinMsghdr>(4800);
        memset(rm, 0, sizeof *rm);
        rm->iov = G(4432);
        rm->count = 1;
        rm->control = G(4500);
        rm->control_len = 64;
        auto rr = call(B_recvmsg, {static_cast<uint64_t>(sp[1]), G(4800), 0});
        if (rr.err == 0 && rm->control_len >= 16) {
          int rx_fd = -1;
          memcpy(&rx_fd, gmem + 4500 + 12, 4);
          if (rx_fd >= 0) {
            *P<uint32_t>(kLen) = 4;
            *P<int32_t>(kData + 16) = -1;
            auto g1 = call(B_getsockopt, {static_cast<uint64_t>(rx_fd), 0xffff, 0x0004, G(kData + 16), G(kLen)});
            int rx_before = (g1.err == 0) ? *P<int32_t>(kData + 16) : -1;
            *P<int32_t>(kData) = 0;
            auto sp0 = call(B_setsockopt, {static_cast<uint64_t>(rx_fd), 0xffff, 0x0200, G(kData), 4});
            *P<uint32_t>(kLen) = 4;
            *P<int32_t>(kData + 16) = -1;
            auto g2 = call(B_getsockopt, {static_cast<uint64_t>(rx_fd), 0xffff, 0x0004, G(kData + 16), G(kLen)});
            int rx_after = (g2.err == 0) ? *P<int32_t>(kData + 16) : -1;
            int rx_host_addr = 0;
            socklen_t rhl = sizeof rx_host_addr;
            getsockopt(rx_fd, SOL_SOCKET, SO_REUSEADDR, &rx_host_addr, &rhl);
            scm_ok = (rx_before == 1 && sp0.err == 0 && rx_after == 1 && rx_host_addr != 0);
            trap::net_fd_closed(rx_fd);
            close(rx_fd);
          }
        }
      }
      close(sp[0]);
      close(sp[1]);
    }
    check("SCM_RIGHTS transfer preserves SOCK_DGRAM SO_REUSEADDR across getsockopt and SO_REUSEPORT=0",
          scm_ok);
    trap::net_fd_closed(ru);
    close(ru);
  }

  // Verify IPv6 combined outbound IPV6_PKTINFO + IPV6_HOPLIMIT + IPV6_TCLASS cmsgs, individual
  // modern vs RFC 2292 receive-option getters, and link-local fe80:: scope mapping on en0 (4).
  {
    auto darwin_in6 = [&](size_t off, uint16_t port_be, const in6_addr& a6, uint32_t scope_id) {
      uint8_t* p = gmem + off;
      memset(p, 0, 28);
      p[0] = 28;
      p[1] = 30;  // Darwin AF_INET6
      memcpy(p + 2, &port_be, 2);
      memcpy(p + 8, &a6, 16);
      memcpy(p + 24, &scope_id, 4);
    };

    int u6 = static_cast<int>(call(B_socket, {30, SOCK_DGRAM, 0}).v0);
    if (u6 >= 0) {
      darwin_in6(kAddr, 0, in6addr_loopback, 0);
      r = call(B_bind, {static_cast<uint64_t>(u6), G(kAddr), 28});
      *P<uint32_t>(kLen) = 28;
      call(B_getsockname, {static_cast<uint64_t>(u6), G(kAddr), G(kLen)});
      check("UDPv6 loopback bind", r.err == 0);

      auto get6 = [&](int opt) -> int {
        *P<uint32_t>(kLen) = 4;
        *P<int32_t>(kData + 32) = -1;
        auto gr = call(B_getsockopt, {static_cast<uint64_t>(u6), IPPROTO_IPV6,
                                      static_cast<uint64_t>(opt), G(kData + 32), G(kLen)});
        return gr.err == 0 ? *P<int32_t>(kData + 32) : -999;
      };
      *P<int32_t>(kData) = 1;
      bool e_pkt = call(B_setsockopt, {static_cast<uint64_t>(u6), IPPROTO_IPV6, 61 /*IPV6_RECVPKTINFO*/, G(kData), 4}).err == 0;
      bool e_hop = call(B_setsockopt, {static_cast<uint64_t>(u6), IPPROTO_IPV6, 37 /*IPV6_RECVHOPLIMIT*/, G(kData), 4}).err == 0;
      bool e_tc = call(B_setsockopt, {static_cast<uint64_t>(u6), IPPROTO_IPV6, 35 /*IPV6_RECVTCLASS*/, G(kData), 4}).err == 0;
      check("IPv6 modern vs RFC 2292 receive-option getters stay distinct",
            e_pkt && e_hop && e_tc && get6(61) == 1 && get6(19) == 0 && get6(37) == 1 && get6(20) == 0);

      // Build combined outbound Darwin control buffer:
      // [0..31]: IPV6_PKTINFO (46, len=32: 12B hdr + 20B in6_pktinfo{::1, ifindex=1})
      // [32..47]: IPV6_HOPLIMIT (47, len=16: 12B hdr + int 42)
      // [48..63]: IPV6_TCLASS (36, len=16: 12B hdr + int 0x28)
      uint8_t c6[64] = {};
      uint32_t l1 = 32, l2 = 16, l3 = 16;
      int32_t lv6 = IPPROTO_IPV6, t_pkt = 46, t_hop = 47, t_tc = 36;
      uint32_t lo_if = 1;
      int32_t hop_v = 42, tc_v = 0x28;
      memcpy(c6 + 0, &l1, 4); memcpy(c6 + 4, &lv6, 4); memcpy(c6 + 8, &t_pkt, 4);
      memcpy(c6 + 12, &in6addr_loopback, 16); memcpy(c6 + 28, &lo_if, 4);
      memcpy(c6 + 32, &l2, 4); memcpy(c6 + 36, &lv6, 4); memcpy(c6 + 40, &t_hop, 4);
      memcpy(c6 + 44, &hop_v, 4);
      memcpy(c6 + 48, &l3, 4); memcpy(c6 + 52, &lv6, 4); memcpy(c6 + 56, &t_tc, 4);
      memcpy(c6 + 60, &tc_v, 4);

      memcpy(gmem + 5000, "v6cmsg", 6);
      *P<iovec>(5032) = {gmem + 5000, 6};
      memcpy(gmem + 5100, c6, sizeof c6);
      auto* smsg6 = P<DarwinMsghdr>(5200);
      memset(smsg6, 0, sizeof *smsg6);
      smsg6->name = G(kAddr);
      smsg6->name_len = 28;
      smsg6->iov = G(5032);
      smsg6->count = 1;
      smsg6->control = G(5100);
      smsg6->control_len = sizeof c6;
      r = call(B_sendmsg, {static_cast<uint64_t>(u6), G(5200), 0});
      check("sendmsg with combined IPV6_PKTINFO + IPV6_HOPLIMIT + IPV6_TCLASS", r.err == 0 && r.v0 == 6);

      memset(gmem + 5300, 0, 16);
      *P<iovec>(5332) = {gmem + 5300, 16};
      memset(gmem + 5400, 0, 256);
      auto* rmsg6 = P<DarwinMsghdr>(5700);
      memset(rmsg6, 0, sizeof *rmsg6);
      rmsg6->iov = G(5332);
      rmsg6->count = 1;
      rmsg6->control = G(5400);
      rmsg6->control_len = 256;
      bool v6_rd = (r.err == 0 && readable(u6, 1000));
      r = v6_rd ? call(B_recvmsg, {static_cast<uint64_t>(u6), G(5700), 0}) : trap::Sys::fail(-1);
      bool got6_pkt = false, got6_hop = false, got6_tc = false, got6_legacy = false;
      if (r.err == 0) {
        for (uint32_t at = 0; at + 12 <= rmsg6->control_len;) {
          uint32_t clen = 0;
          int32_t clevel = 0, ctype = 0;
          memcpy(&clen, gmem + 5400 + at, 4);
          memcpy(&clevel, gmem + 5400 + at + 4, 4);
          memcpy(&ctype, gmem + 5400 + at + 8, 4);
          if (clen < 12 || at + clen > rmsg6->control_len) break;
          const uint8_t* cd = gmem + 5400 + at + 12;
          if (clevel == IPPROTO_IPV6 && ctype == 46 && clen == 32) {
            uint32_t gif = 0;
            memcpy(&gif, cd + 16, 4);
            got6_pkt = (gif == 1 && memcmp(cd, &in6addr_loopback, 16) == 0);
          } else if (clevel == IPPROTO_IPV6 && ctype == 47 && clen == 16) {
            int32_t hv = 0;
            memcpy(&hv, cd, 4);
            got6_hop = (hv == 42);
          } else if (clevel == IPPROTO_IPV6 && ctype == 36 && clen == 16) {
            int32_t tv = 0;
            memcpy(&tv, cd, 4);
            got6_tc = ((tv & 0xfc) == 0x28);
          } else if (clevel == IPPROTO_IPV6 && (ctype == 19 || ctype == 20)) {
            got6_legacy = true;
          }
          at += (clen + 3u) & ~3u;
        }
      }
      check("recvmsg delivers translated IPV6_PKTINFO, IPV6_HOPLIMIT=42, and IPV6_TCLASS=0x28",
            v6_rd && r.err == 0 && r.v0 == 6 && got6_pkt && got6_hop && got6_tc && !got6_legacy);

      // Also verify legacy outbound IPV6_2292HOPLIMIT (20) cmsg is accepted.
      int32_t t_hop2292 = 20, hop2292_v = 19;
      uint8_t c6_legacy[16] = {};
      memcpy(c6_legacy + 0, &l2, 4);
      memcpy(c6_legacy + 4, &lv6, 4);
      memcpy(c6_legacy + 8, &t_hop2292, 4);
      memcpy(c6_legacy + 12, &hop2292_v, 4);
      memcpy(gmem + 5100, c6_legacy, sizeof c6_legacy);
      smsg6->control_len = sizeof c6_legacy;
      auto rl = call(B_sendmsg, {static_cast<uint64_t>(u6), G(5200), 0});
      bool v6_leg_rd = (rl.err == 0 && readable(u6, 1000));
      auto rlr = v6_leg_rd ? call(B_recvmsg, {static_cast<uint64_t>(u6), G(5700), 0}) : trap::Sys::fail(-1);
      check("outbound IPV6_2292HOPLIMIT cmsg accepted", rl.err == 0 && v6_leg_rd && rlr.err == 0);

      trap::net_fd_closed(u6);
      close(u6);
    }

    // Verify en0 (4) <-> host active interface bijection and live link-local fe80:: round-trip when up.
    uint32_t h_en0 = trap::net_guest_ifindex_to_host(4);
    if (h_en0 > 1) {
      uint32_t sec_guest = (h_en0 == 5) ? 6 : 5;
      check("en0 and secondary interface indices round-trip distinctly",
            trap::net_host_ifindex_to_guest(h_en0) == 4 &&
                trap::net_guest_ifindex_to_host(sec_guest) != h_en0 &&
                trap::net_host_ifindex_to_guest(trap::net_guest_ifindex_to_host(sec_guest)) == sec_guest);

      in6_addr ll6{};
      bool have_ll6 = false;
      ifaddrs* ifa = nullptr;
      if (getifaddrs(&ifa) == 0 && ifa) {
        for (ifaddrs* it = ifa; it; it = it->ifa_next) {
          if (!it->ifa_name || !it->ifa_addr || !(it->ifa_flags & IFF_UP) ||
              it->ifa_addr->sa_family != AF_INET6)
            continue;
          if (if_nametoindex(it->ifa_name) != h_en0) continue;
          const auto* sa6 = reinterpret_cast<const sockaddr_in6*>(it->ifa_addr);
          if (sa6->sin6_addr.s6_addr[0] == 0xfe && (sa6->sin6_addr.s6_addr[1] & 0xc0) == 0x80) {
            ll6 = sa6->sin6_addr;
            have_ll6 = true;
            break;
          }
        }
        freeifaddrs(ifa);
      }
      if (have_ll6) {
        int sll = static_cast<int>(call(B_socket, {30, SOCK_DGRAM, 0}).v0);
        darwin_in6(kAddr, 0, ll6, 4 /*guest en0*/);
        auto rb = call(B_bind, {static_cast<uint64_t>(sll), G(kAddr), 28});
        if (rb.err == 0) {
          *P<uint32_t>(kLen) = 28;
          call(B_getsockname, {static_cast<uint64_t>(sll), G(kAddr), G(kLen)});
          uint16_t bound_port = 0;
          uint32_t bound_scope = 0;
          memcpy(&bound_port, gmem + kAddr + 2, 2);
          memcpy(&bound_scope, gmem + kAddr + 24, 4);

          // Send using KAME embedded scope fe80:0004:: with sin6_scope_id == 0.
          in6_addr kame_ll = ll6;
          kame_ll.s6_addr[2] = 0;
          kame_ll.s6_addr[3] = 4;
          darwin_in6(kPeer, bound_port, kame_ll, 0);
          memcpy(gmem + kData, "fe80-en0", 8);
          auto rs = call(B_sendto, {static_cast<uint64_t>(sll), G(kData), 8, 0, G(kPeer), 28});
          bool ok_rd = readable(sll, 1000);
          memset(gmem + kData + 64, 0, 16);
          memset(gmem + kPeer, 0, 28);
          *P<uint32_t>(kLen) = 28;
          auto rrf = ok_rd ? call(B_recvfrom, {static_cast<uint64_t>(sll), G(kData + 64), 16, 0, G(kPeer), G(kLen)})
                           : trap::Sys::fail(-1);
          uint32_t peer_scope = 0;
          memcpy(&peer_scope, gmem + kPeer + 24, 4);
          check("link-local fe80:: on en0 (scope 4 & KAME fe80:0004::) round-trips with scope 4",
                bound_scope == 4 && rs.err == 0 && ok_rd && rrf.err == 0 && rrf.v0 == 8 &&
                    peer_scope == 4 && gmem[kPeer + 10] == 0 && gmem[kPeer + 11] == 0 &&
                    memcmp(gmem + kData + 64, "fe80-en0", 8) == 0);
        }
        trap::net_fd_closed(sll);
        close(sll);
      }
    }
  }

  // Verify unprivileged IPPROTO_ICMP socket, IP_HDRINCL TTL preservation, 20-byte IPv4 header
  // synthesis, odd-length RFC 1071 checksums, dup() shared metadata, >2 KB payload + MSG_TRUNC,
  // and out-of-order traceroute probe matching.
  {
    r = call(B_socket, {2 /*AF_INET*/, SOCK_DGRAM, 1 /*IPPROTO_ICMP*/});
    if (r.err == darwin::EACCES_ || r.err == darwin::EPERM_) {
      printf("ICMPv4 ping socket skipped (disallowed by host ping_group_range)\n");
    } else {
      int icmp_fd = static_cast<int>(r.v0);
      check("socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP)", r.err == 0 && icmp_fd >= 0);

      int icmp_dup = dup(icmp_fd);
      trap::necp_duplicated(icmp_fd, icmp_dup);

      *P<int32_t>(kData) = 49;
      check("set ICMP socket default IP_TTL=49",
            call(B_setsockopt, {static_cast<uint64_t>(icmp_fd), IPPROTO_IP, 4 /*IP_TTL*/, G(kData), 4}).err == 0);
      *P<int32_t>(kData) = 1;
      r = call(B_setsockopt, {static_cast<uint64_t>(icmp_fd), IPPROTO_IP, 2 /*IP_HDRINCL*/, G(kData), 4});
      *P<uint32_t>(kLen) = 4;
      auto r2 = call(B_getsockopt, {static_cast<uint64_t>(icmp_dup), IPPROTO_IP, 2 /*IP_HDRINCL*/, G(kData + 16), G(kLen)});
      check("IP_HDRINCL round trip shared across dup()",
            r.err == 0 && r2.err == 0 && *P<int32_t>(kData + 16) == 1);

      // Odd-length payload (13 bytes -> 21B ICMP -> 41B IPv4) with header TTL=7 != socket TTL 49.
      uint8_t pkt[41] = {};
      pkt[0] = 0x45;
      uint16_t tot_be = htons(sizeof pkt);
      memcpy(pkt + 2, &tot_be, 2);
      pkt[8] = 7;  // per-probe TTL != 49
      pkt[9] = IPPROTO_ICMP;
      uint32_t lo = htonl(INADDR_LOOPBACK);
      memcpy(pkt + 12, &lo, 4);
      memcpy(pkt + 16, &lo, 4);
      const uint8_t echo_odd[21] = {
          8 /*ICMP_ECHO*/, 0, 0, 0, 0x42, 0x99 /*id*/, 0x00, 0x07 /*seq*/,
          'P', 'I', 'N', 'G', '-', 'O', 'D', 'D', '-', 'D', 'A', 'T', '!'};
      memcpy(pkt + 20, echo_odd, sizeof echo_odd);
      memcpy(gmem + kData, pkt, sizeof pkt);
      darwin_in(kAddr, 0, lo);
      r = call(B_sendto, {static_cast<uint64_t>(icmp_fd), G(kData), sizeof pkt, 0, G(kAddr), 16});
      *P<uint32_t>(kLen) = 4;
      auto r_ttl = call(B_getsockopt, {static_cast<uint64_t>(icmp_fd), IPPROTO_IP, 4 /*IP_TTL*/, G(kData + 64), G(kLen)});
      check("ICMP IP_HDRINCL sendto(127.0.0.1) preserves socket IP_TTL=49",
            r.err == 0 && r.v0 == sizeof pkt && r_ttl.err == 0 && *P<int32_t>(kData + 64) == 49);

      bool got_reply = readable(icmp_dup, 2000);
      check("ICMPv4 loopback reply readable within timeout", got_reply);
      if (got_reply) {
        memset(gmem + kData, 0, 128);
        *P<uint32_t>(kLen) = 16;
        r = call(B_recvfrom, {static_cast<uint64_t>(icmp_dup), G(kData), 128, 0, G(kPeer), G(kLen)});
        const uint8_t* rp = gmem + kData;
        uint16_t r_tot = 0;
        memcpy(&r_tot, rp + 2, 2);
        check("ICMP echo reply across dup() has valid IPv4+ICMP checksums and guest ID 0x4299",
              r.err == 0 && r.v0 == sizeof pkt && rp[0] == 0x45 && ntohs(r_tot) == sizeof pkt &&
                  rp[9] == IPPROTO_ICMP && test_csum16(rp, 20) == 0 &&
                  test_csum16(rp + 20, sizeof echo_odd) == 0 &&
                  rp[20] == 0 /*ICMP_ECHOREPLY*/ && rp[24] == 0x42 && rp[25] == 0x99 &&
                  memcmp(rp + 28, echo_odd + 8, 13) == 0);
      }

      // Disable IP_HDRINCL via dup alias, send a 3001-byte odd payload with new ID 0x7711, and
      // verify MSG_TRUNC on small MSG_PEEK recvmsg followed by full 3029-byte receive on original fd.
      *P<int32_t>(kData) = 0;
      call(B_setsockopt, {static_cast<uint64_t>(icmp_dup), IPPROTO_IP, 2 /*IP_HDRINCL*/, G(kData), 4});
      constexpr size_t kBigIcmp = 8 + 3001;
      uint8_t* big_tx = gmem + 16384;
      memset(big_tx, 0, kBigIcmp);
      big_tx[0] = 8;
      big_tx[4] = 0x77;
      big_tx[5] = 0x11;
      big_tx[6] = 0x00;
      big_tx[7] = 0x22;
      for (size_t i = 0; i < 3001; ++i) big_tx[8 + i] = static_cast<uint8_t>((i * 37 + 11) & 0xff);
      r = call(B_sendto, {static_cast<uint64_t>(icmp_dup), G(16384), kBigIcmp, 0, G(kAddr), 16});
      bool big_rd = readable(icmp_fd, 2000);
      check("large 3001-byte ICMP echo sent and readable", r.err == 0 && r.v0 == kBigIcmp && big_rd);
      if (big_rd) {
        *P<iovec>(24576) = {gmem + 25000, 128};
        auto* pmsg = P<DarwinMsghdr>(24640);
        memset(pmsg, 0, sizeof *pmsg);
        pmsg->iov = G(24576);
        pmsg->count = 1;
        auto rp = call(B_recvmsg, {static_cast<uint64_t>(icmp_fd), G(24640), 0x2 /*MSG_PEEK*/});
        check("oversized ICMP reply sets Darwin MSG_TRUNC (0x10) on short buffer",
              rp.err == 0 && rp.v0 == 128 && (pmsg->flags & 0x10u) != 0);

        memset(gmem + 26000, 0, 4096);
        *P<iovec>(24576) = {gmem + 26000, 4096};
        memset(pmsg, 0, sizeof *pmsg);
        pmsg->iov = G(24576);
        pmsg->count = 1;
        auto rf = call(B_recvmsg, {static_cast<uint64_t>(icmp_fd), G(24640), 0});
        const uint8_t* br = gmem + 26000;
        uint16_t b_tot = 0;
        memcpy(&b_tot, br + 2, 2);
        check("full 3029-byte ICMP reply received intact with valid checksums and ID 0x7711",
              rf.err == 0 && rf.v0 == 20 + kBigIcmp && (pmsg->flags & 0x10u) == 0 &&
                  ntohs(b_tot) == 20 + kBigIcmp && test_csum16(br, 20) == 0 &&
                  test_csum16(br + 20, kBigIcmp) == 0 &&
                  br[24] == 0x77 && br[25] == 0x11 &&
                  memcmp(br + 28, big_tx + 8, 3001) == 0);
      }

      // Send two pipelined ICMPv4 Echo Requests with distinct guest IDs before receiving either,
      // then verify each reply restores its own guest identifier and valid checksum.
      {
        const uint8_t p1[12] = {8, 0, 0, 0, 0x11, 0x22, 0x00, 0xa1, 'A', 'A', 'A', '1'};
        const uint8_t p2[12] = {8, 0, 0, 0, 0x33, 0x44, 0x00, 0xa2, 'B', 'B', 'B', '2'};
        memcpy(gmem + kData, p1, sizeof p1);
        auto rs1 = call(B_sendto, {static_cast<uint64_t>(icmp_fd), G(kData), sizeof p1, 0, G(kAddr), 16});
        memcpy(gmem + kData + 32, p2, sizeof p2);
        auto rs2 = call(B_sendto, {static_cast<uint64_t>(icmp_dup), G(kData + 32), sizeof p2, 0, G(kAddr), 16});
        bool got1 = false, got2 = false;
        for (int k = 0; k < 2 && rs1.err == 0 && rs2.err == 0 && readable(icmp_fd, 2000); ++k) {
          memset(gmem + kData + 64, 0, 64);
          auto rr = call(B_recvfrom, {static_cast<uint64_t>(icmp_fd), G(kData + 64), 64, 0, 0, 0});
          const uint8_t* rp = gmem + kData + 64;
          if (rr.err == 0 && rr.v0 == 32 && test_csum16(rp, 20) == 0 &&
              test_csum16(rp + 20, 12) == 0 && rp[20] == 0) {
            uint16_t rid = 0, rseq = 0;
            memcpy(&rid, rp + 24, 2);
            memcpy(&rseq, rp + 26, 2);
            if (rseq == htons(0x00a1) && rid == htons(0x1122)) got1 = true;
            if (rseq == htons(0x00a2) && rid == htons(0x3344)) got2 = true;
          }
        }
        check("pipelined ICMPv4 Echo Replies restore distinct guest IDs 0x1122 and 0x3344",
              rs1.err == 0 && rs2.err == 0 && got1 && got2);
      }

      // Verify sendmsg with an outbound IP_TTL cmsg (13 != socket default 49) records TTL=13.
      {
        const uint8_t cmsg_req[12] = {8, 0, 0, 0, 0x55, 0x66, 0x00, 0xc3, 'C', 'T', 'T', 'L'};
        memcpy(gmem + 4096, cmsg_req, sizeof cmsg_req);
        *P<iovec>(4128) = {gmem + 4096, sizeof cmsg_req};
        uint8_t tc[16] = {};
        uint32_t tclen = 16;
        int32_t tlevel = IPPROTO_IP, ttype = 4 /*Darwin IP_TTL*/, tval = 13;
        memcpy(tc + 0, &tclen, 4);
        memcpy(tc + 4, &tlevel, 4);
        memcpy(tc + 8, &ttype, 4);
        memcpy(tc + 12, &tval, 4);
        memcpy(gmem + 4200, tc, sizeof tc);
        auto* sm = P<DarwinMsghdr>(4300);
        memset(sm, 0, sizeof *sm);
        sm->name = G(kAddr);
        sm->name_len = 16;
        sm->iov = G(4128);
        sm->count = 1;
        sm->control = G(4200);
        sm->control_len = sizeof tc;
        auto rs = call(B_sendmsg, {static_cast<uint64_t>(icmp_fd), G(4300), 0});
        // Linux ping_err quote: 8-byte Echo header (with kernel-rewritten id) + 4B payload.
        const uint8_t q_cmsg[12] = {8, 0, 0, 0, 0xbe, 0xef, 0x00, 0xc3, 'C', 'T', 'T', 'L'};
        uint8_t epkt[64] = {};
        bool etrunc = false;
        ssize_t en = trap::icmp_format_errqueue_packet(
            icmp_fd, 11, 0, htonl(0x0a0000fd), lo, q_cmsg, sizeof q_cmsg, false,
            epkt, sizeof epkt, &etrunc);
        check("ICMP sendmsg outbound IP_TTL cmsg overrides socket default TTL in probe ring",
              rs.err == 0 && en == 56 && !etrunc && epkt[28 + 8] == 13 &&
                  epkt[52] == 0x55 && epkt[53] == 0x66 && epkt[54] == 0x00 && epkt[55] == 0xc3);
        if (readable(icmp_fd, 500)) {
          call(B_recvfrom, {static_cast<uint64_t>(icmp_fd), G(kData), 128, 0, 0, 0});
        }
      }

      // Send 3 outstanding IP_HDRINCL traceroute probes with distinct TTLs (1, 2, 3), sequences,
      // and payloads, then match synthesized Time Exceeded packets out of order (2, 1, 3) using
      // Linux ping_err-shaped quotes (8B Echo header + payload for 0/1, 8B header-only for 2).
      *P<int32_t>(kData) = 1;
      call(B_setsockopt, {static_cast<uint64_t>(icmp_fd), IPPROTO_IP, 2 /*IP_HDRINCL*/, G(kData), 4});
      const char* tags[3] = {"PROBE-01", "PROBE-02", "PROBE-03"};
      const uint8_t ttls[3] = {1, 2, 3};
      const uint16_t seqs[3] = {htons(0x0101), htons(0x0102), htons(0x0103)};
      for (int i = 0; i < 3; ++i) {
        uint8_t tp[36] = {};
        tp[0] = 0x45;
        uint16_t tl = htons(sizeof tp);
        memcpy(tp + 2, &tl, 2);
        tp[8] = ttls[i];
        tp[9] = IPPROTO_ICMP;
        memcpy(tp + 12, &lo, 4);
        memcpy(tp + 16, &lo, 4);
        tp[20] = 8;
        tp[24] = 0x33;
        tp[25] = 0x44;
        memcpy(tp + 26, &seqs[i], 2);
        memcpy(tp + 28, tags[i], 8);
        memcpy(gmem + kData, tp, sizeof tp);
        call(B_sendto, {static_cast<uint64_t>(icmp_fd), G(kData), sizeof tp, 0, G(kAddr), 16});
      }
      const int order[3] = {1, 0, 2};
      bool ooo_ok = true;
      uint32_t router_ip = htonl(0x0a0000fe);
      for (int idx : order) {
        uint8_t q[16] = {8, 0, 0, 0, 0xbe, 0xef, 0, 0};
        memcpy(q + 6, &seqs[idx], 2);
        memcpy(q + 8, tags[idx], 8);
        const size_t qlen = (idx == 2) ? 8 : 16;  // exercise both header+payload and header-only quotes
        uint8_t epkt[64] = {};
        bool etrunc = false;
        ssize_t en = trap::icmp_format_errqueue_packet(
            icmp_fd, 11 /*ICMP_TIME_EXCEEDED*/, 0, router_ip, lo,
            q, qlen, false, epkt, sizeof epkt, &etrunc);
        uint16_t qid = 0, qseq = 0;
        memcpy(&qid, epkt + 52, 2);
        memcpy(&qseq, epkt + 54, 2);
        if (en != 56 || etrunc || test_csum16(epkt, 20) != 0 || test_csum16(epkt + 20, 36) != 0 ||
            test_csum16(epkt + 28, 20) != 0 || test_csum16(epkt + 48, 8) != 0 ||
            epkt[20] != 11 || epkt[28 + 8] != ttls[idx] || qid != htons(0x3344) || qseq != seqs[idx]) {
          ooo_ok = false;
        }
      }
      check("out-of-order traceroute Time Exceeded replies match Linux quoted ICMP headers", ooo_ok);
      for (int i = 0; i < 3 && readable(icmp_fd, 200); ++i) {
        call(B_recvfrom, {static_cast<uint64_t>(icmp_fd), G(kData), 128, 0, 0, 0});
      }

      trap::net_fd_closed(icmp_dup);
      close(icmp_dup);
      trap::net_fd_closed(icmp_fd);
      close(icmp_fd);
    }
  }

  // Verify unprivileged ICMPv6 (AF_INET6, IPPROTO_ICMPV6) ::1 round-trip across dup(), guest
  // echo ID restoration across split iovecs, and RFC 4443 IPv6 pseudo-header checksum validity.
  {
    r = call(B_socket, {30 /*Darwin AF_INET6*/, SOCK_DGRAM, IPPROTO_ICMPV6});
    if (r.err == darwin::EACCES_ || r.err == darwin::EPERM_ || r.err == darwin::EAFNOSUPPORT_) {
      printf("ICMPv6 ping socket skipped (disallowed or unavailable on host)\n");
    } else {
      int icmp6_fd = static_cast<int>(r.v0);
      check("socket(AF_INET6, SOCK_DGRAM, IPPROTO_ICMPV6)", r.err == 0 && icmp6_fd >= 0);
      int icmp6_dup = dup(icmp6_fd);
      trap::necp_duplicated(icmp6_fd, icmp6_dup);

      uint8_t dst6[28] = {};
      dst6[0] = 28;
      dst6[1] = 30;
      memcpy(dst6 + 8, &in6addr_loopback, 16);
      memcpy(gmem + kAddr, dst6, sizeof dst6);

      // Odd-length 19-byte ICMPv6 Echo Request (type=128, code=0, id=0x5a3c, seq=0x0012 + 11B data).
      const uint8_t req6[19] = {
          128 /*ICMP6_ECHO_REQUEST*/, 0, 0, 0, 0x5a, 0x3c, 0x00, 0x12,
          'I', 'C', 'M', 'P', 'v', '6', '-', 'O', 'D', 'D', '!'};
      memcpy(gmem + kData, req6, sizeof req6);
      r = call(B_sendto, {static_cast<uint64_t>(icmp6_fd), G(kData), sizeof req6, 0, G(kAddr), 28});
      bool rd6 = readable(icmp6_dup, 2000);
      check("ICMPv6 ::1 Echo Request sent and reply readable", r.err == 0 && r.v0 == sizeof req6 && rd6);
      if (rd6) {
        memset(gmem + 6000, 0, 64);
        // Split across 2 iovecs (4B + 32B) to exercise scatter-gather header fixup.
        *P<iovec>(6100) = {gmem + 6000, 4};
        *P<iovec>(6100 + sizeof(iovec)) = {gmem + 6004, 32};
        auto* rm6 = P<DarwinMsghdr>(6200);
        memset(rm6, 0, sizeof *rm6);
        rm6->iov = G(6100);
        rm6->count = 2;
        auto rr6 = call(B_recvmsg, {static_cast<uint64_t>(icmp6_dup), G(6200), 0});

        // Build RFC 4443 IPv6 pseudo-header (src=::1, dst=::1, len=19, nxt=58) + 19B ICMPv6 reply.
        uint8_t pseudo[40 + sizeof req6] = {};
        memcpy(pseudo + 0, &in6addr_loopback, 16);
        memcpy(pseudo + 16, &in6addr_loopback, 16);
        uint32_t plen_be = htonl(sizeof req6);
        memcpy(pseudo + 32, &plen_be, 4);
        pseudo[39] = IPPROTO_ICMPV6;
        memcpy(pseudo + 40, gmem + 6000, sizeof req6);

        check("ICMPv6 Echo Reply across dup() restores guest ID 0x5a3c with valid RFC 4443 checksum",
              rr6.err == 0 && rr6.v0 == sizeof req6 &&
                  gmem[6000] == 129 /*ICMP6_ECHO_REPLY*/ &&
                  gmem[6004] == 0x5a && gmem[6005] == 0x3c &&
                  gmem[6006] == 0x00 && gmem[6007] == 0x12 &&
                  memcmp(gmem + 6008, req6 + 8, 11) == 0 &&
                  test_csum16(pseudo, sizeof pseudo) == 0);
      }

      // Send two pipelined ICMPv6 Echo Requests with distinct guest IDs before receiving either,
      // exercising MSG_PEEK followed by normal recvfrom to confirm per-reply ID restoration.
      {
        const uint8_t r6a[12] = {128, 0, 0, 0, 0x11, 0x22, 0x00, 0xb1, 'V', '6', 'A', '1'};
        const uint8_t r6b[12] = {128, 0, 0, 0, 0x33, 0x44, 0x00, 0xb2, 'V', '6', 'B', '2'};
        memcpy(gmem + kData, r6a, sizeof r6a);
        auto s6a = call(B_sendto, {static_cast<uint64_t>(icmp6_fd), G(kData), sizeof r6a, 0, G(kAddr), 28});
        memcpy(gmem + kData + 32, r6b, sizeof r6b);
        auto s6b = call(B_sendto, {static_cast<uint64_t>(icmp6_dup), G(kData + 32), sizeof r6b, 0, G(kAddr), 28});
        bool got6a = false, got6b = false, peek6_ok = false;
        if (s6a.err == 0 && s6b.err == 0 && readable(icmp6_fd, 2000)) {
          memset(gmem + 6400, 0, 32);
          auto pk = call(B_recvfrom, {static_cast<uint64_t>(icmp6_fd), G(6400), 32, 0x2 /*MSG_PEEK*/, 0, 0});
          peek6_ok = (pk.err == 0 && pk.v0 == 12 && gmem[6400] == 129);
        }
        for (int k = 0; k < 2 && s6a.err == 0 && s6b.err == 0 && readable(icmp6_fd, 2000); ++k) {
          memset(gmem + 6400, 0, 32);
          auto rr = call(B_recvfrom, {static_cast<uint64_t>(icmp6_fd), G(6400), 32, 0, 0, 0});
          if (rr.err == 0 && rr.v0 == 12 && gmem[6400] == 129) {
            uint8_t pseudo2[40 + 12] = {};
            memcpy(pseudo2 + 0, &in6addr_loopback, 16);
            memcpy(pseudo2 + 16, &in6addr_loopback, 16);
            uint32_t pl2 = htonl(12);
            memcpy(pseudo2 + 32, &pl2, 4);
            pseudo2[39] = IPPROTO_ICMPV6;
            memcpy(pseudo2 + 40, gmem + 6400, 12);
            if (test_csum16(pseudo2, sizeof pseudo2) == 0) {
              uint16_t rid = 0, rseq = 0;
              memcpy(&rid, gmem + 6404, 2);
              memcpy(&rseq, gmem + 6406, 2);
              if (rseq == htons(0x00b1) && rid == htons(0x1122)) got6a = true;
              if (rseq == htons(0x00b2) && rid == htons(0x3344)) got6b = true;
            }
          }
        }
        check("pipelined ICMPv6 Echo Replies restore distinct guest IDs across MSG_PEEK and recvfrom",
              s6a.err == 0 && s6b.err == 0 && peek6_ok && got6a && got6b);
      }

      trap::net_fd_closed(icmp6_dup);
      close(icmp6_dup);
      trap::net_fd_closed(icmp6_fd);
      close(icmp6_fd);
    }
  }

  // TCP listening sockets stay confined to loopback regardless of executable path casing.
  auto probe_bind_dev = [](const char* exe, char* out_dev, size_t cap) -> bool {
    snprintf(g_exe_path, sizeof g_exe_path, "%s", exe);
    int fd = static_cast<int>(call(B_socket, {2, SOCK_STREAM, 0}).v0);
    if (fd < 0) return false;
    darwin_in(kAddr, 0, htonl(INADDR_LOOPBACK));
    if (call(B_bind, {static_cast<uint64_t>(fd), G(kAddr), 16}).err != 0) {
      close(fd);
      return false;
    }
    *P<uint32_t>(kLen) = 16;
    if (call(B_getsockname, {static_cast<uint64_t>(fd), G(kAddr), G(kLen)}).err != 0) {
      close(fd);
      return false;
    }
    uint16_t p = 0;
    memcpy(&p, gmem + kAddr + 2, sizeof p);
    if (call(B_listen, {static_cast<uint64_t>(fd), 4}).err != 0) {
      close(fd);
      return false;
    }
    socklen_t dlen = static_cast<socklen_t>(cap);
    if (getsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, out_dev, &dlen) != 0) out_dev[0] = 0;
    int c = static_cast<int>(call(B_socket, {2, SOCK_STREAM, 0}).v0);
    darwin_in(kAddr, p, htonl(INADDR_LOOPBACK));
    bool ok = c >= 0 && call(B_connect, {static_cast<uint64_t>(c), G(kAddr), 16}).err == 0;
    *P<uint32_t>(kLen) = 16;
    trap::Sys ar = ok ? call(B_accept, {static_cast<uint64_t>(fd), G(kPeer), G(kLen)}) : trap::Sys::fail(-1);
    ok = ok && ar.err == 0;
    if (ar.err == 0) close(static_cast<int>(ar.v0));
    if (c >= 0) close(c);
    close(fd);
    return ok;
  };
  char sys_dev[16] = {}, cap_dev[16] = {}, lower_dev[16] = {};
  check("system listener bind/accept", probe_bind_dev("/usr/libexec/lockdownd", sys_dev, sizeof sys_dev));
  check("app listener (Containers) loopback isolation matches system",
        probe_bind_dev("/private/var/Containers/Bundle/Application/TEST/App.app/App", cap_dev, sizeof cap_dev) &&
            strcmp(sys_dev, cap_dev) == 0);
  check("app listener (lowercase) loopback isolation matches system",
        probe_bind_dev("/var/containers/Bundle/Application/TEST/App.app/App", lower_dev, sizeof lower_dev) &&
            strcmp(sys_dev, lower_dev) == 0);

  // connectx sends non-empty iov data and reports the exact byte count.
  {
    int udp_srv = socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in saddr{};
    saddr.sin_family = AF_INET;
    saddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t slen = sizeof saddr;
    bool srv_ok = udp_srv >= 0 && bind(udp_srv, reinterpret_cast<sockaddr*>(&saddr), sizeof saddr) == 0 &&
                  getsockname(udp_srv, reinterpret_cast<sockaddr*>(&saddr), &slen) == 0;
    check("udp server for connectx", srv_ok);
    if (srv_ok) {
      int ucli = static_cast<int>(call(B_socket, {2, SOCK_DGRAM, 0}).v0);
      darwin_in(kAddr, saddr.sin_port, htonl(INADDR_LOOPBACK));
      struct Endpoints {
        uint32_t srcif;
        uint64_t src;
        uint32_t src_len;
        uint64_t dst;
        uint32_t dst_len;
      };
      *P<Endpoints>(kPeer) = {0, 0, 0, G(kAddr), 16};
      memcpy(gmem + kData, "hello", 5);
      *P<iovec>(kData + 64) = {gmem + kData, 5};
      *P<size_t>(kLen) = 0;
      trap::Sys cr = call(B_connectx, {static_cast<uint64_t>(ucli), G(kPeer), 0, 0,
                                       G(kData + 64), 1, G(kLen), 0});
      bool ok = cr.err == 0 && *P<size_t>(kLen) == 5;
      char rx[16] = {};
      ssize_t rn = -1;
      if (ok) {
        pollfd pfd{udp_srv, POLLIN, 0};
        if (poll(&pfd, 1, 1000) == 1) rn = recv(udp_srv, rx, sizeof rx, 0);
      }
      check("connectx delivers non-empty iov payload",
            ok && rn == 5 && memcmp(rx, "hello", 5) == 0);
      if (ucli >= 0) close(ucli);
    }
    if (udp_srv >= 0) close(udp_srv);
  }

  // Conflicting UDP port 5353 bind fails with EADDRINUSE instead of falling back to port 0.
  {
    int holder = socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in haddr{};
    haddr.sin_family = AF_INET;
    haddr.sin_port = htons(5353);
    haddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    errno = 0;
    bool exclusive = holder >= 0 && bind(holder, reinterpret_cast<sockaddr*>(&haddr), sizeof haddr) == 0;
    bool external = !exclusive && holder >= 0 && errno == EADDRINUSE;
    if (exclusive || external) {
      int guest_mdns = static_cast<int>(call(B_socket, {2, SOCK_DGRAM, 0}).v0);
      darwin_in(kAddr, htons(5353), htonl(INADDR_LOOPBACK));
      trap::Sys br = call(B_bind, {static_cast<uint64_t>(guest_mdns), G(kAddr), 16});
      if (exclusive) {
        check("conflicting port 5353 bind returns EADDRINUSE", br.err == darwin::err(EADDRINUSE));
      } else {
        bool shared_on_5353 = false;
        if (br.err == 0) {
          sockaddr_in bound{};
          socklen_t blen = sizeof bound;
          shared_on_5353 = getsockname(guest_mdns, reinterpret_cast<sockaddr*>(&bound), &blen) == 0 &&
                           bound.sin_port == htons(5353);
        }
        check("external port 5353 keeps port 5353 or returns EADDRINUSE",
              br.err == darwin::err(EADDRINUSE) || shared_on_5353);
      }
      if (guest_mdns >= 0) close(guest_mdns);
    }
    if (holder >= 0) close(holder);
  }

  if (failures) {
    fprintf(stderr, "socktest: %d failed\n", failures);
    return 1;
  }
  printf("socktest: all ok\n");
  return 0;
}
