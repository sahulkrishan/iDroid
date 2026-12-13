// SPDX-License-Identifier: GPL-3.0-or-later

// Darwin Internet sockets and Network.framework's network path queries.
#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/tcp.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "commpage.h"
#include "darwin.h"
#include "gen/trap_names.inc"
#include "identity.h"
#include "kevent.h"
#include "log.h"
#include "proc.h"
#include "torch.h"
#include "memobj.h"
#include "path.h"
#include "shm.h"
#include "trap.h"
#include "vm.h"
#include "wifi.h"

namespace idroid { extern char g_exe_path[1024]; }

namespace idroid::trap {
bool net_lo_reconnect(int fd);
bool net_ctl_fd(int fd);
Sys net_ctl_write(int fd, const void* buf, size_t len);
namespace {
using namespace idroid::gen;
namespace d = idroid::darwin;

template <typename T>
T* gp(uint64_t addr) { return reinterpret_cast<T*>(addr); }
Sys host(long r) { return r < 0 ? Sys::fail(d::err(errno)) : Sys::ok(static_cast<uint64_t>(r)); }

constexpr uint32_t kInterfaceIndex = 4;
constexpr int kIpOutIf = 0x25e0;

// A connected datagram socket addressed to itself carries PF_ROUTE acknowledgements.
// Linux allocates its unique local address (autobind). Its queue and address therefore
// follow the socket through dup and fork without another descriptor to close or inherit.
std::atomic<bool> g_has_routes{false};

Sys open_route_socket(int type) {
  if (type != SOCK_RAW) return Sys::fail(d::err(EPROTOTYPE));
  int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
  if (fd < 0) return host(fd);
  sockaddr_un name{};
  name.sun_family = AF_UNIX;
  sockaddr* addr = reinterpret_cast<sockaddr*>(&name);
  socklen_t len = sizeof name;
  if (bind(fd, addr, offsetof(sockaddr_un, sun_path)) || getsockname(fd, addr, &len) || connect(fd, addr, len)) {
    int e = errno;
    close(fd);
    return Sys::fail(d::err(e));
  }
  g_has_routes = true;
  return Sys::ok(fd);
}

// Tracks PF_SYSTEM control socketpairs: inert controls use non-blocking sends so their
// unread peer buffer never stalls, while com.apple.network.statistics (id 2) answers
// Darwin ntstat queries on the peer end.
constexpr int kInertBits = 1024;
constexpr uint32_t kNstatCtlId = 2;
std::atomic<uint64_t> g_inert_ctl[kInertBits / 64];

struct NstatWatch {
  uint32_t provider = 0;
  uint64_t filter = 0;
  int32_t target_pid = 0;
};

struct CtlSocket {
  int fd = -1;
  int peer = -1;
  uint32_t ctl_id = 0;
  std::vector<NstatWatch> watches;
  std::vector<uint64_t> announced;
  std::vector<uint64_t> removed;
};

std::mutex g_ctl_lock;
std::vector<CtlSocket> g_ctl_sockets;
std::atomic<bool> g_has_nstat{false};

void set_inert_ctl(int fd, bool v) {
  if (fd < 0 || fd >= kInertBits) return;
  uint64_t bit = 1ull << (fd & 63);
  if (v) g_inert_ctl[fd >> 6].fetch_or(bit, std::memory_order_relaxed);
  else g_inert_ctl[fd >> 6].fetch_and(~bit, std::memory_order_relaxed);
}

bool is_inert_ctl(int fd) {
  return fd >= 0 && fd < kInertBits &&
         (g_inert_ctl[fd >> 6].load(std::memory_order_relaxed) & (1ull << (fd & 63))) != 0;
}

enum IpRxBit : uint8_t { kRxPktInfo = 1, kRxRecvIf = 2, kRxRecvDstAddr = 4 };
std::atomic<uint8_t> g_ip_rx[kInertBits];

void clear_ip_rx(int fd) {
  if (fd >= 0 && fd < kInertBits) g_ip_rx[fd].store(0, std::memory_order_relaxed);
}

void set_ip_rx(int fd, uint8_t bit, bool on) {
  if (fd < 0 || fd >= kInertBits) return;
  if (on) g_ip_rx[fd].fetch_or(bit, std::memory_order_relaxed);
  else g_ip_rx[fd].fetch_and(static_cast<uint8_t>(~bit), std::memory_order_relaxed);
}

uint8_t get_ip_rx(int fd) {
  return (fd >= 0 && fd < kInertBits) ? g_ip_rx[fd].load(std::memory_order_relaxed) : 0;
}

void ctl_register(int fd, int peer) {
  std::lock_guard<std::mutex> lock(g_ctl_lock);
  for (auto& s : g_ctl_sockets) {
    if (s.fd == fd) {
      if (s.peer >= 0 && s.peer != peer) close(s.peer);
      s = CtlSocket{fd, peer, 0, {}, {}, {}};
      return;
    }
  }
  g_ctl_sockets.push_back(CtlSocket{fd, peer, 0, {}, {}, {}});
}

void ctl_connect(int fd, uint32_t ctl_id) {
  std::lock_guard<std::mutex> lock(g_ctl_lock);
  for (auto& s : g_ctl_sockets) {
    if (s.fd == fd) {
      s.ctl_id = ctl_id;
      if (ctl_id == kNstatCtlId) {
        int buf = 512 * 1024;
        setsockopt(s.fd, SOL_SOCKET, SO_RCVBUF, &buf, sizeof buf);
        setsockopt(s.peer, SOL_SOCKET, SO_SNDBUF, &buf, sizeof buf);
        g_has_nstat.store(true, std::memory_order_release);
      }
      return;
    }
  }
}

void ctl_close(int fd) {
  std::lock_guard<std::mutex> lock(g_ctl_lock);
  for (size_t i = 0; i < g_ctl_sockets.size(); ++i) {
    if (g_ctl_sockets[i].fd == fd) {
      if (g_ctl_sockets[i].peer >= 0) close(g_ctl_sockets[i].peer);
      g_ctl_sockets.erase(g_ctl_sockets.begin() + i);
      break;
    }
  }
  bool any = false;
  for (const auto& s : g_ctl_sockets)
    if (s.ctl_id == kNstatCtlId) { any = true; break; }
  g_has_nstat.store(any, std::memory_order_release);
}

// Darwin ntstat wire protocol layouts and message identifiers, from XNU bsd/net/ntstat.h.
// TcpDesc::tail_pad[32] is locally inferred padding to cover fields added to
// nstat_tcp_descriptor in macOS 27 (xnu-13432) so NetworkStatistics.framework accepts the record.
namespace ntstat {

struct Hdr {
  uint64_t context;
  uint32_t type;
  uint16_t length;
  uint16_t flags;
};
static_assert(sizeof(Hdr) == 16);

struct Counts {
  uint64_t rxpackets, rxbytes, txpackets, txbytes;
  uint64_t cell_rxbytes, cell_txbytes, wifi_rxbytes, wifi_txbytes, wired_rxbytes, wired_txbytes;
  uint32_t rxdup, rxooo, txretrans, conn_att, conn_succ, min_rtt, avg_rtt, var_rtt;
};
static_assert(sizeof(Counts) == 112);

struct ActivityBitmap {
  uint64_t start;
  uint64_t bitmap[2];
};
static_assert(sizeof(ActivityBitmap) == 24);

struct TrafficStats {
  uint64_t rxpackets, rxbytes, txpackets, txbytes;
  ActivityBitmap bitmap;
};
static_assert(sizeof(TrafficStats) == 56);

struct DetailedCounts {
  TrafficStats media[7];  // total, cell, wifi_infra, wifi_non_infra, wired, bt, alt
  uint64_t rxdup, rxooo, txretrans;
  uint32_t min_rtt, avg_rtt, var_rtt, xtra_flags;
  uint8_t xtra_uuid[16];
};
static_assert(sizeof(DetailedCounts) == 448);

struct TcpDesc {
  uint64_t upid, eupid, start_timestamp, timestamp, rx_transfer_size, tx_transfer_size;
  ActivityBitmap activity_bitmap;
  uint32_t ifindex, state;
  uint32_t sndbufsize, sndbufused, rcvbufsize, rcvbufused;
  uint32_t txunacked, txwindow, txcwindow, traffic_class, traffic_mgt_flags;
  uint32_t pid, epid;
  uint8_t local[28];
  uint8_t remote[28];
  char cc_algo[16];
  char pname[64];
  uint8_t uuid[16], euuid[16], vuuid[16], fuuid[16];
  uint32_t persona_id, uid, connstatus, ifnet_properties;
  uint8_t fallback_mode, reserved[3];
  uint8_t tail_pad[32];  // accommodate newer Darwin nstat_tcp_descriptor trailing fields
};
static_assert(sizeof(TcpDesc) == 376);

struct UdpDesc {
  uint64_t upid, eupid, start_timestamp, timestamp;
  ActivityBitmap activity_bitmap;
  uint8_t local[28];
  uint8_t remote[28];
  uint32_t ifindex;
  uint32_t rcvbufsize, rcvbufused, traffic_class;
  uint32_t pid;
  char pname[64];
  uint32_t epid;
  uint8_t uuid[16], euuid[16], vuuid[16], fuuid[16];
  uint32_t persona_id, uid, ifnet_properties;
  uint8_t fallback_mode, reserved[3];
};
static_assert(sizeof(UdpDesc) == 280);

struct MsgAdded {
  Hdr hdr;
  uint64_t srcref;
  uint32_t provider;
  uint8_t reserved[4];
};
static_assert(sizeof(MsgAdded) == 32);

struct MsgRemoved {
  Hdr hdr;
  uint64_t srcref;
};
static_assert(sizeof(MsgRemoved) == 24);

struct MsgCounts {
  Hdr hdr;
  uint64_t srcref;
  uint64_t event_flags;
  Counts counts;
};
static_assert(sizeof(MsgCounts) == 144);

struct MsgDescHdr {
  Hdr hdr;
  uint64_t srcref;
  uint64_t event_flags;
  uint32_t provider;
  uint8_t reserved[4];
};
static_assert(sizeof(MsgDescHdr) == 40);

struct MsgUpdateHdr {
  Hdr hdr;
  uint64_t srcref;
  uint64_t event_flags;
  Counts counts;
  uint32_t provider;
  uint8_t reserved[4];
};
static_assert(sizeof(MsgUpdateHdr) == 152);

struct MsgDetailsHdr {
  Hdr hdr;
  uint64_t srcref;
  uint64_t event_flags;
  DetailedCounts counts;
  uint32_t provider;
  uint8_t reserved[4];
};
static_assert(sizeof(MsgDetailsHdr) == 488);

constexpr uint32_t kWifiNonLocal = 0x00000008u | 0x00001000u | 0x00010000u;  // WIFI | NON_LOCAL | WIFI_INFRA
constexpr uint64_t kSrcRefAll = ~0ull;

uint64_t make_srcref(uint32_t provider, int32_t pid) {
  return (static_cast<uint64_t>(provider) << 32) | static_cast<uint32_t>(pid);
}

void send_pkt(int peer, const void* data, size_t len) {
  if (peer >= 0 && len > 0) send(peer, data, len, MSG_DONTWAIT | MSG_NOSIGNAL);
}

void send_success(int peer, uint64_t ctx) {
  Hdr h{ctx, 0 /*NSTAT_MSG_TYPE_SUCCESS*/, sizeof(Hdr), 0};
  send_pkt(peer, &h, sizeof h);
}

void fill_counts(Counts& c, uint64_t rxb, uint64_t txb, uint64_t rxp, uint64_t txp) {
  c = {};
  c.rxpackets = rxp;
  c.rxbytes = rxb;
  c.txpackets = txp;
  c.txbytes = txb;
  c.wifi_rxbytes = rxb;
  c.wifi_txbytes = txb;
}

void fill_detailed(DetailedCounts& d, uint64_t rxb, uint64_t txb, uint64_t rxp, uint64_t txp) {
  d = {};
  auto set = [&](TrafficStats& ts) {
    ts.rxpackets = rxp;
    ts.rxbytes = rxb;
    ts.txpackets = txp;
    ts.txbytes = txb;
  };
  set(d.media[0]);  // ms_total
  set(d.media[2]);  // ms_wifi_infra
}

void fill_sockaddr_in(uint8_t (&dst)[28], uint32_t ip_be, uint16_t port_be) {
  memset(dst, 0, sizeof dst);
  dst[0] = 16;
  dst[1] = 2;  // AF_INET
  memcpy(dst + 2, &port_be, 2);
  memcpy(dst + 4, &ip_be, 4);
}

void fill_tcp_desc(TcpDesc& d, const proc::NetSnapshot& s) {
  d = {};
  uint64_t now = commpage::absolute_time();
  d.upid = static_cast<uint64_t>(s.pid);
  d.eupid = d.upid;
  d.start_timestamp = proc::start_abstime_of(s.pid);
  d.timestamp = now;
  d.ifindex = kInterfaceIndex;
  d.state = 0;  // unspecified aggregate state
  d.pid = static_cast<uint32_t>(s.pid);
  d.epid = d.pid;
  // Per-process aggregates have no single endpoint; report unspecified AF_INET addresses.
  fill_sockaddr_in(d.local, 0, 0);
  fill_sockaddr_in(d.remote, 0, 0);
  snprintf(d.pname, sizeof d.pname, "%s", s.comm);
  d.uid = s.uid;
  d.ifnet_properties = kWifiNonLocal;
}

void fill_udp_desc(UdpDesc& d, const proc::NetSnapshot& s) {
  d = {};
  uint64_t now = commpage::absolute_time();
  d.upid = static_cast<uint64_t>(s.pid);
  d.eupid = d.upid;
  d.start_timestamp = proc::start_abstime_of(s.pid);
  d.timestamp = now;
  fill_sockaddr_in(d.local, 0, 0);
  fill_sockaddr_in(d.remote, 0, 0);
  d.ifindex = kInterfaceIndex;
  d.pid = static_cast<uint32_t>(s.pid);
  snprintf(d.pname, sizeof d.pname, "%s", s.comm);
  d.epid = d.pid;
  d.uid = s.uid;
  d.ifnet_properties = kWifiNonLocal;
}

bool is_announced(const CtlSocket& s, uint64_t ref) {
  return std::find(s.announced.begin(), s.announced.end(), ref) != s.announced.end();
}

bool is_removed(const CtlSocket& s, uint64_t ref) {
  return std::find(s.removed.begin(), s.removed.end(), ref) != s.removed.end();
}

void ensure_announced(CtlSocket& s, uint32_t provider, uint64_t filter, uint64_t ref) {
  if (is_announced(s, ref)) return;
  s.announced.push_back(ref);
  if (filter & 0x0000000000100000ull /*NSTAT_FILTER_SUPPRESS_SRC_ADDED*/) return;
  MsgAdded msg{};
  msg.hdr = {0, 10001 /*NSTAT_MSG_TYPE_SRC_ADDED*/, sizeof msg, 0};
  msg.srcref = ref;
  msg.provider = provider;
  send_pkt(s.peer, &msg, sizeof msg);
}

void emit_source(int peer, uint32_t reply_type, uint64_t ctx, uint32_t provider,
                 const proc::NetSnapshot& sn) {
  bool tcp = (provider == 2);
  uint64_t rxb = tcp ? sn.tcp_rx_bytes : sn.udp_rx_bytes;
  uint64_t txb = tcp ? sn.tcp_tx_bytes : sn.udp_tx_bytes;
  uint64_t rxp = tcp ? sn.tcp_rx_packets : sn.udp_rx_packets;
  uint64_t txp = tcp ? sn.tcp_tx_packets : sn.udp_tx_packets;
  uint64_t ref = make_srcref(provider, sn.pid);

  if (reply_type == 10004 /*SRC_COUNTS*/) {
    MsgCounts msg{};
    msg.hdr = {ctx, 10004, sizeof msg, 0};
    msg.srcref = ref;
    fill_counts(msg.counts, rxb, txb, rxp, txp);
    send_pkt(peer, &msg, sizeof msg);
    return;
  }
  uint8_t buf[sizeof(MsgDetailsHdr) + sizeof(TcpDesc)] = {};
  size_t hsz = 0;
  if (reply_type == 10003 /*SRC_DESC*/) {
    MsgDescHdr h{};
    h.srcref = ref;
    h.provider = provider;
    hsz = sizeof h;
    memcpy(buf, &h, hsz);
  } else if (reply_type == 10006 /*SRC_UPDATE*/) {
    MsgUpdateHdr h{};
    h.srcref = ref;
    h.provider = provider;
    fill_counts(h.counts, rxb, txb, rxp, txp);
    hsz = sizeof h;
    memcpy(buf, &h, hsz);
  } else if (reply_type == 10008 /*SRC_DETAILS*/) {
    MsgDetailsHdr h{};
    h.srcref = ref;
    h.provider = provider;
    fill_detailed(h.counts, rxb, txb, rxp, txp);
    hsz = sizeof h;
    memcpy(buf, &h, hsz);
  } else {
    return;
  }
  size_t dsz = tcp ? sizeof(TcpDesc) : sizeof(UdpDesc);
  if (tcp) {
    TcpDesc td{};
    fill_tcp_desc(td, sn);
    memcpy(buf + hsz, &td, dsz);
  } else {
    UdpDesc ud{};
    fill_udp_desc(ud, sn);
    memcpy(buf + hsz, &ud, dsz);
  }
  Hdr hdr{ctx, reply_type, static_cast<uint16_t>(hsz + dsz), 0};
  memcpy(buf, &hdr, sizeof hdr);
  send_pkt(peer, buf, hsz + dsz);
}

void handle_message(CtlSocket& s, const uint8_t* data, size_t len) {
  if (len < sizeof(Hdr)) return;
  Hdr hdr{};
  memcpy(&hdr, data, sizeof hdr);
  const bool self_only = identity::ios() && proc::cred().euid != 0;
  const int32_t self_pid = proc::self_pid();

  auto snapshot_all = [&]() {
    std::vector<proc::NetSnapshot> snaps(proc::kMaxProcs);
    int n = proc::snapshot_net(snaps.data(), proc::kMaxProcs);
    snaps.resize(n);
    return snaps;
  };

  auto matches = [&](const NstatWatch& w, const proc::NetSnapshot& sn) {
    if (self_only && sn.pid != self_pid) return false;
    if (w.target_pid > 0 && sn.pid != w.target_pid) return false;
    if (is_removed(s, make_srcref(w.provider, sn.pid))) return false;
    if (w.provider == 2) return (sn.tcp_rx_bytes | sn.tcp_tx_bytes) != 0;
    if (w.provider == 4) return (sn.udp_rx_bytes | sn.udp_tx_bytes) != 0;
    return false;
  };

  switch (hdr.type) {
    case 1002: {  // NSTAT_MSG_TYPE_ADD_ALL_SRCS
      if (len < 36) break;
      uint64_t filter = 0;
      uint32_t provider = 0;
      int32_t target_pid = 0;
      memcpy(&filter, data + 16, 8);
      memcpy(&provider, data + 32, 4);
      if (len >= 40) memcpy(&target_pid, data + 36, 4);
      if (provider == 2 || provider == 4) {
        std::erase_if(s.removed, [provider](uint64_t ref) { return (ref >> 32) == provider; });
        bool dup = false;
        for (auto& w : s.watches) {
          if (w.provider == provider) {
            w.filter = filter;
            w.target_pid = target_pid;
            dup = true;
            break;
          }
        }
        if (!dup) s.watches.push_back(NstatWatch{provider, filter, target_pid});
        auto snaps = snapshot_all();
        for (const auto& sn : snaps) {
          if (!matches(NstatWatch{provider, filter, target_pid}, sn)) continue;
          uint64_t ref = make_srcref(provider, sn.pid);
          ensure_announced(s, provider, filter, ref);
        }
      }
      if (hdr.context) send_success(s.peer, hdr.context);
      break;
    }
    case 1003: {  // NSTAT_MSG_TYPE_REM_SRC
      if (len >= 24) {
        uint64_t ref = 0;
        memcpy(&ref, data + 16, 8);
        std::erase(s.announced, ref);
        if (!is_removed(s, ref)) s.removed.push_back(ref);
        MsgRemoved rem{{0, 10002, sizeof rem, 0}, ref};
        send_pkt(s.peer, &rem, sizeof rem);
      }
      if (hdr.context) send_success(s.peer, hdr.context);
      break;
    }
    case 1004:  // NSTAT_MSG_TYPE_QUERY_SRC
    case 1005:  // NSTAT_MSG_TYPE_GET_SRC_DESC
    case 1007:  // NSTAT_MSG_TYPE_GET_UPDATE
    case 1009: {  // NSTAT_MSG_TYPE_GET_DETAILS
      if (len < 24) break;
      uint64_t srcref = 0;
      memcpy(&srcref, data + 16, 8);
      uint32_t rtype = hdr.type == 1004 ? 10004 : hdr.type == 1005 ? 10003 : hdr.type == 1007 ? 10006 : 10008;
      auto snaps = snapshot_all();
      if (srcref == kSrcRefAll) {
        for (const auto& w : s.watches) {
          for (const auto& sn : snaps) {
            if (!matches(w, sn)) continue;
            uint64_t ref = make_srcref(w.provider, sn.pid);
            ensure_announced(s, w.provider, w.filter, ref);
            emit_source(s.peer, rtype, 0, w.provider, sn);
          }
        }
        if (hdr.context) send_success(s.peer, hdr.context);
      } else {
        uint32_t prov = static_cast<uint32_t>(srcref >> 32);
        int32_t pid = static_cast<int32_t>(srcref & 0xffffffffu);
        bool sent_one = false;
        if ((!self_only || pid == self_pid) && !is_removed(s, srcref)) {
          for (const auto& sn : snaps) {
            if (sn.pid == pid && (prov == 2 || prov == 4)) {
              emit_source(s.peer, rtype, hdr.context, prov, sn);
              sent_one = true;
              break;
            }
          }
        }
        if (!sent_one && hdr.context) send_success(s.peer, hdr.context);
      }
      break;
    }
    case 1008: {  // NSTAT_MSG_TYPE_SUBSCRIBE_SYSINFO
      if (hdr.context) send_success(s.peer, hdr.context);
      break;
    }
    default:
      if (hdr.context) send_success(s.peer, hdr.context);
      break;
  }
}

}  // namespace ntstat

// Local datagram sockets. Darwin puts a datagram straight into its receiver's buffer: where
// that is full, the send fails at once with ENOBUFS, blocking socket or not (the datagram is
// dropped); Linux's blocks. launchd logs into the syslog socket it holds for logd before
// logd runs: on Linux it would wait there for ever. Asked of the socket itself, as a
// descriptor can be duplicated, passed or replaced in ways a table here would miss.
bool local_dgram(int fd) {
  int v = 0;
  socklen_t n = sizeof v;
  if (getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &v, &n) != 0 || v != AF_UNIX) return false;
  n = sizeof v;
  return getsockopt(fd, SOL_SOCKET, SO_TYPE, &v, &n) == 0 && v == SOCK_DGRAM;
}

// A send's result: a full local datagram receiver is ENOBUFS (local_dgram()).
Sys sent(bool dgram, long r) {
  if (r < 0 && errno == EAGAIN && dgram) return Sys::fail(d::err(ENOBUFS));
  return host(r);
}

bool fill_random(uint8_t* dst, size_t n) {
  uint8_t tmp[16];
  if (n > sizeof tmp) return false;
  size_t got = 0;
  while (got < n) {
    ssize_t r = getrandom(tmp + got, n - got, 0);
    if (r < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    got += static_cast<size_t>(r);
  }
  memcpy(dst, tmp, n);
  return true;
}

// Darwin's sockaddr_un: length and family bytes, then a path of up to 104 bytes.
constexpr uint32_t kDarwinUnixPath = 104;
constexpr uint32_t kDarwinUnixSize = 2 + kDarwinUnixPath;
// The largest address a guest buffer receives (sockaddr_un; sockaddr_in6 is 28 bytes).
constexpr uint32_t kAddressMax = kDarwinUnixSize;

// Privileged loopback datagram ports. An iPhone's 127.0.0.1 is reachable from the device
// alone, and its root may bind any port. Android's loopback is shared by every app on the
// phone, and an app may not bind a port below 1024 (ip_unprivileged_port_start). So a guest
// UDP socket bound to 127.0.0.1 at a port below 1024 is a local datagram socket named
// <shm dir>/udp<port>, which no other app can reach (the app's data directory is its own) and
// which is this boot's alone (path::shm_dir, which a boot empties and --scratch moves). A UDP
// socket that sends or connects to such a port becomes one too, whether or not the port has
// a server yet, with a name of its own for the answers; a datagram for a port that has no
// server is dropped, as UDP's. Every address given back to the guest for these reads
// 127.0.0.1:<port>. Other loopback addresses and ports stay the host's. (A resolver at
// 127.0.0.1:53 for mDNSResponder, #210.)
constexpr char kLoPrefix[] = "/udp";
constexpr uint32_t kLoPrivileged = 1024;
constexpr uint32_t kLoopback = 0x7f000001;

// Where the parent would leave too little room even for one of the reply ports, use
// its directory descriptor (as read_local does). The /./ distinguishes the returned
// address from a guest Unix socket. No descriptor number needs to agree across processes.
struct LoDir {
  int fd = -1;
  ~LoDir() { if (fd >= 0) close(fd); }
};

bool lo_name(uint32_t port, sockaddr_un* un, socklen_t* len, LoDir& dir) {
  un->sun_family = AF_UNIX;
  int n;
  if (strlen(path::shm_dir()) + sizeof kLoPrefix + 5 <= sizeof un->sun_path) {
    n = snprintf(un->sun_path, sizeof un->sun_path, "%s%s%u", path::shm_dir(), kLoPrefix, port);
  } else {
    if (dir.fd < 0) dir.fd = open(path::shm_dir(), O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (dir.fd < 0) return false;
    n = snprintf(un->sun_path, sizeof un->sun_path, "/proc/self/fd/%d/.%s%u", dir.fd, kLoPrefix, port);
  }
  if (n < 0 || static_cast<size_t>(n) >= sizeof un->sun_path) { errno = ENAMETOOLONG; return false; }
  *len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + n + 1);
  return true;
}

// The port a host local socket name stands for, or -1 where it is not one of these.
int lo_port(const char* name, size_t room) {
  std::string_view p(name, strnlen(name, room));
  std::string_view dir(path::shm_dir()), prefix(kLoPrefix);
  if (p.starts_with(dir)) {
    p.remove_prefix(dir.size());
  } else {
    constexpr std::string_view fds = "/proc/self/fd/";
    if (!p.starts_with(fds)) return -1;
    p.remove_prefix(fds.size());
    size_t digits = p.find_first_not_of("0123456789");
    if (!digits || digits == p.npos || p.substr(digits, 2) != "/.") return -1;
    p.remove_prefix(digits + 2);
  }
  if (!p.starts_with(prefix) || p.size() == prefix.size()) return -1;
  p.remove_prefix(prefix.size());
  uint32_t port = 0;
  for (char c : p) {
    if (c < '0' || c > '9' || (port = port * 10 + (c - '0')) > 65535) return -1;
  }
  return static_cast<int>(port);
}

// The port of a socket made into one of these, or -1.
int lo_bound_port(int fd) {
  sockaddr_un un{};
  socklen_t len = sizeof un;
  if (getsockname(fd, reinterpret_cast<sockaddr*>(&un), &len) != 0 || un.sun_family != AF_UNIX) return -1;
  return lo_port(un.sun_path, len > offsetof(sockaddr_un, sun_path) ? len - offsetof(sockaddr_un, sun_path) : 0);
}

bool inet_udp(int fd) {
  int v = 0;
  socklen_t n = sizeof v;
  if (getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &v, &n) != 0 || v != AF_INET) return false;
  n = sizeof v;
  return getsockopt(fd, SOL_SOCKET, SO_TYPE, &v, &n) == 0 && v == SOCK_DGRAM;
}

// A name left by a socket that is gone: nothing answers a connect to it.
bool lo_stale(const sockaddr_un& un, socklen_t len) {
  int probe = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  bool stale = probe >= 0 && connect(probe, reinterpret_cast<const sockaddr*>(&un), len) != 0 &&
               errno == ECONNREFUSED;
  if (probe >= 0) close(probe);
  return stale;
}

// A private port has one bound socket, even across dup. Linux forgets a connected
// Unix datagram peer when it closes. Keep the destination by local port for the
// next send (inherited on fork, with no lock to inherit from another thread).
std::atomic<uint16_t> g_lo_peers[65536]{};
std::atomic<bool> g_has_loopback{false};

// Puts a local datagram socket named for `port` (0: a free one above 49151) in fd's place,
// keeping its descriptor flags and status and its time limits. Returns 0 or a Darwin errno.
int lo_convert(int fd, uint32_t port) {
  if (mkdir(path::shm_dir(), 0777) != 0 && errno != EEXIST) return d::err(errno);
  int s = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (s < 0) return d::err(errno);
  for (int opt : {SO_RCVTIMEO, SO_SNDTIMEO}) {
    timeval limit{};
    socklen_t n = sizeof limit;
    if (getsockopt(fd, SOL_SOCKET, opt, &limit, &n) == 0) setsockopt(s, SOL_SOCKET, opt, &limit, n);
  }
  LoDir dir;
  sockaddr_un un{};
  socklen_t len = 0;
  uint32_t bound = 0;
  int error = EADDRINUSE;
  for (int attempt = 0; attempt < 64 && !bound; ++attempt) {
    uint32_t p = port;
    if (!p) {
      uint16_t r = 0;
      if (getrandom(&r, sizeof r, 0) != sizeof r) r = static_cast<uint16_t>(attempt * 977);
      p = 49152 + r % 16384;
    }
    if (!lo_name(p, &un, &len, dir)) { error = errno; break; }
    if (bind(s, reinterpret_cast<sockaddr*>(&un), len) == 0) { bound = p; break; }
    if ((error = errno) != EADDRINUSE) break;
    if (lo_stale(un, len) && unlink(un.sun_path) == 0 && bind(s, reinterpret_cast<sockaddr*>(&un), len) == 0) {
      bound = p;
      break;
    }
    if (port) break;
  }
  if (!bound) {
    close(s);
    return d::err(error);
  }
  // The process's other descriptors for the socket (dup before its first datagram) are
  // the new socket too, as they share one socket under Darwin. (Another process's, after a
  // fork, keep the old one.)
  std::vector<int> aliases;
  struct stat old{};
  if (fstat(fd, &old) != 0) {
    int e = errno;
    unlink(un.sun_path);
    close(s);
    return d::err(e);
  }
  {
    if (DIR* dir = opendir("/proc/self/fd")) {
      while (dirent* e = readdir(dir)) {
        int other = atoi(e->d_name);
        struct stat st{};
        if (e->d_name[0] == '.' || other == fd || other == dirfd(dir) || other == s) continue;
        if (fstat(other, &st) == 0 && st.st_ino == old.st_ino && st.st_dev == old.st_dev) aliases.push_back(other);
      }
      closedir(dir);
    }
  }
  int status = fcntl(fd, F_GETFL);
  // Set status before publishing any duplicate. Descriptor flags are per fd.
  if (status < 0 || ((status & O_NONBLOCK) && fcntl(s, F_SETFL, O_NONBLOCK) < 0)) {
    int e = errno;
    unlink(un.sun_path);
    close(s);
    return d::err(e);
  }
  g_lo_peers[bound] = 0;
  g_has_loopback = true;
  aliases.insert(aliases.begin(), fd);
  for (size_t i = 0; i < aliases.size(); ++i) {
    int flags = fcntl(aliases[i], F_GETFD);
    struct stat current{};
    bool same = flags >= 0 && !fstat(aliases[i], &current) &&
                current.st_dev == old.st_dev && current.st_ino == old.st_ino;
    if (!same || dup3(s, aliases[i], (flags & FD_CLOEXEC) ? O_CLOEXEC : 0) < 0) {
      if (i) continue;  // an alias closed meanwhile
      int e = same ? errno : EBADF;
      unlink(un.sun_path);
      close(s);
      return d::err(e);
    }
    kevent::fd_replaced(aliases[i]);
  }
  close(s);
  return 0;
}

// IPv4 and IPv6 have the same layout after Darwin's length and family bytes. A local
// (AF_UNIX) address names a guest path, which is the host path under the root.
struct Address {
  sockaddr_storage storage{};
  socklen_t len = sizeof storage;
  int dir = -1;  // a local address's directory, where its host path is too long (read_local)

  LoDir lo_dir;
  Address() = default;
  Address(const Address&) = delete;
  Address& operator=(const Address&) = delete;
  ~Address() {
    if (dir >= 0) close(dir);
  }

  sockaddr* ptr() { return reinterpret_cast<sockaddr*>(&storage); }

  // for_bind: the address a socket is bound to (a last symbolic link is not followed).
  int read(uint64_t addr, uint32_t size, bool for_bind = false) {
    if (size < 2) return d::EINVAL_;
    if (!vm::range_in_guest(addr, size)) return d::EFAULT_;
    auto* src = gp<uint8_t>(addr);
    if (src[1] == 1) return read_local(reinterpret_cast<const char*>(src + 2), size - 2, for_bind);
    int family = src[1] == 2 ? AF_INET : src[1] == 30 ? AF_INET6 : AF_UNSPEC;
    if (!family) return d::EAFNOSUPPORT_;
    len = family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6);
    if (size < len) return d::EINVAL_;
    memcpy(&storage, src, len);
    storage.ss_family = family;
    return 0;
  }

  // The guest path, resolved inside the root (symbolic links included; unlike other paths,
  // never to one of the host's device nodes): connect and send follow a last link to the
  // socket, bind does not, as Darwin's. Where the host path does not fit Linux's sun_path
  // (108 bytes, of which the root takes its share), the address names the socket through
  // its directory, held open while the address lives: /proc/self/fd/N/name.
  int read_local(const char* guest, uint32_t room, bool for_bind) {
    auto& un = reinterpret_cast<sockaddr_un&>(storage);
    un.sun_family = AF_UNIX;
    room = std::min(room, kDarwinUnixPath);
    size_t n = strnlen(guest, room);
    if (n == 0) {  // unnamed
      len = offsetof(sockaddr_un, sun_path);
      return 0;
    }
    char name[kDarwinUnixPath + 1];
    memcpy(name, guest, n);
    name[n] = 0;
    char ignored[path::kMax], resolved[path::kMax];
    if (int e = path::resolve(name, !for_bind, ignored, resolved)) return e;
    std::string host(path::root(), path::root_len());
    host += resolved;
    if (host.size() < sizeof un.sun_path) {
      memcpy(un.sun_path, host.c_str(), host.size() + 1);
      len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + host.size() + 1);
      return 0;
    }
    size_t slash = host.rfind('/');
    std::string parent = host.substr(0, slash ? slash : 1);
    dir = open(parent.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (dir < 0) return d::err(errno);
    int m = snprintf(un.sun_path, sizeof un.sun_path, "/proc/self/fd/%d/%s", dir,
                     host.c_str() + slash + 1);
    if (m < 0 || static_cast<size_t>(m) >= sizeof un.sun_path) return d::ENAMETOOLONG_;
    len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + m + 1);
    return 0;
  }

  void write(void* dst, uint32_t* size) {
    if (storage.ss_family == AF_UNIX) {
      const auto& un = reinterpret_cast<const sockaddr_un&>(storage);
      int port = lo_port(un.sun_path, len > offsetof(sockaddr_un, sun_path) ? len - offsetof(sockaddr_un, sun_path) : 0);
      if (port < 0) return write_local(dst, size);
      uint8_t in[16] = {16, 2, uint8_t(port >> 8), uint8_t(port), 127, 0, 0, 1};
      memcpy(dst, in, std::min(*size, 16u));
      *size = 16;
      return;
    }
    if (storage.ss_family != AF_INET && storage.ss_family != AF_INET6) {
      *size = 0;
      return;
    }
    uint8_t family = storage.ss_family == AF_INET ? 2 : 30;
    auto* bytes = reinterpret_cast<uint8_t*>(&storage);
    bytes[0] = len;
    bytes[1] = family;
    memcpy(dst, bytes, std::min(*size, len));
    *size = len;
  }

  // The guest's name for a host path under the root; outside it, unnamed, or named through
  // its directory (read_local), no path.
  void write_local(void* dst, uint32_t* size) {
    const auto& un = reinterpret_cast<const sockaddr_un&>(storage);
    uint8_t out[kDarwinUnixSize] = {};
    uint32_t n = 2;
    size_t have = len > offsetof(sockaddr_un, sun_path) ? len - offsetof(sockaddr_un, sun_path) : 0;
    std::string_view host(un.sun_path, strnlen(un.sun_path, have));
    std::string_view root(path::root(), path::root_len());
    if (!host.empty() && host.starts_with(root) &&
        (host.size() == root.size() || host[root.size()] == '/')) {
      std::string_view guest = host.substr(root.size());
      if (guest.empty()) guest = "/";
      if (guest.size() < kDarwinUnixPath) {
        memcpy(out + 2, guest.data(), guest.size());
        n = static_cast<uint32_t>(2 + guest.size() + 1);
      }
    }
    out[0] = static_cast<uint8_t>(n);
    out[1] = 1;
    memcpy(dst, out, std::min(*size, n));
    *size = n;
  }
};

// A datagram socket's bind, connect or send to `dst` on a private loopback port (lo_convert):
// makes the socket one where needed and dst its local name (an AF_UNIX address, lo_routed).
// *done: the bind is made. Returns 0 or a Darwin errno.
int lo_route(int fd, Address& dst, bool binding, bool* done) {
  *done = false;
  if (dst.storage.ss_family != AF_INET) return 0;
  const auto& in = reinterpret_cast<const sockaddr_in&>(dst.storage);
  uint32_t port = ntohs(in.sin_port), ip = ntohl(in.sin_addr.s_addr);
  bool loop = ip == kLoopback;
  if (!binding && !loop) {
    // Most datagrams: only a socket already made private has anything to refuse.
    int domain = 0;
    socklen_t n = sizeof domain;
    if (getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &domain, &n) == 0 && domain == AF_UNIX && lo_bound_port(fd) >= 0)
      return d::err(ENETUNREACH);  // nothing but the device itself is reachable from it
    return 0;
  }
  int own = lo_bound_port(fd);
  if (binding) {
    if (own >= 0) return d::EINVAL_;
    // Loopback addresses only: a wildcard bind (configd's DHCP client on 68, timed's NTP on
    // 123) is for the network outside, which such a socket could not reach.
    if (!port || port >= kLoPrivileged || !loop || !inet_udp(fd)) return 0;
    *done = true;
    return lo_convert(fd, port);
  }
  if (own < 0) {
    // A private port makes the socket private, before its server is there too (a resolver's
    // client asks again on the same socket); any other port is the host's.
    if (!port || port >= kLoPrivileged || !inet_udp(fd)) return 0;
    // A socket already bound keeps its port where it can, for the answers.
    sockaddr_in self{};
    socklen_t self_len = sizeof self;
    uint32_t keep = getsockname(fd, reinterpret_cast<sockaddr*>(&self), &self_len) == 0 &&
                    self.sin_family == AF_INET ? ntohs(self.sin_port) : 0;
    int e = lo_convert(fd, keep);
    if (e && keep) e = lo_convert(fd, 0);
    if (e) return e;
  }
  auto& un = reinterpret_cast<sockaddr_un&>(dst.storage);
  return lo_name(port, &un, &dst.len, dst.lo_dir) ? 0 : d::err(errno);
}

bool lo_routed(const Address& dst) { return dst.storage.ss_family == AF_UNIX && dst.dir < 0 && lo_port(
    reinterpret_cast<const sockaddr_un&>(dst.storage).sun_path, sizeof(sockaddr_un) - offsetof(sockaddr_un, sun_path)) >= 0; }

// A send to a private port: a port with no server (no name, or a name left behind) drops the
// datagram, as UDP does on a port nobody has.
Sys lo_sent(const Address& dst, bool dgram, long r, size_t size) {
  if (r < 0 && (errno == ENOENT || errno == ECONNREFUSED) && lo_routed(dst)) return Sys::ok(size);
  return sent(dgram, r);
}

// A connect to a private port: a port with no server is refused at once (Darwin's UDP
// connect succeeds, and the first answer after it is the refusal); the socket keeps the port
// for its sends all the same (net_lo_reconnect).
Sys lo_connected(int fd, const Address& dst, Sys r) {
  if (!lo_routed(dst)) return r;
  int own = lo_bound_port(fd);
  int port = lo_port(reinterpret_cast<const sockaddr_un&>(dst.storage).sun_path, sizeof(sockaddr_un::sun_path));
  if (own >= 0 && port > 0) g_lo_peers[own] = static_cast<uint16_t>(port);
  if (r.err == d::err(ENOENT)) return Sys::fail(d::err(ECONNREFUSED));
  return r;
}

int message_flags(uint32_t flags) {
  return ((flags & 0x1) ? MSG_OOB : 0) | ((flags & 2) ? MSG_PEEK : 0) |
         ((flags & 0x40) ? MSG_WAITALL : 0) | ((flags & 0x80) ? MSG_DONTWAIT : 0);
}

// Control messages: Darwin's header is 32-bit length, level, type (data at 12, each
// message 4-byte aligned); Linux's has a size_t length (data at 16, 8-byte aligned). Of
// them only descriptors (SOL_SOCKET 0xffff, SCM_RIGHTS 1) pass, as host descriptors are
// the guest's.
constexpr int kDarwinSolSocket = 0xffff;
constexpr uint32_t kDarwinCmsgHeader = 12;
constexpr uint32_t kMaxPassedFds = 253;  // Linux's SCM_MAX_FD
constexpr uint32_t darwin_cmsg_align(uint32_t n) { return (n + 3) & ~3u; }

// The guest's control messages as Linux's, into `out`. Returns 0 or a Darwin errno.
int control_to_host(uint64_t addr, uint32_t len, std::vector<uint8_t>& out) {
  if (!vm::range_in_guest(addr, len)) return d::EFAULT_;
  const uint8_t* p = gp<uint8_t>(addr);
  struct Item {
    int level;
    int type;
    std::vector<uint8_t> data;
  };
  std::vector<Item> items;
  std::vector<int> fds;
  fds.reserve(kMaxPassedFds);

  auto push_item = [&](int level, int type, const void* src, size_t n) {
    Item it{level, type, std::vector<uint8_t>(n)};
    if (n && src) memcpy(it.data.data(), src, n);
    items.push_back(std::move(it));
  };

  for (uint32_t at = 0; at + kDarwinCmsgHeader <= len;) {
    uint32_t clen;
    int32_t level, type;
    memcpy(&clen, p + at, 4);
    memcpy(&level, p + at + 4, 4);
    memcpy(&type, p + at + 8, 4);
    if (clen < kDarwinCmsgHeader || clen > len - at) return d::EINVAL_;
    const uint8_t* payload = p + at + kDarwinCmsgHeader;
    const uint32_t dlen = clen - kDarwinCmsgHeader;

    if (level == kDarwinSolSocket && type == SCM_RIGHTS) {
      uint32_t count = dlen / 4;
      if (count > kMaxPassedFds - fds.size()) return d::EINVAL_;
      for (uint32_t i = 0; i < count; ++i) {
        int fd;
        memcpy(&fd, payload + 4 * i, 4);
        if (torch::is_writable_fd(fd)) return d::EPERM_;
        fds.push_back(fd);
      }
    } else if (level == IPPROTO_IP && type == 26 /* IP_PKTINFO */ && dlen >= sizeof(in_pktinfo)) {
      in_pktinfo pi{};
      memcpy(&pi, payload, sizeof pi);
      pi.ipi_ifindex = 0;  // Darwin uses interface 1 (lo0) or 4 (en0); let Linux route cleanly
      push_item(IPPROTO_IP, IP_PKTINFO, &pi, sizeof pi);
    } else if (level == IPPROTO_IP && type == 4 /* IP_TTL */ && dlen >= sizeof(int)) {
      push_item(IPPROTO_IP, IP_TTL, payload, sizeof(int));
    } else if (level == IPPROTO_IPV6 && type == 46 /* IPV6_PKTINFO */ && dlen >= sizeof(in6_pktinfo)) {
      in6_pktinfo pi6{};
      memcpy(&pi6, payload, sizeof pi6);
      pi6.ipi6_ifindex = 0;
      push_item(IPPROTO_IPV6, IPV6_PKTINFO, &pi6, sizeof pi6);
    } else if (level == IPPROTO_IPV6 && type == 47 /* IPV6_HOPLIMIT */ && dlen >= sizeof(int)) {
      push_item(IPPROTO_IPV6, IPV6_HOPLIMIT, payload, sizeof(int));
    } else {
      ILOG(kMissing, "sendmsg control level=%#x type=%d len=%u", level, type, dlen);
    }
    at += darwin_cmsg_align(clen);
  }
  if (!fds.empty()) {
    push_item(SOL_SOCKET, SCM_RIGHTS, fds.data(), fds.size() * sizeof(int));
  }
  if (items.empty()) return 0;

  size_t total = 0;
  for (const auto& it : items) total += CMSG_SPACE(it.data.size());
  out.assign(total, 0);
  msghdr tmp{};
  tmp.msg_control = out.data();
  tmp.msg_controllen = total;
  cmsghdr* c = CMSG_FIRSTHDR(&tmp);
  for (const auto& it : items) {
    if (!c) break;
    c->cmsg_level = it.level;
    c->cmsg_type = it.type;
    c->cmsg_len = CMSG_LEN(it.data.size());
    if (!it.data.empty()) memcpy(CMSG_DATA(c), it.data.data(), it.data.size());
    c = CMSG_NXTHDR(&tmp, c);
  }
  return 0;
}

// Linux's received control messages into the guest's buffer as Darwin's; descriptors
// that do not fit are closed and the message marked truncated. Returns the bytes written.
uint32_t control_to_guest(int fd, msghdr& msg, uint8_t* dst, uint32_t room, bool* truncated) {
  uint32_t at = 0;
  auto emit = [&](int32_t level, int32_t type, const void* src, uint32_t dlen) {
    uint32_t clen = kDarwinCmsgHeader + dlen;
    if (at + clen > room) {
      *truncated = true;
      return;
    }
    memcpy(dst + at, &clen, 4);
    memcpy(dst + at + 4, &level, 4);
    memcpy(dst + at + 8, &type, 4);
    if (dlen && src) memcpy(dst + at + kDarwinCmsgHeader, src, dlen);
    uint32_t aligned = darwin_cmsg_align(clen);
    if (aligned > clen && at + clen < room) {
      uint32_t pad = std::min(at + aligned, room) - (at + clen);
      memset(dst + at + clen, 0, pad);
    }
    at = std::min(room, aligned + at);
  };

  for (cmsghdr* c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
    if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
      size_t n = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
      const int* fds = reinterpret_cast<const int*>(CMSG_DATA(c));
      size_t fit = room >= at + kDarwinCmsgHeader ? (room - at - kDarwinCmsgHeader) / 4 : 0;
      fit = std::min(fit, n);
      for (size_t i = fit; i < n; ++i) close(fds[i]);
      if (fit < n) *truncated = true;
      for (size_t i = 0; i < fit; ++i) {
        set_inert_ctl(fds[i], false);
        clear_ip_rx(fds[i]);
      }
      if (fit) emit(kDarwinSolSocket, SCM_RIGHTS, fds, static_cast<uint32_t>(fit * 4));
      continue;
    }
    if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_PKTINFO &&
        c->cmsg_len >= CMSG_LEN(sizeof(in_pktinfo))) {
      in_pktinfo pi{};
      memcpy(&pi, CMSG_DATA(c), sizeof pi);
      bool is_lo = ((ntohl(pi.ipi_addr.s_addr) >> 24) == 127) ||
                   ((ntohl(pi.ipi_spec_dst.s_addr) >> 24) == 127);
      uint32_t guest_if = is_lo ? 1u : kInterfaceIndex;
      pi.ipi_ifindex = static_cast<int>(guest_if);
      uint8_t flags = get_ip_rx(fd);
      if (flags & kRxPktInfo) emit(IPPROTO_IP, 26 /* IP_PKTINFO */, &pi, sizeof pi);
      if (flags & kRxRecvDstAddr) emit(IPPROTO_IP, 7 /* IP_RECVDSTADDR */, &pi.ipi_addr, 4);
      if (flags & kRxRecvIf) {
        uint8_t sdl[20] = {};
        sdl[0] = sizeof sdl;
        sdl[1] = 18;  // AF_LINK
        uint16_t idx16 = static_cast<uint16_t>(guest_if);
        memcpy(sdl + 2, &idx16, 2);
        sdl[4] = is_lo ? 0x18 : 0x06;  // IFT_LOOP / IFT_ETHER
        sdl[5] = 3;
        memcpy(sdl + 8, is_lo ? "lo0" : "en0", 3);
        emit(IPPROTO_IP, 20 /* IP_RECVIF */, sdl, sizeof sdl);
      }
      continue;
    }
    if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_TTL &&
        c->cmsg_len >= CMSG_LEN(sizeof(int))) {
      int ttl = 0;
      memcpy(&ttl, CMSG_DATA(c), sizeof ttl);
      uint8_t ttl8 = static_cast<uint8_t>(std::clamp(ttl, 0, 255));
      emit(IPPROTO_IP, 24 /* IP_RECVTTL */, &ttl8, 1);
      continue;
    }
    if (c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_PKTINFO &&
        c->cmsg_len >= CMSG_LEN(sizeof(in6_pktinfo))) {
      in6_pktinfo pi6{};
      memcpy(&pi6, CMSG_DATA(c), sizeof pi6);
      pi6.ipi6_ifindex = IN6_IS_ADDR_LOOPBACK(&pi6.ipi6_addr) ? 1u : kInterfaceIndex;
      emit(IPPROTO_IPV6, 46 /* IPV6_PKTINFO */, &pi6, sizeof pi6);
      continue;
    }
    if (c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_HOPLIMIT &&
        c->cmsg_len >= CMSG_LEN(sizeof(int))) {
      int hl = 0;
      memcpy(&hl, CMSG_DATA(c), sizeof hl);
      emit(IPPROTO_IPV6, 47 /* IPV6_HOPLIMIT */, &hl, sizeof hl);
      continue;
    }
  }
  if (msg.msg_flags & MSG_CTRUNC) *truncated = true;
  return at;
}

// Darwin's msghdr has 32-bit vector and control lengths. The iovec array
// itself has the native arm64 layout.
Sys socket_message(int fd, uint64_t addr, int flags, bool receive) {
  struct Header {
    uint64_t name;
    uint32_t name_len;
    iovec* iov;
    int32_t count;
    uint64_t control;
    uint32_t control_len, flags;
  };
  if (!vm::range_in_guest(addr, sizeof(Header))) return Sys::fail(d::EFAULT_);
  auto& h = *gp<Header>(addr);
  if (h.count < 0 || h.count > 1024) return Sys::fail(d::EINVAL_);
  if (h.count > 0) {
    uint64_t iov_addr = reinterpret_cast<uint64_t>(h.iov);
    if (!vm::range_in_guest(iov_addr, static_cast<uint64_t>(h.count) * sizeof(iovec)))
      return Sys::fail(d::EFAULT_);
    for (int32_t i = 0; i < h.count; ++i) {
      uint64_t base = reinterpret_cast<uint64_t>(h.iov[i].iov_base);
      if (h.iov[i].iov_len && !vm::range_in_guest(base, h.iov[i].iov_len))
        return Sys::fail(d::EFAULT_);
    }
  }
  msghdr msg{};
  msg.msg_iov = h.iov;
  msg.msg_iovlen = h.count;
  Address peer;
  if (h.name) {
    if (receive) {
      if (!vm::range_in_guest(h.name, std::min(h.name_len, kAddressMax))) return Sys::fail(d::EFAULT_);
    } else if (int e = peer.read(h.name, h.name_len)) {
      return Sys::fail(e);
    } else {
      bool done;
      if (int e2 = lo_route(fd, peer, false, &done)) return Sys::fail(e2);
    }
    msg.msg_name = peer.ptr();
    msg.msg_namelen = peer.len;
  }
  std::vector<uint8_t> control;
  if (!receive) {
    if (net_ctl_fd(fd)) {
      std::vector<uint8_t> flat;
      for (int32_t i = 0; i < h.count; ++i) {
        if (h.iov[i].iov_len > 65536 - flat.size()) return Sys::fail(d::EINVAL_);
        uint64_t base = reinterpret_cast<uint64_t>(h.iov[i].iov_base);
        if (h.iov[i].iov_len && !vm::range_in_guest(base, h.iov[i].iov_len)) return Sys::fail(d::EFAULT_);
        const auto* p = static_cast<const uint8_t*>(h.iov[i].iov_base);
        flat.insert(flat.end(), p, p + h.iov[i].iov_len);
      }
      return net_ctl_write(fd, flat.data(), flat.size());
    }
    if (h.control && h.control_len) {
      if (int e = control_to_host(h.control, h.control_len, control)) return Sys::fail(e);
      msg.msg_control = control.empty() ? nullptr : control.data();
      msg.msg_controllen = control.size();
    }
    bool dgram = local_dgram(fd);
    int sflags = flags | MSG_NOSIGNAL | (is_inert_ctl(fd) || dgram ? MSG_DONTWAIT : 0);
    size_t size = 0;
    for (int32_t i = 0; i < h.count; ++i) size += h.iov[i].iov_len;
    long r = sendmsg(fd, &msg, sflags);
    if (r < 0 && !h.name && net_lo_reconnect(fd)) r = sendmsg(fd, &msg, sflags);
    return lo_sent(peer, dgram, r, size);
  }
  uint32_t control_room = h.control ? h.control_len : 0;
  if (control_room) {
    if (!vm::range_in_guest(h.control, control_room)) return Sys::fail(d::EFAULT_);
    uint32_t fds = std::min(kMaxPassedFds, control_room / 4);
    control.assign(std::max<size_t>(256, CMSG_SPACE(fds * sizeof(int))), 0);
    msg.msg_control = control.data();
    msg.msg_controllen = control.size();
  }
  ssize_t r = recvmsg(fd, &msg, flags);
  if (r < 0 && errno == EFAULT) {
    bool prepared = false;
    for (int32_t i = 0; i < h.count; ++i) {
      if (h.iov[i].iov_len &&
          memobj::prepare_write(reinterpret_cast<uint64_t>(h.iov[i].iov_base), h.iov[i].iov_len))
        prepared = true;
    }
    if (prepared) r = recvmsg(fd, &msg, flags);
  }
  if (r < 0) return host(r);
  if (h.name) {
    peer.len = msg.msg_namelen;
    peer.write(gp<void>(h.name), &h.name_len);
  }
  bool truncated = false;
  h.control_len = control_room ? control_to_guest(fd, msg, gp<uint8_t>(h.control), control_room, &truncated) : 0;
  h.flags = ((msg.msg_flags & MSG_OOB) ? 0x1u : 0u) |
            ((msg.msg_flags & MSG_EOR) ? 0x8u : 0u) |
            ((msg.msg_flags & MSG_TRUNC) ? 0x10u : 0u) |
            (truncated ? 0x20u : 0u);
  return Sys::ok(r);
}

Sys open_socket(int domain, int type, int protocol) {
  if (domain == 2 || domain == 30) {
    if ((type != SOCK_STREAM && type != SOCK_DGRAM) ||
        (protocol && protocol != IPPROTO_TCP && protocol != IPPROTO_UDP))
      return Sys::fail(d::EPROTONOSUPPORT_);
    int fd = socket(domain == 2 ? AF_INET : AF_INET6, type, protocol);
    if (fd >= 0) {
      set_inert_ctl(fd, false);
      clear_ip_rx(fd);
    }
    if (fd >= 0 && type == SOCK_STREAM) kevent::socket_waiting(fd);
    return host(fd);
  }
  // Local sockets: their addresses are paths under the root (Address).
  if (domain == 1) {
    if (type != SOCK_STREAM && type != SOCK_DGRAM && type != SOCK_SEQPACKET)
      return Sys::fail(d::err(EPROTOTYPE));
    if (protocol) return Sys::fail(d::EPROTONOSUPPORT_);
    int fd = socket(AF_UNIX, type, 0);
    if (fd >= 0) {
      set_inert_ctl(fd, false);
      clear_ip_rx(fd);
    }
    if (fd >= 0 && type != SOCK_DGRAM) kevent::socket_waiting(fd);
    return host(fd);
  }
  if (domain == 17) return open_route_socket(type);  // Darwin PF_ROUTE
  // PF_SYSTEM SYSPROTO_EVENT: backed by a datagram socketpair so wifid and configd
  // receive Darwin 802.11 and data-link kernel events via kqueue/recv.
  if (domain == 32 && protocol == 1) {
    int fd = wifi::open_kev_socket();
    if (fd >= 0) {
      set_inert_ctl(fd, false);
      clear_ip_rx(fd);
    }
    return host(fd);
  }
  if (domain == 32 && protocol == 2) {
    // Keep the other end of the inert kernel control socket outside the guest's fd range.
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0, pair)) return Sys::fail(d::err(errno));
    int keep = fcntl(pair[1], F_DUPFD_CLOEXEC, 900);
    close(pair[1]);
    if (keep < 0) { close(pair[0]); return Sys::fail(d::EMFILE_); }
    set_inert_ctl(pair[0], true);
    ctl_register(pair[0], keep);
    return Sys::ok(pair[0]);
  }
  ILOG(kMissing, "socket domain %d type %d protocol %d (%s)", domain, type, protocol, g_exe_path);
  return Sys::fail(d::EAFNOSUPPORT_);
}

// Whether a connection's peer is this device itself: 127.0.0.0/8, ::1, or the former mapped
// into IPv6.
bool loopback(const sockaddr_storage& ss) {
  if (ss.ss_family == AF_INET)
    return (ntohl(reinterpret_cast<const sockaddr_in&>(ss).sin_addr.s_addr) >> 24) == 127;
  if (ss.ss_family == AF_INET6) {
    const in6_addr& a6 = reinterpret_cast<const sockaddr_in6&>(ss).sin6_addr;
    return IN6_IS_ADDR_LOOPBACK(&a6) || (IN6_IS_ADDR_V4MAPPED(&a6) && a6.s6_addr[12] == 127);
  }
  return true;  // not an Internet socket: nothing arrives from outside
}

// Listening sockets take connections from inside the device only. The firmware's launchd
// listens for lockdownd (62078) and remote pairing on every interface; on the Android device
// that would put them on its Wi-Fi. Bound to the loopback interface where the host allows it
// (unprivileged since Linux 5.7), so that nothing from outside is even queued; accept_socket
// turns away what arrives where it does not.
Sys listen_socket(int fd, int backlog) {
  int domain = 0;
  socklen_t len = sizeof domain;
  if (!getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &domain, &len) && (domain == AF_INET || domain == AF_INET6) &&
      setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, "lo", 3) != 0)
    ILOG(kMissing, "listen fd %d: not bound to the loopback interface (%s)", fd, strerror(errno));
  return host(listen(fd, backlog));
}

// (fd, sockaddr* peer, socklen_t* len)
Sys accept_socket(int fd, uint64_t dst, uint64_t len) {
  if (dst && (!vm::range_in_guest(len, 4) || !vm::range_in_guest(dst, std::min(*gp<uint32_t>(len), kAddressMax))))
    return Sys::fail(d::EFAULT_);
  Address peer;
  int conn = accept(fd, peer.ptr(), &peer.len);
  if (conn < 0) return Sys::fail(d::err(errno));
  // Through the loopback interface everything is the device's own, whatever address it used.
  char dev[16] = {};
  socklen_t dev_len = sizeof dev;
  bool local = !getsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, dev, &dev_len) && !strcmp(dev, "lo");
  if (!local && !loopback(peer.storage)) {
    close(conn);
    return Sys::fail(d::err(ECONNABORTED));
  }
  set_inert_ctl(conn, false);
  clear_ip_rx(conn);
  // Darwin's new socket has the listener's O_NONBLOCK; Linux's starts without.
  int flags = fcntl(fd, F_GETFL);
  if (flags >= 0 && (flags & O_NONBLOCK)) fcntl(conn, F_SETFL, fcntl(conn, F_GETFL) | O_NONBLOCK);
  if (dst) peer.write(gp<void>(dst), gp<uint32_t>(len));
  return Sys::ok(static_cast<uint64_t>(conn));
}

Sys bind_socket(int fd, Address& addr) {
  if (bind(fd, addr.ptr(), addr.len) == 0) return Sys::ok();
  int err = errno;
  if (err == EADDRINUSE &&
      (addr.storage.ss_family == AF_INET || addr.storage.ss_family == AF_INET6)) {
    uint16_t port = addr.storage.ss_family == AF_INET
                        ? ntohs(reinterpret_cast<const sockaddr_in&>(addr.storage).sin_port)
                        : ntohs(reinterpret_cast<const sockaddr_in6&>(addr.storage).sin6_port);
    int stype = 0;
    socklen_t slen = sizeof stype;
    if (port == 5353 && getsockopt(fd, SOL_SOCKET, SO_TYPE, &stype, &slen) == 0 && stype == SOCK_DGRAM) {
      int zero = 0, one = 1;
      setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &zero, sizeof zero);
      setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
      if (bind(fd, addr.ptr(), addr.len) == 0) return Sys::ok();
    }
  }
  return Sys::fail(d::err(err));
}

Sys connect_socket(int fd, Address& dst) {
  Sys result = host(connect(fd, dst.ptr(), dst.len));
  if (!result.err || result.err == d::EINPROGRESS_) kevent::socket_connecting(fd);
  else kevent::socket_ready(fd);
  return result;
}

Sys socket_option(int fd, const uint64_t* a, bool get) {
  int level = a[1], opt = a[2];
  int domain;
  socklen_t domain_len = sizeof domain;
  if (getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &domain, &domain_len) < 0) {
    if (errno == EBADF) return Sys::fail(d::EBADF_);
    // Non-socket descriptors (e.g. eventfd for PF_SYSTEM): advisory options.
    if (get && a[3] && a[4]) {
      if (!vm::range_in_guest(a[4], sizeof(uint32_t))) return Sys::fail(d::EFAULT_);
      uint32_t n = std::min(*gp<uint32_t>(a[4]), 4096u);
      if (n && !vm::range_in_guest(a[3], n)) return Sys::fail(d::EFAULT_);
      if (n) memset(gp<void>(a[3]), 0, n);
    }
    return Sys::ok();
  }
  // A private loopback socket (lo_convert) has its socket-level options, time limits included.
  if (domain != AF_INET && domain != AF_INET6 && !(domain == AF_UNIX && level == 0xffff && lo_bound_port(fd) >= 0)) {
    // Darwin SOL_LOCAL (0) peer credentials on AF_UNIX sockets, translated from Linux SO_PEERCRED.
    if (domain == AF_UNIX && get && level == 0 && a[3] && a[4] &&
        (opt == 1 || opt == 2 || opt == 3 || opt == 6)) {
      if (!vm::range_in_guest(a[4], sizeof(socklen_t))) return Sys::fail(d::EFAULT_);
      auto* len = gp<socklen_t>(a[4]);
      uint32_t need = opt == 1 ? 76u : opt == 6 ? 32u : 4u;
      if (*len < need) return Sys::fail(d::EINVAL_);
      if (!vm::range_in_guest(a[3], need)) return Sys::fail(d::EFAULT_);
      ucred uc{};
      socklen_t ulen = sizeof uc;
      if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &uc, &ulen) < 0) return Sys::fail(d::err(errno));
      int32_t gpid = uc.pid > 0 ? proc::guest_pid_of(uc.pid) : -1;
      if (gpid < 0) gpid = proc::self_pid();
      proc::Cred cr{};
      if (!proc::cred_of_pid(gpid, &cr)) cr = proc::cred();
      if (opt == 2 || opt == 3) {  // LOCAL_PEERPID / LOCAL_PEEREPID
        memcpy(gp<void>(a[3]), &gpid, 4);
      } else if (opt == 6) {       // LOCAL_PEERTOKEN (audit_token_t)
        int32_t audit[8] = {-1, static_cast<int32_t>(cr.euid), static_cast<int32_t>(cr.egid),
                            static_cast<int32_t>(cr.ruid), static_cast<int32_t>(cr.rgid),
                            gpid, gpid, 1};
        memcpy(gp<void>(a[3]), audit, sizeof audit);
      } else {                     // LOCAL_PEERCRED (struct xucred: version, uid, ngroups, groups[16])
        uint8_t xu[76]{};
        memcpy(xu + 4, &cr.euid, 4);
        int16_t ngroups = 1;
        memcpy(xu + 8, &ngroups, 2);
        memcpy(xu + 12, &cr.egid, 4);
        memcpy(gp<void>(a[3]), xu, sizeof xu);
      }
      *len = need;
      return Sys::ok();
    }
    // Local socket pairs and inert control sockets have advisory options.
    if (get && a[3] && a[4]) {
      if (!vm::range_in_guest(a[4], sizeof(uint32_t))) return Sys::fail(d::EFAULT_);
      uint32_t n = std::min(*gp<uint32_t>(a[4]), 4096u);
      if (n && !vm::range_in_guest(a[3], n)) return Sys::fail(d::EFAULT_);
      if (n) memset(gp<void>(a[3]), 0, n);
    }
    return Sys::ok();
  }
  const bool out_if = get && level == IPPROTO_IP && opt == kIpOutIf;
  bool nosigpipe = false;
  bool policy = false;  // advisory Darwin options: set is accepted, get answers 0
  bool bound_if = false;
  bool is_timeval = false;
  bool ipv6_mreq_fix = false;
  bool ipv6_if_fix = false;
  if (level == 0xffff) {
    level = SOL_SOCKET;
    switch (opt) {
      case 4: opt = SO_REUSEADDR; break;
      case 8: opt = SO_KEEPALIVE; break;
      case 0x20: opt = SO_BROADCAST; break;
      case 0x200: opt = SO_REUSEPORT; break;
      case 0x1001: opt = SO_SNDBUF; break;
      case 0x1002: opt = SO_RCVBUF; break;
      case 0x1005: opt = SO_SNDTIMEO; is_timeval = true; break;
      case 0x1006: opt = SO_RCVTIMEO; is_timeval = true; break;
      case 0x1007: opt = SO_ERROR; break;
      case 0x1008: opt = SO_TYPE; break;
      case 0x1020:  // SO_NREAD (FIONREAD)
        if (!get) return Sys::fail(d::ENOPROTOOPT_);
        policy = true;  // handled below via FIONREAD branch
        break;
      case 0x1022:
        if (!get) return Sys::ok();  // send uses MSG_NOSIGNAL
        nosigpipe = true;
        break;
      // SO_RESTRICTIONS, SO_OPPORTUNISTIC, SO_TRAFFIC_CLASS, SO_DEFUNCTOK, SO_ISDEFUNCT,
      // SO_RECV_ANYIF, SO_NECP_CLIENTUUID, 0x1137, SO_NOWAKEFROMSLEEP, SO_NOAPNFALLBK, SO_RECV_WAKE_PKT:
      // Darwin's network policy options, which have nothing to restrict here.
      case 0x1081: case 0x1086: case 0x1102: case 0x1104: case 0x1108: case 0x1109:
      case 0x1111: case 0x1120: case 0x1137: case 0x10000: case 0x20000: case 0x40000:
        if (!get) return Sys::ok();
        policy = true;
        break;
      default: return Sys::fail(d::ENOPROTOOPT_);
    }
  } else if (level == IPPROTO_IP) {
    uint8_t ip_rx_bit = 0;
    switch (opt) {
      case 3: opt = IP_TOS; break;
      case 4: opt = IP_TTL; break;
      case 7: ip_rx_bit = kRxRecvDstAddr; break;
      case 9: opt = IP_MULTICAST_IF; break;
      case 10: opt = IP_MULTICAST_TTL; break;
      case 11: opt = IP_MULTICAST_LOOP; break;
      case 12: opt = IP_ADD_MEMBERSHIP; break;
      case 13: opt = IP_DROP_MEMBERSHIP; break;
      case 20: ip_rx_bit = kRxRecvIf; break;
      case 24: opt = IP_RECVTTL; break;
      case 25:  // IP_BOUND_IF
        if (!get) return Sys::ok();
        bound_if = true;
        break;
      case 26: ip_rx_bit = kRxPktInfo; break;
      default:
        if (!out_if) return Sys::fail(d::ENOPROTOOPT_);
        break;
    }
    if (ip_rx_bit) {
      if (!get) {
        if (a[4] < sizeof(int)) return Sys::fail(d::EINVAL_);
        if (!vm::range_in_guest(a[3], sizeof(int))) return Sys::fail(d::EFAULT_);
        int on = 0;
        memcpy(&on, gp<void>(a[3]), sizeof on);
        set_ip_rx(fd, ip_rx_bit, on != 0);
        int enable = get_ip_rx(fd) ? 1 : 0;
        return host(setsockopt(fd, IPPROTO_IP, IP_PKTINFO, &enable, sizeof enable));
      }
      if (!vm::range_in_guest(a[4], sizeof(socklen_t))) return Sys::fail(d::EFAULT_);
      auto* len = gp<socklen_t>(a[4]);
      if (*len < sizeof(int)) return Sys::fail(d::EINVAL_);
      if (!vm::range_in_guest(a[3], sizeof(int))) return Sys::fail(d::EFAULT_);
      int val = (get_ip_rx(fd) & ip_rx_bit) ? 1 : 0;
      memcpy(gp<void>(a[3]), &val, sizeof val);
      *len = sizeof val;
      return Sys::ok();
    }
  } else if (level == IPPROTO_TCP && opt == 1) {
    opt = TCP_NODELAY;
  } else if (level == IPPROTO_IPV6) {
    switch (opt) {
      case 4: opt = IPV6_UNICAST_HOPS; break;
      case 9: opt = IPV6_MULTICAST_IF; ipv6_if_fix = true; break;
      case 10: opt = IPV6_MULTICAST_HOPS; break;
      case 11: opt = IPV6_MULTICAST_LOOP; break;
      case 12: opt = IPV6_ADD_MEMBERSHIP; ipv6_mreq_fix = true; break;
      case 13: opt = IPV6_DROP_MEMBERSHIP; ipv6_mreq_fix = true; break;
      case 27: opt = IPV6_V6ONLY; break;
      case 37: opt = IPV6_RECVHOPLIMIT; break;
      case 42:  // IPV6_USE_MIN_MTU
        if (!get) return Sys::ok();
        policy = true;
        break;
      case 46: opt = IPV6_PKTINFO; break;
      case 47: opt = IPV6_HOPLIMIT; break;
      case 61: opt = IPV6_RECVPKTINFO; break;
      case 125:  // IPV6_BOUND_IF
        if (!get) return Sys::ok();
        bound_if = true;
        break;
      default: return Sys::fail(d::ENOPROTOOPT_);
    }
  } else if (!out_if) {
    return Sys::fail(d::ENOPROTOOPT_);
  }
  // Darwin arm64 struct timeval has 32-bit tv_usec + 4-byte padding; Linux uses 64-bit tv_usec.
  struct DarwinTimeval { int64_t sec; int32_t usec; int32_t pad; };
  static_assert(sizeof(DarwinTimeval) == 16);
  if (is_timeval) {
    if (!get) {
      if (a[4] != sizeof(DarwinTimeval)) return Sys::fail(d::EINVAL_);
      if (!vm::range_in_guest(a[3], sizeof(DarwinTimeval))) return Sys::fail(d::EFAULT_);
      DarwinTimeval dtv;
      memcpy(&dtv, gp<void>(a[3]), sizeof dtv);
      timeval ltv{dtv.sec, dtv.usec};
      return host(setsockopt(fd, level, opt, &ltv, sizeof ltv));
    }
    if (!vm::range_in_guest(a[4], sizeof(socklen_t))) return Sys::fail(d::EFAULT_);
    auto* len = gp<socklen_t>(a[4]);
    if (*len < sizeof(DarwinTimeval)) return Sys::fail(d::EINVAL_);
    if (!vm::range_in_guest(a[3], sizeof(DarwinTimeval))) return Sys::fail(d::EFAULT_);
    timeval ltv{};
    socklen_t llen = sizeof ltv;
    if (getsockopt(fd, level, opt, &ltv, &llen) < 0) return Sys::fail(d::err(errno));
    DarwinTimeval dtv{ltv.tv_sec, static_cast<int32_t>(ltv.tv_usec), 0};
    memcpy(gp<void>(a[3]), &dtv, sizeof dtv);
    *len = sizeof dtv;
    return Sys::ok();
  }
  if (!get) {
    if (a[4] && !vm::range_in_guest(a[3], a[4])) return Sys::fail(d::EFAULT_);
    if (level == IPPROTO_IP && (opt == IP_MULTICAST_TTL || opt == IP_MULTICAST_LOOP) && a[4] == 1) {
      int v = *gp<uint8_t>(a[3]);
      return host(setsockopt(fd, level, opt, &v, sizeof v));
    }
    if (ipv6_mreq_fix && a[4] == sizeof(ipv6_mreq)) {
      ipv6_mreq mreq{};
      memcpy(&mreq, gp<void>(a[3]), sizeof mreq);
      if (mreq.ipv6mr_interface == kInterfaceIndex || mreq.ipv6mr_interface == 1) mreq.ipv6mr_interface = 0;
      return host(setsockopt(fd, level, opt, &mreq, sizeof mreq));
    }
    if (ipv6_if_fix && a[4] == sizeof(int)) {
      int idx = 0;
      memcpy(&idx, gp<void>(a[3]), sizeof idx);
      if (idx == static_cast<int>(kInterfaceIndex) || idx == 1) idx = 0;
      return host(setsockopt(fd, level, opt, &idx, sizeof idx));
    }
    if (level == IPPROTO_IPV6 && opt == IPV6_PKTINFO && a[4] == sizeof(in6_pktinfo)) {
      in6_pktinfo pi6{};
      memcpy(&pi6, gp<void>(a[3]), sizeof pi6);
      if (pi6.ipi6_ifindex == kInterfaceIndex || pi6.ipi6_ifindex == 1) pi6.ipi6_ifindex = 0;
      return host(setsockopt(fd, level, opt, &pi6, sizeof pi6));
    }
    return host(setsockopt(fd, level, opt, gp<void>(a[3]), a[4]));
  }
  if (!vm::range_in_guest(a[4], sizeof(socklen_t))) return Sys::fail(d::EFAULT_);
  auto* len = gp<socklen_t>(a[4]);
  if (level == IPPROTO_IP && (opt == IP_MULTICAST_TTL || opt == IP_MULTICAST_LOOP) && *len == 1) {
    int v = 0;
    socklen_t vl = sizeof v;
    if (getsockopt(fd, level, opt, &v, &vl) < 0) return Sys::fail(d::err(errno));
    if (!vm::range_in_guest(a[3], 1)) return Sys::fail(d::EFAULT_);
    *gp<uint8_t>(a[3]) = static_cast<uint8_t>(v);
    *len = 1;
    return Sys::ok();
  }
  if ((level == SOL_SOCKET && opt == 0x1020) || out_if || nosigpipe || policy || bound_if ||
      (level == SOL_SOCKET && opt == SO_ERROR)) {
    if (!vm::range_in_guest(a[3], sizeof(int))) return Sys::fail(d::EFAULT_);
    if (*len < sizeof(int)) return Sys::fail(d::EINVAL_);
    int value = 0;
    *len = sizeof value;
    if (level == SOL_SOCKET && opt == 0x1020) {
      if (ioctl(fd, FIONREAD, &value) < 0) return Sys::fail(d::err(errno));
    } else if (nosigpipe) {
      value = 1;
    } else if (policy) {
      value = 0;
    } else if (bound_if) {
      value = static_cast<int>(kInterfaceIndex);
    } else if (out_if) {
      // Network.framework associates a connected socket with its NECP path.
      sockaddr_storage peer{};
      socklen_t size = sizeof peer;
      if (!getpeername(fd, reinterpret_cast<sockaddr*>(&peer), &size)) value = kInterfaceIndex;
      else if (errno != ENOTCONN) return Sys::fail(d::err(errno));
    } else {
      if (getsockopt(fd, level, opt, &value, len) < 0) return Sys::fail(d::err(errno));
      if (value) value = d::err(value);
    }
    *gp<int>(a[3]) = value;
    return Sys::ok();
  }
  if (*len && !vm::range_in_guest(a[3], *len)) return Sys::fail(d::EFAULT_);
  return host(getsockopt(fd, level, opt, gp<void>(a[3]), len));
}

// The process's NECP descriptors. Like XNU's necp_fd_data (bsd/net/necp_client.c),
// each open description owns its clients and flows. Its eventfd stays readable
// as long as any client has an unread result.
struct NecpClient {
  uint8_t id[16];
  bool read;
};
struct NecpFlow {
  uint8_t id[16], client[16];
};
// A duplicate can survive fork. Share the results and the eventfd counter's
// state across that fork, but keep descriptor numbers and flags process-local.
// An anonymous shared mapping is reclaimed with the last process mapping it.
// Only the pages actually used by these bounded tables are touched.
struct NecpState {
  shm::Lock lock;
  std::atomic<size_t> nclients{0};  // also sampled to decide whether to watch
  size_t nflows = 0;
  bool signalled = false;
  bool up = false;
  NecpClient client[4096];
  NecpFlow flow[16384];
  std::span<NecpClient> clients() { return {client, nclients.load()}; }
  std::span<NecpFlow> flows() { return {flow, nflows}; }

  NecpClient* find(const uint8_t* id) {
    for (const auto& f : flows())
      if (!memcmp(f.id, id, 16)) { id = f.client; break; }
    for (auto& c : clients())
      if (!memcmp(c.id, id, 16)) return &c;
    return nullptr;
  }

  void sync(int fd) {
    auto all = clients();
    bool unread = std::any_of(all.begin(), all.end(), [](const auto& c) { return !c.read; });
    if (unread == signalled) return;
    uint64_t count = 1;
    ssize_t n;
    do {
      n = unread ? write(fd, &count, sizeof count) : read(fd, &count, sizeof count);
    } while (n < 0 && errno == EINTR);
    if (n == sizeof count || (n < 0 && errno == EAGAIN)) signalled = unread;
  }
};
struct NecpDescriptor {
  struct Fd {
    int number;
    bool clofork;
    bool fileport = false;
    bool operator==(int fd) const { return number == fd; }
  };
  struct Unmap {
    void operator()(NecpState* state) const { munmap(state, sizeof *state); }
  };
  std::vector<Fd> fds;
  std::unique_ptr<NecpState, Unmap> state;
};
std::mutex g_necp_lock;
std::vector<NecpDescriptor> g_necp;
std::atomic<bool> g_has_necp{false};
int g_route_source = -1;

NecpDescriptor* necp_descriptor(int fd) {
  for (auto& desc : g_necp)
    if (std::find(desc.fds.begin(), desc.fds.end(), fd) != desc.fds.end()) return &desc;
  return nullptr;
}

// NetworkLink atomically renames network-v4 into place, including when
// Android loses its default network. Watch the containing directory, not
// the replaced inode. The kevent timer thread also samples the route in
// case the panel is absent or has stopped publishing.
void start_route_watch() {
  if (g_route_source >= 0) return;
  std::string home = std::string(path::root()) + "/..";
  int fd = -1;
  if (access((home + "/network-v4").c_str(), F_OK) == 0) {
    fd = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
    if (fd >= 0 && inotify_add_watch(fd, home.c_str(), IN_MOVED_TO | IN_DELETE) < 0) {
      close(fd);
      fd = -1;
    }
  }
  if (kevent::watch_network(fd)) g_route_source = fd;
  else {
    if (fd >= 0) close(fd);
    ILOG(kMissing, "necp: cannot watch network changes");
  }
}

bool have_clients() {
  return std::any_of(g_necp.begin(), g_necp.end(), [](const auto& d) { return d.state->nclients != 0; });
}

void stop_unused_route_watch() {
  if (g_route_source < 0 || have_clients()) return;
  close(g_route_source);
  g_route_source = -1;
}

void refresh_route() {
  wifi::Report wr{};
  wifi::current(&wr);
  bool up = (wr.powered != 0 && wr.associated != 0) || net_ipv4_route();
  for (auto& desc : g_necp) {
    auto& state = *desc.state;
    shm::Hold hold(state.lock);
    if (up == state.up) continue;
    state.up = up;
    for (auto& c : state.clients()) c.read = false;
    state.sync(desc.fds.front().number);
  }
}

Sys necp_open() {
  std::lock_guard<std::mutex> lock(g_necp_lock);
  int fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  if (fd < 0) return host(fd);
  void* p = mmap(nullptr, sizeof(NecpState), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED) {
    int error = errno;
    close(fd);
    return Sys::fail(d::err(error));
  }
  auto& desc = g_necp.emplace_back();
  desc.state.reset(new (p) NecpState);
  desc.fds.push_back({fd, true});
  g_has_necp = true;
  return Sys::ok(static_cast<uint64_t>(fd));
}

// A client's result in XNU's order (necp_update_client_result): its flags, its id, the
// policy result, then, with a route, the interface it routes through, the effective MTU and
// that interface again, as its generation and index. TLVs have a one-byte type and a 32-bit length.
size_t necp_result(const uint8_t* id, bool up, uint8_t* out) {
  size_t n = 0;
  auto put = [&](uint8_t type, const void* value, uint32_t length) {
    out[n] = type;
    memcpy(out + n + 1, &length, 4);
    memcpy(out + n + 5, value, length);
    n += 5 + length;
  };
  auto put32 = [&](uint8_t type, uint32_t value) { put(type, &value, 4); };
  put32(7, up ? 0x24u : 0u);  // FLAGS: HAS_IPV4 | SATISFIED
  put(1, id, 16);             // CLIENT_ID
  put32(2, 1);                // POLICY_RESULT: pass
  if (up) {
    put32(5, kInterfaceIndex);  // INTERFACE_INDEX
    put32(10, 1500);            // EFFECTIVE_MTU
    const uint32_t iface[2] = {1, kInterfaceIndex};  // INTERFACE: generation, index
    put(8, iface, sizeof iface);
  }
  return n;
}
constexpr size_t kNecpResultMax = 3 * 5 + 16 + 4 + 4 + 3 * 5 + 4 + 4 + 8;

Sys necp_action(const uint64_t* a) {
  const int fd = static_cast<int>(a[0]);
  std::lock_guard<std::mutex> lock(g_necp_lock);
  auto* owner = necp_descriptor(fd);
  if (!owner) return Sys::fail(fcntl(fd, F_GETFD) < 0 ? d::EBADF_ : d::err(ENODEV));
  auto* id = gp<uint8_t>(a[2]);
  auto* buf = gp<uint8_t>(a[4]);
  size_t size = a[5];
  if (a[3] && !vm::range_in_guest(a[2], a[3])) return Sys::fail(d::EFAULT_);
  if (size && !vm::range_in_guest(a[4], size)) return Sys::fail(d::EFAULT_);
  if (a[1] == 9) {  // COPY_INTERFACE
    // struct necp_interface_details (XNU bsd/net/necp.h): the name is IFXNAMSIZ (24) bytes.
    // type is the functional type (IFRTYPE_FUNCTIONAL_*: 1 loopback, 3 Wi-Fi).
    struct Interface {
      char name[24];
      uint32_t index, generation, type, delegate, flags, mtu;
    };
    static_assert(sizeof(Interface) == 48);
    if (a[3] != 4 || size < sizeof(Interface)) return Sys::fail(d::EINVAL_);
    uint32_t req_index = 0;
    memcpy(&req_index, id, sizeof req_index);
    Interface iface{};
    if (req_index == kInterfaceIndex) {
      wifi::Report wr{};
      wifi::current(&wr);
      bool up = (wr.powered != 0 && wr.associated != 0) || net_ipv4_route();
      iface = {"en0", kInterfaceIndex, 1, 3, 0, up ? 0x1400u : 0u, 1500};
    } else if (req_index == 1) iface = {"lo0", 1, 1, 1, 0, 0, 16384};
    else return Sys::fail(d::ENOENT_);
    memset(buf, 0, size);
    memcpy(buf, &iface, sizeof iface);
    return Sys::ok();
  }
  const uint64_t action = a[1];
  const bool copy = action == 4 || action == 16 || action == 26;
  static constexpr uint8_t wildcard[16]{};
  // A copy without an id is the wildcard; one with an id of another length is ERANGE.
  if (copy && a[2] && a[3] != 16) return Sys::fail(d::ERANGE_);
  if (!copy && a[3] != 16) return Sys::fail(d::EINVAL_);
  const uint8_t* want = a[2] ? id : wildcard;

  auto& state = *owner->state;
  if (action == 1) {
    if (!size) return Sys::fail(d::EINVAL_);
    start_route_watch();  // subscribe before sampling
    refresh_route();
  } else if (copy && (action == 4 || g_route_source < 0)) {
    refresh_route();
  }
  shm::Hold hold(state.lock);
  auto clients = state.clients();
  auto flows = state.flows();
  Sys result = Sys::ok();
  switch (action) {
    case 1: {  // ADD
      if (clients.size() == std::size(state.client)) return Sys::fail(d::ENOMEM_);
      NecpClient c{};
      if (!fill_random(c.id, 16)) return Sys::fail(d::EIO_);
      c.id[9] &= ~1;
      memcpy(id, c.id, 16);
      state.client[clients.size()] = c;
      state.nclients = clients.size() + 1;
      break;
    }
    case 2:  // REMOVE
      state.nflows = std::remove_if(flows.begin(), flows.end(),
          [&](const auto& f) { return !memcmp(f.client, id, 16); }) - flows.begin();
      state.nclients = std::remove_if(clients.begin(), clients.end(),
          [&](const auto& c) { return !memcmp(c.id, id, 16); }) - clients.begin();
      stop_unused_route_watch();
      break;
    case 18:  // REMOVE_FLOW
      state.nflows = std::remove_if(flows.begin(), flows.end(),
          [&](const auto& f) { return !memcmp(f.id, id, 16); }) - flows.begin();
      break;
    case 4: case 16: case 26: {  // COPY_RESULT, COPY_UPDATED_RESULT(_FINAL)
      if (!size || !a[4]) return Sys::fail(d::EINVAL_);
      NecpClient* c = nullptr;
      if (!memcmp(want, wildcard, 16)) {
        for (auto& x : clients)
          if (!x.read) { c = &x; break; }
      } else {
        c = state.find(want);
      }
      if (!c) return Sys::fail(d::ENOENT_);
      if (action != 4 && c->read) return Sys::ok();  // nothing new
      uint8_t out[kNecpResultMax];
      size_t n = necp_result(c->id, state.up, out);
      if (size < n) {
        if (action == 26) c->read = true;
        state.sync(fd);
        return Sys::fail(d::EINVAL_);
      }
      memcpy(buf, out, n);
      c->read = true;
      result = Sys::ok(n);
      break;
    }
    case 17: {  // ADD_FLOW
      if (size < 36) return Sys::fail(d::EINVAL_);
      auto* client = state.find(id);
      if (!client) return Sys::fail(d::ENOENT_);
      if (flows.size() == std::size(state.flow)) return Sys::fail(d::ENOMEM_);
      if (!fill_random(buf + 16, 16)) return Sys::fail(d::EIO_);
      buf[25] |= 1;  // a flow's id
      NecpFlow f{};
      memcpy(f.id, buf + 16, 16);
      memcpy(f.client, client->id, 16);
      state.flow[state.nflows++] = f;
      break;
    }
    default: return Sys::fail(d::ENOTSUP_);
  }
  state.sync(fd);
  return result;
}

Sys necp_match_policy(const uint64_t* a) {
  if (!a[2] || !vm::range_in_guest(a[2], 32)) return Sys::fail(d::EFAULT_);
  // XNU necp_aggregate_result is 32 bytes: routing_result at [0],
  // routing_result_parameter (routed interface index) at [1].
  uint32_t res[8]{};
  res[0] = 1;                // NECP_KERNEL_POLICY_RESULT_PASS
  res[1] = kInterfaceIndex;  // en0
  memcpy(gp<void>(a[2]), res, sizeof res);
  return Sys::ok();
}

Sys necp_session_action(const uint64_t* a) {
  if (fcntl(static_cast<int>(a[0]), F_GETFD) < 0) return Sys::fail(d::EBADF_);
  if (a[3] && (!a[2] || !vm::range_in_guest(a[2], a[3]))) return Sys::fail(d::EFAULT_);
  if (a[5] && (!a[4] || !vm::range_in_guest(a[4], a[5]))) return Sys::fail(d::EFAULT_);
  if (a[4] && a[5]) {
    memset(gp<void>(a[4]), 0, a[5]);
    if (a[1] == 1 && a[5] >= 4) {  // NECP_SESSION_ACTION_POLICY_ADD
      static std::atomic<uint32_t> next_policy{1};
      uint32_t pid = next_policy.fetch_add(1, std::memory_order_relaxed);
      if (!pid) pid = next_policy.fetch_add(1, std::memory_order_relaxed);
      memcpy(gp<void>(a[4]), &pid, sizeof pid);
    }
  }
  return Sys::ok();
}

// Minimal RFC 1035 IPv4 A-record resolver against /etc/resolv.conf for plain Linux hosts
// (where Android's /dev/socket/dnsproxyd does not exist and static glibc NSS is unavailable).
void resolve4_linux_dns(const char* name, size_t name_len, uint8_t* out, size_t cap, size_t* len) {
  // A fully qualified name can have a final dot after its 253 characters.
  if (name_len && name[name_len - 1] == '.') --name_len;
  if (cap < 4 || name_len == 0 || name_len > 253) return;
  char host[256];
  memcpy(host, name, name_len);
  host[name_len] = 0;
  in_addr literal{};
  if (inet_pton(AF_INET, host, &literal) == 1) {
    memcpy(out, &literal, 4);
    *len = 4;
    return;
  }

  struct Nameserver {
    sockaddr_storage addr{};
    socklen_t len = 0;
    int family = AF_UNSPEC;
  };
  Nameserver servers[4];
  int nservers = 0;
  auto add_server = [&](const char* ip_in) {
    if (nservers >= 4) return;
    char ip[96];
    snprintf(ip, sizeof ip, "%s", ip_in);
    in_addr v4{};
    if (inet_pton(AF_INET, ip, &v4) == 1) {
      auto* sa = reinterpret_cast<sockaddr_in*>(&servers[nservers].addr);
      sa->sin_family = AF_INET;
      sa->sin_port = htons(53);
      sa->sin_addr = v4;
      servers[nservers].len = sizeof(sockaddr_in);
      servers[nservers].family = AF_INET;
      ++nservers;
      return;
    }
    uint32_t scope = 0;
    if (char* pct = strchr(ip, '%')) {
      *pct = 0;
      scope = if_nametoindex(pct + 1);
      if (!scope) return;
    }
    in6_addr v6{};
    if (inet_pton(AF_INET6, ip, &v6) == 1) {
      auto* sa6 = reinterpret_cast<sockaddr_in6*>(&servers[nservers].addr);
      sa6->sin6_family = AF_INET6;
      sa6->sin6_port = htons(53);
      sa6->sin6_addr = v6;
      sa6->sin6_scope_id = scope;
      servers[nservers].len = sizeof(sockaddr_in6);
      servers[nservers].family = AF_INET6;
      ++nservers;
    }
  };
  // The app publishes the default network's DNS servers (NetworkLink): on Android the
  // resolver socket above is not connectable from an app UID, and there is no
  // /etc/resolv.conf, so these are the only usable servers on phones. The companion
  // app change withholds this file's servers while Private DNS is active on the
  // default network, so strict Private DNS never falls back to plaintext UDP here.
  {
    char pathbuf[path::kMax + 32];
    snprintf(pathbuf, sizeof pathbuf, "%s/../network-dns", path::root());
    if (FILE* f = fopen(pathbuf, "r")) {
      char line[128];
      while (nservers < 4 && fgets(line, sizeof line, f)) {
        char ip[96];
        if (sscanf(line, " %95s", ip) == 1) add_server(ip);
      }
      fclose(f);
    }
  }
  if (FILE* f = fopen("/etc/resolv.conf", "r")) {
    char line[256];
    while (nservers < 4 && fgets(line, sizeof line, f)) {
      char ip[96];
      if (sscanf(line, " nameserver %95s", ip) != 1) continue;
      add_server(ip);
    }
    fclose(f);
  }
  if (nservers == 0) return;

  uint8_t pkt[512];
  uint16_t txid = 0;
  if (!fill_random(reinterpret_cast<uint8_t*>(&txid), sizeof txid)) return;
  memset(pkt, 0, 12);
  pkt[0] = static_cast<uint8_t>(txid >> 8);
  pkt[1] = static_cast<uint8_t>(txid & 0xff);
  pkt[2] = 0x01;  // RD = 1
  pkt[5] = 0x01;  // QDCOUNT = 1
  size_t qlen = 12;
  const char* p = host;
  while (*p) {
    const char* dot = strchr(p, '.');
    size_t l = dot ? static_cast<size_t>(dot - p) : strlen(p);
    if (l == 0) { if (!dot) break; p = dot + 1; continue; }
    if (l > 63 || qlen + 1 + l + 5 > sizeof pkt) return;
    pkt[qlen++] = static_cast<uint8_t>(l);
    memcpy(pkt + qlen, p, l);
    qlen += l;
    if (!dot) break;
    p = dot + 1;
  }
  pkt[qlen++] = 0;
  pkt[qlen++] = 0; pkt[qlen++] = 1;  // QTYPE = A
  pkt[qlen++] = 0; pkt[qlen++] = 1;  // QCLASS = IN

  auto skip_name = [](const uint8_t* buf, size_t blen, size_t off) -> size_t {
    for (int hops = 0; hops < 64 && off < blen; ++hops) {
      uint8_t b = buf[off];
      if (b == 0) return off + 1;
      if ((b & 0xc0) == 0xc0) return (off + 2 <= blen) ? off + 2 : blen + 1;
      off += 1 + b;
    }
    return blen + 1;
  };

  auto question_matches = [&](const uint8_t* resp, size_t rlen) -> bool {
    if (rlen < qlen) return false;
    // Compare QNAME labels case-insensitively and QTYPE/QCLASS exactly.
    size_t off = 12;
    while (off < qlen - 4) {
      uint8_t lbl = pkt[off];
      if (resp[off] != lbl) return false;
      ++off;
      if (lbl == 0) break;
      if (off + lbl > qlen - 4) return false;
      for (uint8_t k = 0; k < lbl; ++k) {
        if (tolower(static_cast<unsigned char>(resp[off + k])) !=
            tolower(static_cast<unsigned char>(pkt[off + k])))
          return false;
      }
      off += lbl;
    }
    return off == qlen - 4 && memcmp(resp + off, pkt + off, 4) == 0;
  };

  for (int s = 0; s < nservers && *len == 0; ++s) {
    int fd = socket(servers[s].family, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) continue;
    timeval tv{3, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    uint8_t resp[512];
    ssize_t r = -1;
    if (connect(fd, reinterpret_cast<const sockaddr*>(&servers[s].addr), servers[s].len) == 0 &&
        send(fd, pkt, qlen, MSG_NOSIGNAL) == static_cast<ssize_t>(qlen)) {
      r = recv(fd, resp, sizeof resp, 0);
    }
    close(fd);
    if (r < 12) continue;
    size_t rlen = static_cast<size_t>(r);
    if (resp[0] != pkt[0] || resp[1] != pkt[1]) continue;
    if ((resp[2] & 0x80) == 0) continue;  // QR must be response (1)
    if ((resp[2] & 0x78) != 0) continue;  // OPCODE must be QUERY (0)
    if ((resp[2] & 0x02) != 0) continue;  // TC truncated
    if ((resp[3] & 0x0f) != 0) continue;  // RCODE != NOERROR
    uint16_t qd = static_cast<uint16_t>((resp[4] << 8) | resp[5]);
    uint16_t an = static_cast<uint16_t>((resp[6] << 8) | resp[7]);
    if (qd != 1 || !question_matches(resp, rlen)) continue;
    size_t off = qlen;
    for (uint16_t i = 0; i < an && off < rlen && *len + 4 <= cap; ++i) {
      off = skip_name(resp, rlen, off);
      if (off + 10 > rlen) break;
      uint16_t rtype = static_cast<uint16_t>((resp[off] << 8) | resp[off + 1]);
      uint16_t rclass = static_cast<uint16_t>((resp[off + 2] << 8) | resp[off + 3]);
      uint16_t rdlen = static_cast<uint16_t>((resp[off + 8] << 8) | resp[off + 9]);
      off += 10;
      if (off + rdlen > rlen) break;
      if (rtype == 1 && rclass == 1 && rdlen == 4) {
        memcpy(out + *len, resp + off, 4);
        *len += 4;
      }
      off += rdlen;
    }
  }
}
}  // namespace

bool net_loopback(const sockaddr_storage& addr) { return loopback(addr); }

bool net_route_fd(int fd) {
  if (!g_has_routes) return false;
  sockaddr_un local{}, peer{};
  socklen_t len = sizeof local, n = sizeof peer;
  return getsockname(fd, reinterpret_cast<sockaddr*>(&local), &len) == 0 &&
         local.sun_family == AF_UNIX && len > offsetof(sockaddr_un, sun_path) + 1 &&
         len <= sizeof local && !local.sun_path[0] &&
         getpeername(fd, reinterpret_cast<sockaddr*>(&peer), &n) == 0 && n == len &&
         !memcmp(&local, &peer, len);
}

// A network-v4 file can outlive its publisher, e.g. a standalone guest
// running against the app root. Check even when inotify is available.
void necp_route_tick() {
  if (!g_has_necp) return;
  std::lock_guard<std::mutex> lock(g_necp_lock);
  if (have_clients()) refresh_route();
  else stop_unused_route_watch();
}

// Called by the epoll thread, independently of any guest call on the descriptor.
void necp_route_event() {
  std::lock_guard<std::mutex> lock(g_necp_lock);
  if (g_route_source < 0) return;  // last client already closed
  alignas(inotify_event) char buf[4096];
  ssize_t n = read(g_route_source, buf, sizeof buf);
  for (ssize_t pos = 0; pos < n;) {
    const auto* e = reinterpret_cast<const inotify_event*>(buf + pos);
    if ((e->mask & IN_Q_OVERFLOW) || (e->len && !strcmp(e->name, "network-v4"))) {
      refresh_route();
      break;
    }
    pos += sizeof(*e) + e->len;
  }
}

bool net_ctl_fd(int fd) {
  if (!g_has_nstat.load(std::memory_order_acquire) || fd < 0) return false;
  std::lock_guard<std::mutex> lock(g_ctl_lock);
  for (const auto& s : g_ctl_sockets)
    if (s.fd == fd && s.ctl_id == kNstatCtlId) return true;
  return false;
}

Sys net_ctl_write(int fd, const void* buf, size_t len) {
  if (len > 65536) return Sys::fail(d::EINVAL_);
  if (!buf && len) return Sys::fail(d::EFAULT_);
  std::lock_guard<std::mutex> lock(g_ctl_lock);
  for (auto& s : g_ctl_sockets) {
    if (s.fd == fd && s.ctl_id == kNstatCtlId) {
      ntstat::handle_message(s, static_cast<const uint8_t*>(buf), len);
      return Sys::ok(len);
    }
  }
  return Sys::fail(d::EBADF_);
}

void net_fd_closed(int fd) {
  set_inert_ctl(fd, false);
  clear_ip_rx(fd);
  wifi::on_fd_closed(fd);
  ctl_close(fd);
  if (!g_has_necp) return;
  std::lock_guard<std::mutex> lock(g_necp_lock);
  if (fd == g_route_source) {
    g_route_source = -1;
    start_route_watch();
    return;
  }
  auto* desc = necp_descriptor(fd);
  if (!desc) return;
  std::erase(desc->fds, fd);
  if (desc->fds.empty()) {
    std::erase_if(g_necp, [](const auto& d) { return d.fds.empty(); });
    stop_unused_route_watch();
    g_has_necp = !g_necp.empty();
  }
}

void necp_duplicated(int from, int to, bool clofork, bool fileport) {
  if (!g_has_necp || from == to) return;
  std::lock_guard<std::mutex> lock(g_necp_lock);
  if (auto* desc = necp_descriptor(from)) desc->fds.push_back({to, clofork, fileport});
}

// Darwin's FD_CLOFORK (sys/fcntl.h) has no Linux fcntl counterpart.
int necp_clofork(int fd, int flags) {
  if (!g_has_necp) return 0;
  std::lock_guard<std::mutex> lock(g_necp_lock);
  for (auto& desc : g_necp) {
    for (auto& f : desc.fds) {
      if (f.number != fd) continue;
      if (flags >= 0) f.clofork = flags & 2;
      return f.clofork ? 2 : 0;
    }
  }
  return 0;
}

void necp_before_fork() { g_necp_lock.lock(); g_ctl_lock.lock(); }
void necp_after_fork() { g_ctl_lock.unlock(); g_necp_lock.unlock(); }

// XNU necp_open sets FP_CLOFORK and FP_CLOEXEC. A plain duplicate clears
// both. Apply CLOFORK before spawn file actions, CLOEXEC after them.
void necp_reset(NecpReset how) {
  {
    std::lock_guard<std::mutex> lock(g_ctl_lock);
    if (how == NecpReset::Exec || how == NecpReset::Fork) {
      for (const auto& s : g_ctl_sockets)
        if (s.peer >= 0) close(s.peer);
      g_ctl_sockets.clear();
      g_has_nstat.store(false, std::memory_order_release);
    }
  }
  if (!g_has_necp) return;
  std::lock_guard<std::mutex> lock(g_necp_lock);
  if (g_route_source >= 0) close(g_route_source);
  g_route_source = -1;
  // Keep these numbers occupied until any surviving clients have their new
  // watch and epoll. Otherwise a just-closed fd still looks open to the child.
  std::vector<int> closing;
  for (auto& desc : g_necp) {
    std::erase_if(desc.fds, [&](const auto& f) {
      // fileport owns its private duplicate across exec and has already closed
      // it in a forked child. Only remove the child's bookkeeping here.
      if (f.fileport) return how != NecpReset::Exec;
      bool drop = how == NecpReset::Exec ? (fcntl(f.number, F_GETFD) & FD_CLOEXEC) : f.clofork;
      if (!drop) return false;
      closing.push_back(f.number);
      return true;
    });
  }
  std::erase_if(g_necp, [](const auto& d) { return d.fds.empty(); });
  g_has_necp = !g_necp.empty();
  if (how != NecpReset::Spawn && have_clients()) {
    start_route_watch();
    refresh_route();
  }
  for (int fd : closing) close(fd);
}

// A private loopback socket's name goes when its last descriptor does (in any process: a
// duplicate keeps it): net_lo_closing gives its port before a close, net_lo_closed takes the
// name away after it if nothing has it now. A name left by a process that ended is taken
// over by the next socket for the port (lo_convert).
int net_lo_closing(int fd) { return g_has_loopback ? lo_bound_port(fd) : -1; }

// After a failed send without an address (errno as the host left it): a connected private
// socket whose server went away is connected again to its port's server, if one is there now
// (true: send again). Otherwise its send is refused, as a connected UDP socket's is.
bool net_lo_reconnect(int fd) {
  int error = errno;
  if (error != ECONNREFUSED && error != ENOTCONN) return false;
  int own = g_has_loopback ? lo_bound_port(fd) : -1;
  int port = own < 0 ? 0 : g_lo_peers[own].load();
  if (!port) {
    errno = error;
    return false;
  }
  LoDir dir;
  sockaddr_un un{};
  socklen_t len = 0;
  if (lo_name(static_cast<uint32_t>(port), &un, &len, dir) && connect(fd, reinterpret_cast<sockaddr*>(&un), len) == 0)
    return true;
  errno = ECONNREFUSED;
  return false;
}

void net_lo_closed(int port) {
  LoDir dir;
  sockaddr_un un{};
  socklen_t len = 0;
  if (port >= 0 && lo_name(static_cast<uint32_t>(port), &un, &len, dir) && lo_stale(un, len)) unlink(un.sun_path);
}

// The static NDK resolver cannot query this phone's DNS. Use Android's resolver
// socket for AF_INET / SOCK_STREAM results, with the app's default network,
// falling back to /etc/resolv.conf UDP DNS queries on standard Linux hosts.
Sys resolve4(const uint64_t* a) {
  if (!a[5] || a[5] > 254) return Sys::fail(d::EINVAL_);
  if (!vm::range_in_guest(a[4], a[5]) || !vm::range_in_guest(a[3], sizeof(size_t)))
    return Sys::fail(d::EFAULT_);
  const char* name = gp<char>(a[4]);
  for (size_t i = 0; i < a[5]; ++i)
    if (static_cast<unsigned char>(name[i]) <= ' ' || name[i] == '"' || name[i] == '\\')
      return Sys::fail(d::EINVAL_);
  auto* len = gp<size_t>(a[3]);
  size_t cap = *len;
  *len = 0;
  if (!cap) return Sys::ok();
  if (!vm::range_in_guest(a[2], cap)) return Sys::fail(d::EFAULT_);
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return Sys::fail(d::err(errno));
  timeval tv{5, 0};
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  sockaddr_un server{AF_UNIX, "/dev/socket/dnsproxyd"};
  char query[320];
  int n = snprintf(query, sizeof query, "getaddrinfo %.*s ^ 0 2 1 6 0", int(a[5]), name) + 1;
  char status[4];
  bool used_android_dns = false;
  if (connect(fd, reinterpret_cast<sockaddr*>(&server), sizeof server) == 0) {
    used_android_dns = true;
    if (send(fd, query, n, MSG_NOSIGNAL) == n && recv(fd, status, 4, MSG_WAITALL) == 4 &&
        !memcmp(status, "222", 4)) {
      // Presence, flags, family, type, protocol and address length are big-endian.
      // The sockaddr itself is native. No canonical name was requested.
      uint32_t present;
      struct Result { uint32_t header[5]; sockaddr_in addr; uint32_t canon_len; } result;
      static_assert(sizeof(Result) == 40);
      while (*len + 4 <= cap && recv(fd, &present, sizeof present, MSG_WAITALL) == sizeof present && present &&
             recv(fd, &result, sizeof result, MSG_WAITALL) == sizeof result &&
             ntohl(result.header[4]) == sizeof(sockaddr_in) &&
             result.addr.sin_family == AF_INET && !result.canon_len) {
        memcpy(gp<uint8_t>(a[2]) + *len, &result.addr.sin_addr, 4);
        *len += 4;
      }
    }
  }
  close(fd);
  // Only an unreachable resolver socket falls back: a connected dnsproxyd that
  // answers nothing (a negative answer, or strict Private DNS refusing plain
  // queries) is Android's answer to respect, not a cue to retry over UDP.
  if (!used_android_dns) {
    resolve4_linux_dns(name, a[5], gp<uint8_t>(a[2]), cap, len);
  }
  return Sys::ok();
}

bool net_call(int n, const uint64_t* a, Sys* out) {
  int fd = a[0];
  switch (n) {
    case B_socket: *out = open_socket(a[0], a[1], a[2]); return true;
    case B_socketpair: {
      if (!vm::range_in_guest(a[3], sizeof(int[2]))) { *out = Sys::fail(d::EFAULT_); return true; }
      int pair[2];
      int domain = a[0] == 1 ? AF_UNIX : int(a[0]);
      *out = host(socketpair(domain, a[1], a[2], pair));
      if (!out->err) {
        set_inert_ctl(pair[0], false);
        set_inert_ctl(pair[1], false);
        clear_ip_rx(pair[0]);
        clear_ip_rx(pair[1]);
        memcpy(gp<void>(a[3]), pair, sizeof pair);
      }
      return true;
    }
    case B_connectx: {
      // Argument failures before dst.read leave the socket as it was: still waiting (kevent.h).
      struct Endpoints {
        uint32_t srcif;
        uint64_t src;
        uint32_t src_len;
        uint64_t dst;
        uint32_t dst_len;
      };
      if (!vm::range_in_guest(a[1], sizeof(Endpoints))) { *out = Sys::fail(d::EFAULT_); return true; }
      if (a[6] && !vm::range_in_guest(a[6], sizeof(size_t))) { *out = Sys::fail(d::EFAULT_); return true; }
      if (a[7] && !vm::range_in_guest(a[7], sizeof(uint32_t))) { *out = Sys::fail(d::EFAULT_); return true; }
      if (a[5] > 1024) { *out = Sys::fail(d::EINVAL_); return true; }
      std::vector<iovec> iovs;
      if (a[5] > 0) {
        size_t cnt = static_cast<size_t>(a[5]);
        if (!a[4] || !vm::range_in_guest(a[4], cnt * sizeof(iovec))) {
          *out = Sys::fail(d::EFAULT_);
          return true;
        }
        iovs.resize(cnt);
        memcpy(iovs.data(), gp<void>(a[4]), cnt * sizeof(iovec));
        for (const auto& iov : iovs) {
          if (iov.iov_len && !vm::range_in_guest(reinterpret_cast<uint64_t>(iov.iov_base), iov.iov_len)) {
            *out = Sys::fail(d::EFAULT_);
            return true;
          }
        }
      }
      Endpoints ep;
      memcpy(&ep, gp<void>(a[1]), sizeof ep);
      if (ep.srcif && ep.srcif != kInterfaceIndex) { *out = Sys::fail(d::ENOTSUP_); return true; }
      Address dst, src;
      int e = dst.read(ep.dst, ep.dst_len);
      // WebKit retries QUIC path migration indefinitely without NECP flow
      // registrations. Let its TCP candidate win before it starts migrating.
      if (!e && dst.storage.ss_family == AF_INET &&
          reinterpret_cast<sockaddr_in*>(dst.ptr())->sin_port == htons(443) &&
          std::string_view(g_exe_path).ends_with("/com.apple.WebKit.Networking")) {
        int type;
        socklen_t length = sizeof type;
        if (!getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &length) && type == SOCK_DGRAM)
          e = d::err(ENETUNREACH);
      }
      if (!e && ep.src) {
        e = src.read(ep.src, ep.src_len, true);
        bool done = false;
        if (!e) e = lo_route(fd, src, true, &done);
        if (!e && !done && bind(fd, src.ptr(), src.len) < 0) e = d::err(errno);
      }
      bool done;
      if (!e) e = lo_route(fd, dst, false, &done);
      *out = e ? Sys::fail(e) : lo_connected(fd, dst, connect_socket(fd, dst));
      size_t sent = 0;
      if (!out->err && !iovs.empty()) {
        size_t total = 0;
        for (const auto& iov : iovs) total += iov.iov_len;
        msghdr msg{};
        msg.msg_iov = iovs.data();
        msg.msg_iovlen = iovs.size();
        ssize_t sent_n = sendmsg(fd, &msg, MSG_NOSIGNAL);
        if (sent_n >= 0) {
          sent = static_cast<size_t>(sent_n);
        } else if ((errno == ENOENT || errno == ECONNREFUSED) && lo_routed(dst)) {
          sent = total;
        } else {
          *out = Sys::fail(d::err(errno));
        }
      }
      if (!out->err || out->err == d::EINPROGRESS_) {
        if (a[6]) *gp<size_t>(a[6]) = sent;
        if (a[7]) *gp<uint32_t>(a[7]) = 1;
      }
      return true;
    }
    case B_bind: case B_connect: case B_connect_nocancel: {
      Address addr;
      int e = addr.read(a[1], a[2], n == B_bind);
      if (e == d::EAFNOSUPPORT_ && n != B_bind && gp<uint8_t>(a[1])[1] == 32) {
        if (a[2] >= 8 && vm::range_in_guest(a[1], 8)) {
          uint32_t ctl_id = 0;
          memcpy(&ctl_id, gp<uint8_t>(a[1]) + 4, 4);
          ctl_connect(fd, ctl_id);
        }
        *out = Sys::ok();  // PF_SYSTEM control socket
      } else if (e) *out = Sys::fail(e);
      else {
        bool done = false;
        if ((e = lo_route(fd, addr, n == B_bind, &done))) *out = Sys::fail(e);
        else if (done) *out = Sys::ok();
        else *out = n == B_bind ? bind_socket(fd, addr) : lo_connected(fd, addr, connect_socket(fd, addr));
      }
      return true;
    }
    case B_getsockname: case B_getpeername: case B_recvfrom: case B_recvfrom_nocancel: {
      bool recv = n == B_recvfrom || n == B_recvfrom_nocancel;
      uint64_t dst = a[recv ? 4 : 1], len = a[recv ? 5 : 2];
      if ((!recv || dst) && (!vm::range_in_guest(len, 4) ||
          !vm::range_in_guest(dst, std::min(*gp<uint32_t>(len), kAddressMax)))) {
        *out = Sys::fail(d::EFAULT_);
        return true;
      }
      Address addr;
      ssize_t r;
      if (recv) {
        auto receive = [&] {
          return recvfrom(fd, gp<void>(a[1]), a[2], message_flags(a[3]),
                          dst ? addr.ptr() : nullptr, dst ? &addr.len : nullptr);
        };
        r = receive();
        if (r < 0 && errno == EFAULT && memobj::prepare_write(a[1], a[2])) r = receive();
      } else {
        r = n == B_getpeername ? getpeername(fd, addr.ptr(), &addr.len)
                              : getsockname(fd, addr.ptr(), &addr.len);
      }
      if (r >= 0 && dst) addr.write(gp<void>(dst), gp<uint32_t>(len));
      *out = host(r);
      return true;
    }
    case B_sendto: case B_sendto_nocancel: {
      if (net_ctl_fd(fd)) {
        if (a[2] > 65536) { *out = Sys::fail(d::EINVAL_); return true; }
        if (a[2] && !vm::range_in_guest(a[1], a[2])) { *out = Sys::fail(d::EFAULT_); return true; }
        *out = net_ctl_write(fd, gp<void>(a[1]), a[2]);
        return true;
      }
      if (torch::is_inherited_writable(fd)) {
        *out = Sys::fail(d::EPERM_);
        return true;
      }
      Address addr;
      int e = a[4] ? addr.read(a[4], a[5]) : 0;
      bool done;
      if (!e && a[4]) e = lo_route(fd, addr, false, &done);
      bool dgram = !e && local_dgram(fd);
      int sflags = MSG_NOSIGNAL | message_flags(a[3]) | (is_inert_ctl(fd) || dgram ? MSG_DONTWAIT : 0);
      auto send = [&] {
        return sendto(fd, gp<void>(a[1]), a[2], sflags, a[4] ? addr.ptr() : nullptr, a[4] ? addr.len : 0);
      };
      long r = e ? -1 : send();
      if (!e && r < 0 && !a[4] && net_lo_reconnect(fd)) r = send();
      *out = e ? Sys::fail(e) : lo_sent(addr, dgram, r, a[2]);
      return true;
    }
    case B_sendmsg: case B_sendmsg_nocancel: case B_recvmsg: case B_recvmsg_nocancel: {
      const bool recv = n == B_recvmsg || n == B_recvmsg_nocancel;
      if (!recv && torch::is_inherited_writable(fd)) {
        *out = Sys::fail(d::EPERM_);
        return true;
      }
      *out = socket_message(fd, a[1], message_flags(a[2]), recv);
      return true;
    }
    case B_listen:
      *out = listen_socket(fd, static_cast<int>(a[1]));
      if (!out->err) kevent::socket_ready(fd);
      return true;
    case B_accept: case B_accept_nocancel: *out = accept_socket(fd, a[1], a[2]); return true;
    case B_shutdown: *out = host(shutdown(fd, a[1])); return true;
    case B_getsockopt: case B_setsockopt:
      *out = socket_option(fd, a, n == B_getsockopt);
      return true;
    case B_necp_match_policy: *out = necp_match_policy(a); return true;
    case B_necp_open: *out = necp_open(); return true;
    case B_necp_client_action: *out = necp_action(a); return true;
    case B_necp_session_open: *out = host(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)); return true;
    case B_necp_session_action: *out = necp_session_action(a); return true;
    default: return false;
  }
}
}  // namespace idroid::trap
