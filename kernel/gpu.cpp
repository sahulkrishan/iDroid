// SPDX-License-Identifier: GPL-3.0-or-later

#include "gpu.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <initializer_list>
#include <map>
#include <mutex>
#include <new>

#include "fileport.h"
#include "gpu_link.h"
#include "iosurface.h"
#include "log.h"
#include "memobj.h"
#include "path.h"
#include "pidfd.h"
#include "shm.h"
#include "vm.h"

namespace idroid { extern char g_exe_path[1024]; }

namespace idroid::gpu {
namespace {

constexpr int32_t kIOReturnBadArgument = static_cast<int32_t>(0xE00002C2);
constexpr int32_t kIOReturnUnsupported = static_cast<int32_t>(0xE00002C7);
constexpr int32_t kIOReturnNoMemory = static_cast<int32_t>(0xE00002BD);
constexpr int32_t kIOReturnNoResources = static_cast<int32_t>(0xE00002BE);
constexpr int32_t kIOReturnNotOpen = static_cast<int32_t>(0xE00002CD);
constexpr int32_t kIOReturnExclusiveAccess = static_cast<int32_t>(0xE00002C5);
constexpr int32_t kIOReturnNotReady = static_cast<int32_t>(0xE00002D8);
constexpr int32_t kIOReturnAborted = static_cast<int32_t>(0xE00002EB);

// ---- the two interfaces, as their clients speak them ---------------------------------------------
//
// Apple's IOGPU device client (IOGPUDeviceCreateWithOptions in IOGPU.framework, iOS 27.2.1):
// opened with type 1 | options << 16; selector 2 is the device's info (0x218 bytes out),
// selector 0 its configuration (0x40 bytes out), each with no input and at its exact size,
// or there is no device; selector 4 (0x20 bytes out) may fail.
constexpr uint32_t kIOGPUDeviceClient = 1;
constexpr uint32_t kIOGPUSelConfig = 0, kIOGPUSelDeviceInfo = 2;
constexpr uint32_t kIOGPUConfigSize = 0x40, kIOGPUDeviceInfoSize = 0x218;
constexpr uint32_t kIOGPUConfigSharedMemory = 0x20;  // u64: the shared memory's size

// reims-vgpu's own client (its guest/kext/src/RgfxUserClientABI.hpp, selector map 1, and the
// wire's version 3 in crates/reims-vgpu-graphics/include/reims_graphics_wire.h).
constexpr uint32_t kRgfxClient = 0x52474658;  // 'RGFX'
constexpr uint32_t kRgfxSelectorMap = 1;
constexpr uint32_t kRgfxSelFeatures = 3;
constexpr uint32_t kRgfxSelOpenContext = 0x100;
constexpr uint32_t kRgfxSelFree = 0x102;
constexpr uint32_t kRgfxSelWaitCompletions = 0x107;
constexpr uint32_t kRgfxSelSurfaceBlock = 0x109;
constexpr uint32_t kRgfxSelDeviceInfo = 0x10b;
constexpr uint32_t kRgfxWireVersion = 3;
constexpr uint64_t kRgfxAllocationsOffset = 4ull << 20;
constexpr uint32_t kRgfxContextObjIdShift = 40;
constexpr uint64_t kRgfxContextVaBase = 1ull << 46;
constexpr uint64_t kRgfxContextVaSpan = 1ull << 41;
// The feature bits the host acts on as it offers them; from bit 3 a bit holds only where
// the guest's driver took it, and this one takes none.
constexpr uint64_t kRgfxFeaturesUnasked = 7;
// Contexts whose bundle takes no span from the kext hold kRgfxContextVaSpan each of the
// guest's GPU addresses, [1 << 46, 1 << 47): 32 of them.
constexpr uint32_t kContexts = 32;

// ---- the recorded device -------------------------------------------------------------------------

struct Record {
  uint32_t magic;  // "IGDV"
  uint32_t wire_version;
  uint64_t region_size;
  uint64_t features;  // as the host offers them
  uint64_t taken;     // as it read back from a driver that took none
  uint32_t features_ext;
  uint32_t device_info_size;
  uint32_t video_caps_size;
  uint32_t reserved;
};
static_assert(sizeof(Record) == 48);
constexpr uint32_t kRecordMagic = 0x56444749;

// Set before the first fork, and so the same in every process.
bool g_present = false;
// The programs that find no accelerator (--gpu-not), set before the first fork.
constexpr int kMaxKept = 16;
char g_kept[kMaxKept][64];
int g_nkept = 0;
const char* g_allowed[kMaxKept];
int g_nallowed = 0;
Record g_record;
std::vector<uint8_t> g_info;  // the device info, then the video caps

// IOSurface's own alignment of the bytes per row it works out, and the most a host may ask
// for: a page (reims-vgpu's guest/kext/src/RgfxSurfaceRows.hpp).
constexpr uint32_t kSurfaceRowsLeast = 64;
constexpr uint32_t kSurfaceRowsMost = 4096;
// RgfxDeviceInfo (reims_graphics_wire.h, device info version 3): its `version` word at 0, and its
// `linear_row_alignment` word at 0x454, which the host writes where it offers the surfaces'
// pages to every guest, else 0.
constexpr uint32_t kDeviceInfoVersion = 3;
constexpr size_t kDeviceInfoRowAlignmentAt = 0x454;
// From the device info, at adopt (before the first fork).
uint32_t g_surface_rows = kSurfaceRowsLeast;

// The alignment the device info asks IOSurface for, as the guest kext reads it.
uint32_t row_alignment_of(const std::vector<uint8_t>& info, uint32_t info_size) {
  uint32_t version = 0, host = 0;
  if (info_size < kDeviceInfoRowAlignmentAt + sizeof host || info.size() < info_size) return kSurfaceRowsLeast;
  memcpy(&version, info.data(), sizeof version);
  memcpy(&host, info.data() + kDeviceInfoRowAlignmentAt, sizeof host);
  const bool power = host != 0 && (host & (host - 1)) == 0;
  if (version != kDeviceInfoVersion || !power || host <= kSurfaceRowsLeast || host > kSurfaceRowsMost)
    return kSurfaceRowsLeast;
  return host;
}

// ---- contexts ------------------------------------------------------------------------------------

// Who holds each context, by host pid (0: free), in the arena: a number and a range of
// GPU addresses are one process's among all of them.
struct Table {
  shm::Lock lock;
  int32_t holder[kContexts];
};
Table* g_table = nullptr;

// This process's context: slot + 1 is its number.
std::mutex g_lock;
int g_slot = -1;
uint64_t g_window = 0;
// Bumped at the context's close, which lets its waiters go.
std::atomic<uint32_t> g_closes{0};

void give_back() {
  if (g_slot < 0) return;
  shm::Hold hold(g_table->lock);
  if (g_table->holder[g_slot] == getpid()) g_table->holder[g_slot] = 0;
  g_slot = -1;
}

// Takes the device of a record's bytes. `from` names where they came from, for the log.
bool adopt(const char* from, const std::vector<uint8_t>& bytes) {
  Record r{};
  bool ok = bytes.size() >= sizeof r;
  if (ok) {
    memcpy(&r, bytes.data(), sizeof r);
    ok = r.magic == kRecordMagic && r.device_info_size != 0 && r.device_info_size <= (1u << 20) &&
         r.video_caps_size <= (1u << 20) &&
         bytes.size() == sizeof r + r.device_info_size + r.video_caps_size;
  }
  if (!ok) {
    logf("ikernel: %s: not a device record", from);
    return false;
  }
  if (r.wire_version != kRgfxWireVersion) {
    logf("ikernel: %s: the device speaks wire version %u, this kernel %u", from, r.wire_version,
         kRgfxWireVersion);
    return false;
  }
  if (r.region_size < kRgfxAllocationsOffset || (r.region_size & (r.region_size - 1)) != 0 ||
      r.region_size > (4ull << 30)) {
    logf("ikernel: %s: a region of %llu bytes", from, (unsigned long long)r.region_size);
    return false;
  }
  g_record = r;
  g_info.assign(bytes.begin() + sizeof r, bytes.end());
  g_present = true;
  g_surface_rows = row_alignment_of(g_info, r.device_info_size);
  if (g_surface_rows > kSurfaceRowsLeast)
    logf("ikernel: IOSurface aligns the bytes per row and plane offsets it works out to %u, as the "
         "GPU's host takes linear images in place", g_surface_rows);
  return true;
}

// ---- the host (--gpu SOCKET) ---------------------------------------------------------------------
//
// With a host, this process's client lives there (kernel/gpu_link.h): its calls go as they
// are, each on a connection of its own while it is in flight, and what is done here is the
// client's window, the range of this process where the blocks it is given lie, each mapped
// out of the region's file at its region offset.

// The host's socket, "" for none. Set before the first fork.
std::string g_host;
// The handshake peer is shared by this boot's clients, including forked children.
int g_host_pidfd = -1;
pid_t g_host_pid = -1;

// Connections of no client's, for surface and shared event calls from any thread: one a call
// or batch in flight, kept for the next. A fork's child has none of its parent's.
std::mutex g_plain_lock;
std::vector<int> g_plain;      // idle
std::vector<int> g_plain_all;  // includes sockets being connected or waiting for a reply

// The surface RAM's file here: -1 before the first ask, -2 where the host has none.
std::mutex g_ram_lock;
int g_ram_fd = -1;
uint64_t g_ram_size = 0;
dev_t g_ram_dev;
ino_t g_ram_ino;

// When RLIMIT_NOFILE leaves no private slots, SETEXEC file actions can
// close and reuse the cached number without going through fork reset.
bool owns_low_ram_fd() {
  struct stat st;
  return g_ram_fd >= 0 && !fstat(g_ram_fd, &st) && st.st_dev == g_ram_dev && st.st_ino == g_ram_ino;
}

// This process's client at the host (g_lock).
uint64_t g_client = 0, g_key = 0;
int g_region_fd = -1;
std::vector<int> g_idle, g_busy;  // its connections
// Connections whose handshake is in flight: not g_busy yet, but the client's close shuts
// them down too (the handshake holds no lock that close needs).
std::vector<int> g_connecting;
// One connection made at a time (the client's first open must not race another's), but
// never held across the client's close, which takes g_lock alone.
std::mutex g_connect_lock;
uint32_t g_generation = 0;        // bumped at the client's end: a connection of before is stale
std::map<uint64_t, uint64_t> g_blocks;  // region offset -> bytes, mapped in the window
int g_opens = 0;  // the 'RGFX' connections this process holds

// --log frames: this process's calls to the host. The completion thread's sleep is
// left out. Keep the lock off the log write, and out of a fork's child.
struct CallStats {
  uint64_t since_us = 0, calls = 0, calls_us = 0, submits = 0, submits_us = 0, longest_us = 0, failed = 0;
  uint32_t longest_selector = 0;
};
std::mutex g_calls_lock;
CallStats g_calls;

void note_call(uint32_t selector, int32_t result, uint64_t now_us, uint64_t us) {
  CallStats report;
  {
    std::lock_guard<std::mutex> hold(g_calls_lock);
    auto& s = g_calls;
    if (!s.since_us) s.since_us = now_us;
    ++s.calls;
    s.calls_us += us;
    if (result != 0) ++s.failed;
    if (selector == 0x105) ++s.submits, s.submits_us += us;  // object creates and destroys
    if (s.calls == 1 || us > s.longest_us) {
      s.longest_us = us;
      s.longest_selector = selector;
    }
    // Threads sample the clock before taking this lock, so an older call can arrive late.
    // 乱序样本也要计数，先比较时间再做无符号减法。
    if (now_us < s.since_us || now_us - s.since_us < 1000000) return;
    report = s;
    s = {};
    s.since_us = now_us;
  }
  logf("gpu calls: %llu in %llu ms took %.1f ms (longest %.1f); of them %llu creates and destroys, %.1f ms; "
       "host pid %d, longest selector %#x, %llu failed",
       (unsigned long long)report.calls, (unsigned long long)((now_us - report.since_us) / 1000),
       report.calls_us / 1e3, report.longest_us / 1e3, (unsigned long long)report.submits,
       report.submits_us / 1e3, getpid(), report.longest_selector, (unsigned long long)report.failed);
}

bool connect_host(int fd) {
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  const size_t len = g_host.size();
  memcpy(addr.sun_path, g_host.data(), len);
  if (g_host[0] == '@') addr.sun_path[0] = 0;  // the abstract namespace
  return connect(fd, reinterpret_cast<sockaddr*>(&addr),
                 static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + len)) == 0;
}

int dial() {
  int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  if (fd >= 0 && !connect_host(fd)) {
    ::close(fd);
    return -1;
  }
  return fd;
}

// One request and its reply. The reply's bytes past its header land in `bytes`, a file it
// carries in *passed.
bool exchange(int fd, const gpulink::Request& rq, const void* struct_in, gpulink::Reply& rp,
              std::vector<uint8_t>& bytes, int* passed = nullptr) {
  iovec out[2] = {{const_cast<gpulink::Request*>(&rq), sizeof rq},
                  {const_cast<void*>(struct_in), rq.struct_in_size}};
  msghdr msg{};
  msg.msg_iov = out;
  msg.msg_iovlen = rq.struct_in_size ? 2 : 1;
  ssize_t n;
  do n = sendmsg(fd, &msg, MSG_NOSIGNAL);
  while (n < 0 && errno == EINTR);
  if (n != static_cast<ssize_t>(sizeof rq + rq.struct_in_size)) return false;
  const bool small_reply = rq.op != gpulink::kHello && rq.struct_out_max <= 256;
  alignas(gpulink::Reply) uint8_t small_buf[sizeof rp + 256];
  uint8_t* recv_buf = small_buf;
  size_t recv_cap = sizeof small_buf;
  if (!small_reply) {
    static thread_local std::vector<uint8_t> tls_large_buf;
    constexpr size_t want = sizeof rp + gpulink::kStructMax;
    if (tls_large_buf.size() < want) tls_large_buf.resize(want);
    recv_buf = tls_large_buf.data();
    recv_cap = want;
  }
  iovec in = {recv_buf, recv_cap};
  alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))];
  msghdr reply{};
  reply.msg_iov = &in;
  reply.msg_iovlen = 1;
  reply.msg_control = control;
  reply.msg_controllen = sizeof control;
  do n = recvmsg(fd, &reply, MSG_CMSG_CLOEXEC);
  while (n < 0 && errno == EINTR);
  if (n < 0) return false;  // No control message was received.
  int got = -1;
  for (cmsghdr* cm = CMSG_FIRSTHDR(&reply); cm; cm = CMSG_NXTHDR(&reply, cm))
    if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) memcpy(&got, CMSG_DATA(cm), sizeof got);
  bool ok = n >= static_cast<ssize_t>(sizeof rp) && (reply.msg_flags & MSG_TRUNC) == 0;
  if (ok) {
    memcpy(&rp, recv_buf, sizeof rp);
    ok = sizeof rp + rp.struct_out_size == static_cast<size_t>(n) && rp.scalars_out <= gpulink::kScalars;
  }
  if (ok) {
    if (rp.struct_out_size) bytes.assign(recv_buf + sizeof rp, recv_buf + n);
    else bytes.clear();
  }
  if (ok && passed) *passed = got;
  else if (got >= 0) ::close(got);
  return ok;
}

// A connection of this process's client for one call, the client opened at the first.
// When require_open is true, returns -2 if the shared client has no open contexts (g_opens == 0).
int take_connection(uint32_t* generation, bool require_open = false) {
  {
    std::lock_guard<std::mutex> hold(g_lock);
    if (require_open && g_opens == 0) return -2;
    *generation = g_generation;
    if (!g_idle.empty()) {
      int fd = g_idle.back();
      g_idle.pop_back();
      g_busy.push_back(fd);
      return fd;
    }
  }
  // The handshake below waits for the host's reply, so it holds no lock that the
  // client's close needs: that close is what shuts it down (g_connecting).
  std::lock_guard<std::mutex> making(g_connect_lock);
  uint64_t client = 0, key = 0;
  {
    std::lock_guard<std::mutex> hold(g_lock);
    if (*generation != g_generation) return -2;
    if (!g_idle.empty()) {
      int fd = g_idle.back();
      g_idle.pop_back();
      g_busy.push_back(fd);
      return fd;
    }
    client = g_client;
    key = g_key;
  }
  const int fd = dial();
  if (fd < 0) {
    logf("ikernel: the GPU's host at %s is gone (errno %d)", g_host.c_str(), errno);
    return -1;
  }
  {
    std::lock_guard<std::mutex> hold(g_lock);
    if (*generation != g_generation) {
      ::close(fd);
      return -2;
    }
    g_connecting.push_back(fd);
  }
  gpulink::Request rq{};
  rq.magic = gpulink::kMagic;
  rq.op = client ? gpulink::kAttach : gpulink::kOpen;
  rq.client = client;
  rq.key = key;
  gpulink::Reply rp{};
  std::vector<uint8_t> bytes;
  int region = -1;
  const bool answered = exchange(fd, rq, nullptr, rp, bytes, &region);
  std::lock_guard<std::mutex> hold(g_lock);
  auto it = std::find(g_connecting.begin(), g_connecting.end(), fd);
  if (it != g_connecting.end()) g_connecting.erase(it);
  if (!answered || rp.result != 0 || (!client && region < 0)) {
    if (region >= 0) ::close(region);
    ::close(fd);
    return -1;
  }
  if (*generation != g_generation) {
    // The client ended under the handshake: this connection is of no one's.
    if (region >= 0) ::close(region);
    ::close(fd);
    return -2;
  }
  if (!g_client) {
    g_client = rp.client;
    g_key = rp.key;
    g_region_fd = region;
  } else if (region >= 0) {
    ::close(region);
  }
  g_busy.push_back(fd);
  return fd;
}

void give_connection(int fd, uint32_t generation, bool good) {
  std::lock_guard<std::mutex> hold(g_lock);
  auto it = std::find(g_busy.begin(), g_busy.end(), fd);
  if (it != g_busy.end()) {
    *it = g_busy.back();
    g_busy.pop_back();
  }
  // One of a client that has ended since, or that failed, is not used again. A failed one
  // ends the client at the host, as any of its connections' ends does, so live attached sockets
  // stay pooled in g_idle rather than closing overflow ones.
  if (good && generation == g_generation) g_idle.push_back(fd);
  else ::close(fd);
}

// The client's end here (g_lock held): its connections closed, which is its close at the
// host, the calls in flight on them let go. The window's range is the caller's to drop.
void end_client() {
  for (int fd : g_idle) ::close(fd);
  g_idle.clear();
  // A call in flight holds its connection, and closes it as it returns. A handshake in
  // flight is shut down the same way: its owner sees the end and gives the connection up.
  for (int fd : g_busy) shutdown(fd, SHUT_RDWR);
  for (int fd : g_connecting) shutdown(fd, SHUT_RDWR);
  g_connecting.clear();
  if (g_region_fd >= 0) ::close(g_region_fd);
  g_region_fd = -1;
  g_client = g_key = 0;
  g_blocks.clear();
  g_generation++;
}

// The shared events' ports no process holds any more, which the host has yet to hear of
// (in the arena: the process that let go of the last right may be one that is ending).
struct GonePorts {
  shm::Lock lock;
  uint32_t count;
  uint64_t names[512];
};
GonePorts* g_gone = nullptr;

// A request of no client's, on `fd`: the reply's result, kIOReturnNotReady where the host is
// gone.
int32_t plain_call(int fd, gpulink::Op op, std::initializer_list<uint64_t> in, uint64_t* out0 = nullptr) {
  gpulink::Request rq{};
  rq.magic = gpulink::kMagic;
  rq.op = op;
  for (uint64_t v : in) rq.in[rq.scalars_in++] = v;
  gpulink::Reply rp{};
  std::vector<uint8_t> bytes;
  if (!exchange(fd, rq, nullptr, rp, bytes)) return kIOReturnNotReady;
  if (out0) *out0 = rp.out[0];
  return rp.result;
}

void close_plain() {
  for (int fd : g_plain_all) ::close(fd);
  g_plain_all.clear();
  g_plain.clear();
}

// Each idle clientless socket holds a gpu-client-* thread in gpu-host, so keep at most one warm
// socket per guest process and close burst overflow sockets on return.
constexpr size_t kMaxIdlePlain = 1;

void give_plain(int fd, bool good) {
  std::lock_guard<std::mutex> hold(g_plain_lock);
  if (good && fd >= fileport::kPrivate && g_plain.size() < kMaxIdlePlain) {
    g_plain.push_back(fd);
    return;
  }
  std::erase(g_plain_all, fd);
  ::close(fd);
}

// spawn's CLOEXEC_DEFAULT closes the low descriptors, and a shell can reuse
// their numbers for unrelated files before its first GPU call.
int prefer_private(int fd) {
  if (fd >= fileport::kPrivate) return fd;
  const int high = fcntl(fd, F_DUPFD_CLOEXEC, fileport::kPrivate);
  if (high < 0) return fd;
  ::close(fd);
  return high;
}

int take_plain() {
  int fd;
  {
    std::lock_guard<std::mutex> hold(g_plain_lock);
    if (!g_plain.empty()) {
      fd = g_plain.back();
      g_plain.pop_back();
      return fd;
    }
    // fork 必须看到所有已创建的连接，包括正在连接或等回复的。收发期间不持锁。
    fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    // A low fd can serve this call but cannot be cached across spawn's CLOEXEC_DEFAULT.
    fd = prefer_private(fd);
    g_plain_all.push_back(fd);
  }
  if (connect_host(fd)) return fd;
  give_plain(fd, false);
  return -1;
}

int32_t any_call(gpulink::Op op, std::initializer_list<uint64_t> in, uint64_t* out0 = nullptr) {
  if (g_host.empty()) return kIOReturnUnsupported;
  const int fd = take_plain();
  if (fd < 0) return kIOReturnNotReady;
  const int32_t r = plain_call(fd, op, in, out0);
  // 断链时主机可能已经分配了事件名，不可重发同一请求。
  give_plain(fd, r != kIOReturnNotReady);
  return r;
}

// Tells the host of the ports that went since the last call.
void tell_gone_ports() {
  if (!g_gone) return;
  std::vector<uint64_t> names;
  {
    shm::Hold hold(g_gone->lock);
    if (!g_gone->count) return;
    names.assign(g_gone->names, g_gone->names + g_gone->count);
    g_gone->count = 0;
  }
  // Keep one connection for the batch. On a broken link, resume with the next name.
  int fd = -1;
  for (uint64_t name : names) {
    if (fd < 0) fd = take_plain();
    if (fd < 0) return;
    if (plain_call(fd, gpulink::kEventUnname, {name}) == kIOReturnNotReady) {
      give_plain(fd, false);
      fd = -1;
    }
  }
  if (fd >= 0) give_plain(fd, true);
}

int32_t host_method(uint32_t selector, std::span<const uint64_t> in, const std::string& struct_in,
                    uint64_t struct_out_max, std::span<uint64_t> out,
                    std::vector<uint8_t>& struct_out, gpulink::Op op = gpulink::kMethod,
                    bool require_open = false) {
  const bool bad_args = in.size() > gpulink::kScalars || out.size() > gpulink::kScalars ||
                        struct_in.size() > gpulink::kStructMax;
  const bool need_surface_prep =
      !bad_args && selector == kRgfxSelSurfaceBlock && in.size() == 6 && op == gpulink::kMethod;
  if (require_open && (bad_args || need_surface_prep)) {
    std::lock_guard<std::mutex> hold(g_lock);
    if (g_opens == 0) return kIOReturnNotOpen;
  }
  if (bad_args) return kIOReturnBadArgument;
  if (need_surface_prep) {
    // A surface's block in place (base, length, size, 1, IOSurfaceID, cacheable): the host
    // hears where the surface's pixels lie in the surface RAM. One that lies in none is copied.
    uint64_t at = 0, length = 0;
    if (!iosurface::pages_for_gpu(static_cast<uint32_t>(in[4]), in[0], in[1], &at, &length))
      return kIOReturnUnsupported;
    const uint64_t more[] = {in[0], in[1], in[2], in[3], in[4], in[5], at, length};
    return host_method(selector, more, struct_in, struct_out_max, out, struct_out, op, require_open);
  }
  if (selector == kRgfxSelFree && in.size() == 1) {
    // The block leaves the process before the host learns of its release.
    std::lock_guard<std::mutex> hold(g_lock);
    if (require_open && g_opens == 0) return kIOReturnNotOpen;
    auto it = g_blocks.find(in[0]);
    if (it != g_blocks.end()) {
      if (g_window) {
        mmap(reinterpret_cast<void*>(g_window + it->first), it->second, PROT_NONE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
        memobj::bump_maps_gen();
      }
      g_blocks.erase(it);
    }
  }
  uint32_t generation = 0;
  int fd = take_connection(&generation, require_open);
  if (fd == -2) return kIOReturnNotOpen;
  if (fd < 0) return kIOReturnNotReady;
  gpulink::Request rq{};
  rq.magic = gpulink::kMagic;
  rq.op = op;
  rq.selector = selector;
  rq.scalars_in = static_cast<uint32_t>(in.size());
  rq.scalars_out = static_cast<uint32_t>(out.size());
  rq.struct_in_size = static_cast<uint32_t>(struct_in.size());
  rq.struct_out_max = struct_out_max;
  for (size_t i = 0; i < in.size(); ++i) rq.in[i] = in[i];
  gpulink::Reply rp{};
  const bool answered = exchange(fd, rq, struct_in.data(), rp, struct_out);
  give_connection(fd, generation, answered);
  if (!answered) {
    // The client ended under the call (its close here, or the host's end).
    struct_out.clear();
    return selector == kRgfxSelWaitCompletions ? kIOReturnNotOpen : kIOReturnAborted;
  }
  for (size_t i = 0; i < out.size(); ++i) out[i] = rp.out[i];
  if (struct_out.size() > struct_out_max) struct_out.resize(struct_out_max);
  if (rp.result != 0) return rp.result;
  if (selector != kRgfxSelOpenContext && rp.map_size == 0) return 0;
  std::lock_guard<std::mutex> hold(g_lock);
  if (generation != g_generation) return kIOReturnNotOpen;
  if (selector == kRgfxSelOpenContext) {
    // The window: the region's size of this process's addresses, nothing of it mapped yet.
    if (!g_window) g_window = vm::allocate(g_record.region_size);
    if (!g_window) return kIOReturnNoMemory;
    if (out.size() > 4) {
      out[3] = g_window;
      out[4] = g_record.region_size;
    }
  }
  if (rp.map_size != 0) {
    if (!g_window || rp.map_offset > g_record.region_size ||
        rp.map_size > g_record.region_size - rp.map_offset ||
        mmap(reinterpret_cast<void*>(g_window + rp.map_offset), rp.map_size, PROT_READ | PROT_WRITE,
             MAP_SHARED | MAP_FIXED, g_region_fd, static_cast<off_t>(rp.map_offset)) == MAP_FAILED) {
      logf("ikernel: no mapping of the GPU region's block at %#llx (%llu bytes, errno %d)",
           (unsigned long long)rp.map_offset, (unsigned long long)rp.map_size, errno);
      return kIOReturnNoMemory;
    }
    g_blocks[rp.map_offset] = rp.map_size;
    memobj::bump_maps_gen();
  }
  return 0;
}

}  // namespace

bool use_record(const char* host_path) {
  int fd = ::open(host_path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    logf("ikernel: --gpu-record %s: errno %d", host_path, errno);
    return false;
  }
  std::vector<uint8_t> bytes((2u << 20) + sizeof(Record) + 1);
  ssize_t n = read(fd, bytes.data(), bytes.size());
  ::close(fd);
  bytes.resize(n > 0 ? static_cast<size_t>(n) : 0);
  if (!adopt(host_path, bytes)) return false;
  g_table = shm::make<Table>();
  return true;
}

bool use_host(const char* socket_path) {
  g_host = socket_path;
  if (g_host.empty() || g_host.size() >= sizeof(sockaddr_un{}.sun_path)) {
    logf("ikernel: --gpu %s: not a socket's name", socket_path);
    g_host.clear();
    return false;
  }
  int fd = dial();
  if (fd < 0) {
    logf("ikernel: --gpu %s: no host there (errno %d)", socket_path, errno);
    g_host.clear();
    return false;
  }
  gpulink::Request rq{};
  rq.magic = gpulink::kMagic;
  rq.op = gpulink::kHello;
  gpulink::Reply rp{};
  std::vector<uint8_t> bytes;
  const bool ok = exchange(fd, rq, nullptr, rp, bytes) && rp.result == 0 && adopt(socket_path, bytes);
  ucred peer{};
  socklen_t len = sizeof peer;
  if (ok && getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &len) == 0 && peer.pid > 0) {
    g_host_pid = peer.pid;
    // Guest CLOEXEC_DEFAULT cleanup closes unnamed low descriptors on spawn.
    const int pfd = pidfd::open(peer.pid);
    if (pfd >= fileport::kPrivate) {
      g_host_pidfd = pfd;
    } else if (pfd >= 0) {
      g_host_pidfd = fcntl(pfd, F_DUPFD_CLOEXEC, fileport::kPrivate);
      ::close(pfd);  // On failure has_host() uses the handshake PID.
    }
  }
  ::close(fd);
  if (!ok) {
    logf("ikernel: --gpu %s: the host gave no device", socket_path);
    g_host.clear();
  }
  if (ok) g_gone = shm::make<GonePorts>();
  return ok;
}

bool present() { return g_present; }
bool is_host_pidfd(int fd) { return fd >= 0 && fd == g_host_pidfd; }
bool has_host() {
  if (!g_present || g_host.empty() || g_host_pid <= 0) return false;
  if (g_host_pidfd < 0) return kill(g_host_pid, 0) == 0 || errno == EPERM;
  pollfd peer{g_host_pidfd, POLLIN, 0};
  int n;
  do {
    n = poll(&peer, 1, 0);
  } while (n < 0 && errno == EINTR);
  return n == 0;
}

uint32_t surface_row_alignment() { return g_surface_rows; }

void write_corevideo_alignment() {
  const char* root = path::root();
  if (!root || !*root) return;
  char dir[path::kMax], file[path::kMax + 64], fresh[path::kMax + 80];
  snprintf(dir, sizeof dir, "%s/private/var/preferences", root);
  snprintf(file, sizeof file, "%s/com.apple.corevideo.plist", dir);
  snprintf(fresh, sizeof fresh, "%s.new", file);
  char plist[512];
  const int n = snprintf(plist, sizeof plist,
                         "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                         "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
                         "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
                         "<plist version=\"1.0\">\n<dict>\n"
                         "\t<key>corevideo_minimum_alignment</key>\n\t<integer>%u</integer>\n"
                         "</dict>\n</plist>\n",
                         g_surface_rows);
  // The same file already there: nothing to write.
  if (int fd = ::open(file, O_RDONLY | O_CLOEXEC); fd >= 0) {
    char have[sizeof plist];
    const ssize_t got = read(fd, have, sizeof have);
    ::close(fd);
    if (got == n && memcmp(have, plist, n) == 0) return;
  }
  mkdir(dir, 0755);
  int fd = ::open(fresh, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  bool ok = fd >= 0 && write(fd, plist, n) == n;
  if (fd >= 0) ok = ::close(fd) == 0 && ok;
  if (ok) ok = rename(fresh, file) == 0;
  if (!ok) {
    logf("ikernel: cannot write %s (errno %d)", file, errno);
    unlink(fresh);
    return;
  }
  logf("ikernel: CoreVideo aligns its buffers' rows to %u bytes (corevideo_minimum_alignment)",
       g_surface_rows);
}

void keep_from(const char* program) {
  if (g_nkept < kMaxKept) snprintf(g_kept[g_nkept++], sizeof g_kept[0], "%s", program);
}

void allow_only(const char* program) {
  if (g_nallowed < kMaxKept) g_allowed[g_nallowed++] = program;
}

bool restricted() { return g_nallowed != 0; }

bool kept_from(const char* program) {
  for (int i = 0; i < g_nkept; ++i)
    if (strcmp(g_kept[i], program) == 0) return true;
  for (int i = 0; i < g_nallowed; ++i)
    if (strcmp(g_allowed[i], program) == 0) return false;
  return restricted();
}

bool kept_from_here() {
  const char* base = strrchr(g_exe_path, '/');
  return kept_from(base ? base + 1 : g_exe_path);
}

int32_t open(uint32_t type) {
  if (!g_present) return kIOReturnUnsupported;
  if (type == kRgfxClient) {
    std::lock_guard<std::mutex> hold(g_lock);
    g_opens++;
    return 0;
  }
  if ((type & 0xffff) == kIOGPUDeviceClient || (type & 0xffff) == 5) return 0;
  return kIOReturnUnsupported;
}

void close(uint32_t type) {
  if (type != kRgfxClient) return;
  std::lock_guard<std::mutex> hold(g_lock);
  if (g_opens > 0) g_opens--;
  if (!g_host.empty()) {
    // The process's connections share its one client at the host, which the last ends.
    if (g_opens > 0) return;
    end_client();
    if (g_window) vm::release(g_window, g_record.region_size);
    g_window = 0;
    return;
  }
  if (g_slot < 0) return;
  give_back();
  if (g_window) vm::release(g_window, g_record.region_size);
  g_window = 0;
  g_closes.fetch_add(1);
  shm::wake_all(&g_closes);
}

void reset() {
  {
    std::lock_guard<std::mutex> hold(g_calls_lock);
    g_calls = {};
  }
  std::lock_guard<std::mutex> hold(g_lock);
  g_opens = 0;
  g_window = 0;  // vm::reset dropped it
  if (!g_host.empty()) {
    end_client();
    return;
  }
  give_back();
}

void before_fork() {
  g_plain_lock.lock();
  // Keep recvmsg, relocation and cache publication on one side of fork.
  g_ram_lock.lock();
}

void after_fork(bool child) {
  g_ram_lock.unlock();
  if (child) close_plain();
  g_plain_lock.unlock();
}

void reset_after_fork() {
  // The parent's client is the parent's: its connections are only closed here, which ends
  // nothing while the parent holds them, and its window's range is free again.
  new (&g_lock) std::mutex();
  new (&g_connect_lock) std::mutex();
  new (&g_plain_lock) std::mutex();
  close_plain();  // also called on execve without a fork
  new (&g_ram_lock) std::mutex();
  // Exec can also reach here without before_fork. Drop low slots before
  // file actions, closing only a descriptor that still names our backing.
  if (g_ram_fd < fileport::kPrivate) {
    if (owns_low_ram_fd()) ::close(g_ram_fd);
    g_ram_fd = -1;
    g_ram_size = 0;
  }
  new (&g_calls_lock) std::mutex();
  g_calls = {};
  if (g_host.empty()) {
    g_slot = -1;  // the parent's, by its pid in the table
  } else {
    for (int fd : g_idle) ::close(fd);
    for (int fd : g_busy) ::close(fd);
    for (int fd : g_connecting) ::close(fd);
    g_idle.clear();
    g_busy.clear();
    g_connecting.clear();
    if (g_region_fd >= 0) ::close(g_region_fd);
    g_region_fd = -1;
    g_client = g_key = 0;
    g_blocks.clear();
  }
  if (g_window) vm::release(g_window, g_record.region_size);
  g_window = 0;
  g_opens = 0;
}

int32_t method(uint32_t type, uint32_t selector, std::span<const uint64_t> in,
               const std::string& struct_in, uint64_t struct_out_max, std::span<uint64_t> out,
               std::vector<uint8_t>& struct_out) {
  struct_out.clear();
  if (!g_present) return kIOReturnUnsupported;

  if (type != kRgfxClient) {
    // The IOGPU base's device client.
    if (!in.empty() || !out.empty() || !struct_in.empty()) return kIOReturnUnsupported;
    if (selector == kIOGPUSelDeviceInfo && struct_out_max == kIOGPUDeviceInfoSize) {
      // All zero: its u32 at 0x14 counts a table the base reads, and this device has none.
      struct_out.assign(kIOGPUDeviceInfoSize, 0);
      return 0;
    }
    if (selector == kIOGPUSelConfig && struct_out_max == kIOGPUConfigSize) {
      // No memory of the GPU's own (0x10); the shared memory is the region's.
      struct_out.assign(kIOGPUConfigSize, 0);
      memcpy(struct_out.data() + kIOGPUConfigSharedMemory, &g_record.region_size, 8);
      return 0;
    }
    return kIOReturnUnsupported;
  }

  if (!g_host.empty()) {
    if (!log_on(Log::kFrames) || selector == kRgfxSelWaitCompletions)
      return host_method(selector, in, struct_in, struct_out_max, out, struct_out, gpulink::kMethod,
                         true);
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    const int32_t r =
        host_method(selector, in, struct_in, struct_out_max, out, struct_out, gpulink::kMethod, true);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    const uint64_t us = static_cast<uint64_t>((t1.tv_sec - t0.tv_sec) * 1000000ll + (t1.tv_nsec - t0.tv_nsec) / 1000);
    const uint64_t now_us = static_cast<uint64_t>(t1.tv_sec) * 1000000ull + static_cast<uint64_t>(t1.tv_nsec) / 1000;
    note_call(selector, r, now_us, us);
    return r;
  }

  switch (selector) {
    case kRgfxSelFeatures:
      // The device's feature word, the kext's own (none of its optional calls are here),
      // and the selector map these numbers are of.
      if (!in.empty() || out.size() != 3) return kIOReturnBadArgument;
      out[0] = (g_record.features & kRgfxFeaturesUnasked) | (g_record.taken & ~kRgfxFeaturesUnasked);
      out[1] = 0;
      out[2] = kRgfxSelectorMap;
      return 0;
    case kRgfxSelDeviceInfo:
      // The device info alone, or with the video caps after it, at its exact size.
      if (!in.empty() || !struct_in.empty()) return kIOReturnBadArgument;
      if (struct_out_max != g_record.device_info_size && struct_out_max != g_info.size())
        return kIOReturnBadArgument;
      struct_out.assign(g_info.begin(), g_info.begin() + static_cast<ptrdiff_t>(struct_out_max));
      return 0;
    case kRgfxSelOpenContext: {
      // The context's number, its object-id and GPU-address bases, and its window: the
      // range of this process where its parts of the region lie, nothing of it mapped yet.
      // Five outputs: a client that asks for the span or a doorbell page reads a kext
      // feature this one does not offer.
      if (!in.empty() || out.size() != 5) return kIOReturnBadArgument;
      std::lock_guard<std::mutex> hold(g_lock);
      if (g_slot >= 0) return kIOReturnExclusiveAccess;
      int slot = -1;
      {
        shm::Hold table(g_table->lock);
        for (uint32_t i = 0; i < kContexts && slot < 0; ++i) {
          int32_t pid = g_table->holder[i];
          // A holder that is gone (killed, or ended without a close) left its slot.
          if (pid == 0 || (kill(pid, 0) != 0 && errno == ESRCH)) slot = static_cast<int>(i);
        }
        if (slot >= 0) g_table->holder[slot] = getpid();
      }
      if (slot < 0) return kIOReturnNoResources;
      g_slot = slot;
      g_window = vm::allocate(g_record.region_size);
      if (!g_window) {
        give_back();
        return kIOReturnNoMemory;
      }
      const uint64_t number = static_cast<uint64_t>(slot) + 1;
      out[0] = number;
      out[1] = number << kRgfxContextObjIdShift;
      out[2] = kRgfxContextVaBase + static_cast<uint64_t>(slot) * kRgfxContextVaSpan;
      out[3] = g_window;
      out[4] = g_record.region_size;
      return 0;
    }
    case kRgfxSelWaitCompletions: {
      // Returns when the count of completions is no longer the one given. With no host
      // nothing completes, so only the context's close ends the wait.
      if (in.empty() || out.size() != 1) return kIOReturnBadArgument;
      uint32_t closes;
      {
        std::lock_guard<std::mutex> hold(g_lock);
        if (g_slot < 0) return kIOReturnNotOpen;
        closes = g_closes.load();
      }
      while (g_closes.load() == closes) shm::wait(&g_closes, closes, -1);
      return kIOReturnNotOpen;
    }
    default:
      return kIOReturnUnsupported;
  }
}

// ---- shared events' ports ------------------------------------------------------------------------

uint64_t event_port_open() {
  if (g_host.empty()) return 0;
  tell_gone_ports();
  uint64_t name = 0;
  return any_call(gpulink::kEventPort, {}, &name) == 0 ? name : 0;
}

int32_t event_method(uint64_t name, uint32_t selector, std::span<const uint64_t> in,
                     std::span<uint64_t> out) {
  // reims-vgpu's kRgfxSharedEventMethodExport and kRgfxSharedEventMethodImport: the context,
  // the event's id and its listen queue's in; the device's status out, and the value for an
  // import.
  constexpr uint32_t kExport = 10, kImport = 11;
  if (g_host.empty()) return kIOReturnUnsupported;
  const bool exporting = selector == kExport;
  if ((!exporting && selector != kImport) || in.size() != 3 || out.size() != (exporting ? 1u : 2u))
    return kIOReturnUnsupported;
  {
    // The caller's context is its client's, which it has open.
    std::lock_guard<std::mutex> hold(g_lock);
    if (g_opens == 0) return kIOReturnBadArgument;
  }
  tell_gone_ports();
  std::vector<uint8_t> none;
  const uint64_t args[] = {name, in[0], in[1], in[2]};
  return host_method(0, args, std::string(), 0, out, none,
                     exporting ? gpulink::kEventExport : gpulink::kEventImport);
}

void event_port_gone(uint64_t name) {
  if (!g_gone) return;
  shm::Hold hold(g_gone->lock);
  if (g_gone->count < sizeof g_gone->names / sizeof g_gone->names[0]) g_gone->names[g_gone->count++] = name;
}

namespace {
// The display's connection to the host: the thread that shows swaps is its only user.
int g_display_fd = -1;
int g_display_pid = 0;

int32_t display_call(gpulink::Op op, std::initializer_list<uint64_t> in, uint64_t* out0 = nullptr) {
  if (g_host.empty()) return kIOReturnUnsupported;
  if (g_display_pid != getpid()) {  // a fork's child: the parent's connection is not its own
    if (g_display_fd >= 0) ::close(g_display_fd);
    g_display_fd = -1;
    g_display_pid = getpid();
  }
  if (g_display_fd < 0) g_display_fd = dial();
  if (g_display_fd < 0) return kIOReturnNotReady;
  const int32_t r = plain_call(g_display_fd, op, in, out0);
  if (r == kIOReturnNotReady) {  // no answer, or the port names no event
    ::close(g_display_fd);
    g_display_fd = -1;
  }
  return r;
}
}  // namespace

bool event_wait(uint64_t name, uint64_t value, uint32_t timeout_ms) {
  return display_call(gpulink::kEventWait, {name, value, timeout_ms}) == 0;
}

void event_signal(uint64_t name, uint64_t value) { display_call(gpulink::kEventSignal, {name, value}); }

gpulink::SwapResult swap_surface(uint32_t surface, uint64_t since_ns, uint64_t period_ns,
                                 uint64_t wait_name, uint64_t wait_value, uint32_t timeout_ms,
                                 uint64_t signal_name, uint64_t signal_value, uint32_t swap,
                                 uint64_t not_before_ns) {
  // A host from before the swap's id and time takes the request without them (gpu_link.h's
  // ask_swap): its swaps are then shown as they were before, with no times told of them.
  static std::atomic<bool> g_plain_swaps{false};
  uint64_t out = 0;
  bool plain = g_plain_swaps.load(std::memory_order_relaxed);
  const int32_t result = gpulink::ask_swap(
      [&](bool whole) {
        out = 0;
        if (whole)
          return display_call(gpulink::kSwap, {surface, since_ns, period_ns, wait_name, wait_value, timeout_ms,
                                               signal_name, signal_value, swap, not_before_ns},
                              &out);
        return display_call(gpulink::kSwap, {surface, since_ns, period_ns, wait_name, wait_value, timeout_ms,
                                             signal_name, signal_value},
                            &out);
      },
      kIOReturnBadArgument, &plain);
  if (plain && !g_plain_swaps.exchange(true, std::memory_order_relaxed))
    logf("ikernel: the GPU's host takes a swap without its id and time: an older one, which tells no swap's time");
  if (result == kIOReturnUnsupported) return gpulink::SwapResult::Separate;
  // A lost reply may follow a completed present. Do not replay it.
  // The caller must retire its registered front before any recovery RPC.
  return gpulink::swap_reply(result == 0, out);
}

void frame_thread(bool compositor) {
  if (g_host.empty()) return;
  // A connection of its own: the display's is the swap thread's alone, and this is asked once
  // a thread.
  const int fd = dial();
  if (fd < 0) return;
  plain_call(fd, gpulink::kFrameThread, {static_cast<uint64_t>(syscall(SYS_gettid)), compositor ? 1ull : 0ull});
  ::close(fd);
}

bool present_surface(uint32_t surface, bool* copied, uint64_t since_ns, uint64_t period_ns, uint32_t swap,
                     uint64_t not_before_ns) {
  uint64_t out = 0;
  const bool shown =
      display_call(gpulink::kPresent, {surface, since_ns, period_ns, swap, not_before_ns}, &out) == 0;
  if (copied) *copied = shown && out == 1;
  return shown;
}

int shown(int* link, Shown* out, int max, uint32_t timeout_ms, unsigned feedback) {
  if (g_host.empty()) return -1;
  if (*link < 0) *link = dial();
  if (*link < 0) return -1;
  gpulink::Request rq{};
  rq.magic = gpulink::kMagic;
  rq.op = gpulink::kShown;
  rq.in[rq.scalars_in++] = timeout_ms;
  if (feedback) rq.in[rq.scalars_in++] = feedback;
  gpulink::Reply rp{};
  std::vector<uint8_t> bytes;
  if (!exchange(*link, rq, nullptr, rp, bytes)) return -1;
  if (rp.result != 0) return -2;
  return gpulink::read_shown(rp, out, max);
}

bool surface_ram(int* fd, uint64_t* size) {
  if (g_host.empty()) return false;
  std::lock_guard<std::mutex> hold(g_ram_lock);
  if (g_ram_fd >= 0 && g_ram_fd < fileport::kPrivate && !owns_low_ram_fd()) {
    g_ram_fd = -1;
    g_ram_size = 0;
  }
  if (g_ram_fd == -1) {
    g_ram_fd = -2;
    const int link = dial();
    if (link >= 0) {
      gpulink::Request rq{};
      rq.magic = gpulink::kMagic;
      rq.op = gpulink::kSurfaceRam;
      gpulink::Reply rp{};
      std::vector<uint8_t> bytes;
      int file = -1;
      if (exchange(link, rq, nullptr, rp, bytes, &file) && rp.result == 0 && file >= 0 && rp.out[0] != 0) {
        int backing = prefer_private(file);
        if (backing < fileport::kPrivate) {
          struct stat st;
          if (fstat(backing, &st) < 0) {
            ::close(backing);
            ::close(link);
            g_ram_fd = -1;
            return false;
          }
          g_ram_dev = st.st_dev;
          g_ram_ino = st.st_ino;
        }
        g_ram_size = rp.out[0];
        g_ram_fd = backing;
      } else if (file >= 0) {
        ::close(file);
      }
      ::close(link);
    }
  }
  if (g_ram_fd < 0) return false;
  *fd = g_ram_fd;
  *size = g_ram_size;
  return true;
}

void surface_lock(uint32_t id, bool read_only) { any_call(gpulink::kSurfaceLock, {id, read_only ? 1u : 0u}); }

bool surface_gone(uint32_t id) { return any_call(gpulink::kSurfaceGone, {id}) == 0; }

}  // namespace idroid::gpu
