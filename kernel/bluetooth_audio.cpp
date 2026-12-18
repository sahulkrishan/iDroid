// SPDX-License-Identifier: GPL-3.0-or-later

// The stock audio server sends A2DP data to bluetoothd on a Skywalk user
// pipe. On 24B156 both services require a channel when the stream opens.
// Only this pair of services, one registered pipe and two keyed ports.
// No kernel/network providers, interfaces or network traffic.
//
// ABI sizes and field offsets: XNU bsd/skywalk/{nexus/os_nexus_private.h,
// channel/os_channel_private.h,packet/os_packet_private.h} for arm64.
// Guest memory contains offsets and indices. Never use them as pointers,
// bounds or layout parameters in the kernel.
#include "bluetooth_audio.h"

#include <fcntl.h>
#include <sys/eventfd.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <utility>

#include "bluetooth.h"
#include "darwin.h"
#include "fileport.h"
#include "gen/trap_names.inc"
#include "shm.h"
#include "trap.h"
#include "vm.h"

namespace idroid::bluetooth::audio {
namespace {
using namespace idroid::gen;
using trap::Sys;
using trap::copy_in;
using trap::copy_out;
namespace d = darwin;

using Id = std::array<uint8_t, 16>;
constexpr unsigned kSlots = 8, kBuffer = 2048, kMetadata = 256;
constexpr unsigned kTx = 512, kRx = 640, kSize = 3 * 16384;
constexpr unsigned kClient = 0, kServer = 1;
constexpr unsigned desc(unsigned ring) { return ring + 512; }
constexpr unsigned meta(unsigned ring, unsigned slot) {
  return (ring == kTx ? 4096 : 8192) + slot * kMetadata;
}
constexpr unsigned buffer(unsigned ring, unsigned slot) {
  return (ring == kTx ? 16384 : 32768) + slot * kBuffer;
}

bool generate(Id& id) {
  return getrandom(id.data(), id.size(), 0) == sizeof id && id != Id{};
}

struct Pipe {
  shm::Lock lock;
  Id instance, key[2];
  uint64_t receiver;
};
Pipe* pipe;

// Local to each service. The descriptor is also the readiness source
// used by the guest. A private socket pair carries the packet boundaries.
struct Channel {
  std::atomic<int> fd{-1};
  uint64_t address = 0;
  Id instance{};
  unsigned port = 0;
  unsigned tx = 0, rx = 0, tail = 0;

  Sys describe(uint64_t info, uint32_t size);
  Sys sync(unsigned mode);
};
Channel channel;
// The daemon opens a separate controller for non-audio providers.
// Register only on a descriptor actually issued by __nexus_open.
std::atomic<int> controllers[] = {-1, -1, -1, -1};
int controller = -1;
Id provider{};

std::atomic<int>* descriptor(int fd) {
  for (auto& entry : controllers) if (entry == fd) return &entry;
  return nullptr;
}

uint64_t retire() {
  pipe->instance = pipe->key[0] = pipe->key[1] = {};
  return std::exchange(pipe->receiver, 0);
}

template <class T> void put(uint8_t* data, unsigned offset, T v) {
  memcpy(data + offset, &v, sizeof v);
}

// One TX and one RX ring with fixed single-fragment packet slots. The
// preamble precedes each metadata record. The library derives addresses
// from the indices on access. The RX ring starts empty, TX has N-1 slots.
void format(uint8_t* mem, unsigned ring) {
  const bool tx = ring == kTx;
  const unsigned offsets = tx ? 368 : 384;
  put(mem, offsets, uint64_t(ring));
  put(mem, offsets + 8, uint64_t(desc(ring)));
  put(mem, ring + 4, tx ? kSlots - 1 : 0u);
  put(mem, ring + 12, kSlots);
  put(mem, ring + 16, kBuffer);
  put(mem, ring + 24, uint16_t(kMetadata));
  put(mem, ring + 30, uint16_t(tx));
  put(mem, ring + 32, uint64_t(buffer(ring, 0) - ring));
  put(mem, ring + 48, uint64_t(meta(ring, 0) - ring));
  put(mem, ring + 56, uint64_t(desc(ring) - ring));
  for (unsigned i = 0; i < kSlots; ++i) {
    put(mem, desc(ring) + 8 * i, i);
    put(mem, desc(ring) + 8 * i + 4, 1u);  // valid metadata index
    const unsigned md = meta(ring, i);
    put(mem, md, uint64_t(i * kMetadata + 16));  // redzone, cookie 0
    put(mem, md + 8, i);
    put(mem, md + 12, 0x00020002u);  // packet, raw
    put(mem, md + 64, UINT32_MAX);
    put(mem, md + 68, i);
    put(mem, md + 72, UINT32_MAX);
    put(mem, md + 76, kBuffer);
    put(mem, md + 168, 0x00010001u);  // one buffer, one fragment
  }
}

Sys Channel::describe(uint64_t info, uint32_t size) {
  if (size != 384) return Sys::fail(d::EINVAL_);
  if (!address) {
    uint64_t addr = 0;
    if (vm::map_anon(&addr, kSize, 0, 1, 3)) return Sys::fail(d::ENOMEM_);
    uint8_t layout[12288]{};
    put(layout, 0, 19u);  // CSM_CURRENT_VERSION
    put(layout, 4, 1u << 31);  // active
    put(layout, 296, 1u);
    put(layout, 300, 1u);
    put(layout, 336, 2u);
    put(layout, 340, 2u);
    format(layout, kTx);
    format(layout, kRx);
    if (!copy_out(addr, layout, sizeof layout)) {
      vm::deallocate(addr, kSize);
      return Sys::fail(d::EFAULT_);
    }
    address = addr;
  }

  uint8_t data[384]{};
  put(data, 0, instance);
  put(data, 20, UINT32_MAX);
  // nxprov_params starts at the first 64-byte boundary.
  put(data, 136, 2u);
  put(data, 140, 2u);
  put(data, 152, 1u);
  put(data, 156, 1u);
  put(data, 160, kSlots);
  put(data, 164, kSlots);
  put(data, 168, kBuffer);
  put(data, 172, kMetadata);
  put(data, 212, 1u);
  put(data, 256, instance);
  put(data, 272, uint16_t(port));
  put(data, 276, 2 * kSlots);
  put(data, 280, uint64_t(kSize));
  put(data, 288, address);
  return copy_out(info, data, sizeof data) ? Sys::ok() : Sys::fail(d::EFAULT_);
}

constexpr unsigned next(unsigned i) { return (i + 1) % kSlots; }

// os_channel_set_slot_properties stores the byte count in the quantum
// and its one buflet. The driver never reads an app-supplied address.
Sys Channel::sync(unsigned mode) {
  if (mode > 1 || !address) return Sys::fail(d::EINVAL_);
  unsigned head;
  const unsigned ring = mode ? kRx : kTx;
  if (!copy_in(&head, address + ring, sizeof head)) return Sys::fail(d::EFAULT_);
  if (head >= kSlots) return Sys::fail(d::EINVAL_);
  uint8_t packet[kBuffer];
  if (ring == kTx) {
    while (tx != head) {
      const uint64_t md = address + meta(kTx, tx);
      uint32_t length, bounds[2];
      if (!copy_in(&length, md + 32, sizeof length) || !copy_in(bounds, md + 80, sizeof bounds))
        return Sys::fail(d::EFAULT_);
      if (!length || length > kBuffer || bounds[0] > kBuffer - length || bounds[1] != length)
        return Sys::fail(d::EINVAL_);
      if (!copy_in(packet, address + buffer(kTx, tx) + bounds[0], length)) return Sys::fail(d::EFAULT_);
      ssize_t n = send(fd, packet, length, MSG_NOSIGNAL | MSG_DONTWAIT);
      if (n < 0) return Sys::fail(d::err(errno));
      tx = next(tx);
    }
    unsigned cursor[] = {(tx + kSlots - 1) % kSlots, tx};
    if (!copy_out(address + kTx + 4, cursor, sizeof cursor)) return Sys::fail(d::EFAULT_);
  } else {
    if ((head + kSlots - rx) % kSlots > (tail + kSlots - rx) % kSlots)
      return Sys::fail(d::EINVAL_);
    rx = head;
    while (next(tail) != rx) {
      ssize_t n = recv(fd, packet, kBuffer, MSG_DONTWAIT | MSG_TRUNC);
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
      if (n < 0) return Sys::fail(d::err(errno));
      if (n == 0 || n > kBuffer) return Sys::fail(d::EPIPE_);
      const uint64_t md = address + meta(kRx, tail);
      uint32_t length = static_cast<uint32_t>(n), bounds[] = {0, length};
      if (!copy_out(address + buffer(kRx, tail), packet, length) ||
          !copy_out(md + 32, &length, 4) || !copy_out(md + 80, bounds, sizeof bounds))
        return Sys::fail(d::EFAULT_);
      tail = next(tail);
    }
    unsigned cursor[] = {tail, rx};
    if (!copy_out(address + kRx + 4, cursor, sizeof cursor)) return Sys::fail(d::EFAULT_);
  }
  return Sys::ok();
}

struct Open {
  uint32_t version, mode, ring;
  uint16_t port;
  Id instance;
  uint64_t key;
  uint32_t length, reserved, threshold[4];
  uint64_t guard;
};
static_assert(sizeof(Open) == 72 && offsetof(Open, instance) == 14);

Sys open_channel(bool server, const uint64_t* a) {
  Open request;
  if (a[1] != sizeof request) return Sys::fail(d::EINVAL_);
  if (!copy_in(&request, a[0], sizeof request)) return Sys::fail(d::EFAULT_);
  if (request.version != 1 || request.mode || request.ring != UINT32_MAX ||
      request.port != (server ? kServer : kClient) || request.length != sizeof(Id))
    return Sys::fail(d::ENOTSUP_);
  Id key;
  if (!copy_in(&key, request.key, sizeof key)) return Sys::fail(d::EFAULT_);
  if (key == Id{} || key != pipe->key[request.port] || request.instance == Id{} ||
      request.instance != pipe->instance) return Sys::fail(d::EACCES_);
  if (channel.fd >= 0) return Sys::fail(d::EBUSY_);
  if (getrandom(&request.guard, sizeof request.guard, 0) != sizeof request.guard) return Sys::fail(d::EIO_);
  if (!copy_out(a[0] + offsetof(Open, guard), &request.guard, sizeof request.guard)) return Sys::fail(d::EFAULT_);
  int fd;
  if (server) {
    if (pipe->receiver) return Sys::fail(d::EBUSY_);
    int ends[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, ends))
      return Sys::fail(d::err(errno));
    pipe->receiver = fileport::keep(ends[kClient]);
    close(ends[kClient]);
    if (!pipe->receiver) {
      close(ends[kServer]);
      return Sys::fail(d::EIO_);
    }
    fd = ends[kServer];
  } else {
    if (!pipe->receiver) return Sys::fail(d::ENOENT_);
    fd = fileport::copy(pipe->receiver);
    if (fd < 0) return Sys::fail(d::EIO_);
    fcntl(fd, F_SETFD, FD_CLOEXEC);
  }
  channel.instance = request.instance;
  channel.port = request.port;
  channel.tx = channel.rx = channel.tail = 0;
  channel.fd = fd;
  return Sys::ok(fd);
}

struct Bind {
  Id instance;
  uint16_t port, padding;
  uint32_t flags;
  Id executable;
  uint64_t key;
  uint32_t length, pid;
};
static_assert(sizeof(Bind) == 56);

Sys run(bool server, int n, const uint64_t* a, uint64_t& release) {
  int fd = static_cast<int>(a[0]);
  if (n == B___channel_open) return open_channel(server, a);
  if (n == B___channel_get_info || n == B___channel_sync) {
    if (fd < 0 || fd != channel.fd || channel.instance != pipe->instance) return Sys::fail(d::EBADF_);
    if (n == B___channel_get_info) return channel.describe(a[1], a[2]);
    if (a[2]) return Sys::fail(d::ENOTSUP_);
    return channel.sync(a[1]);
  }
  if (!server) return Sys::fail(d::ENOTSUP_);
  if (n == B___nexus_open) {
    struct { uint32_t version, reserved; uint64_t guard; } init;
    if (a[1] < sizeof init) return Sys::fail(d::EINVAL_);
    if (!copy_in(&init, a[0], sizeof init)) return Sys::fail(d::EFAULT_);
    if (init.version != 1) return Sys::fail(d::ENOTSUP_);
    auto* entry = descriptor(-1);
    if (!entry) return Sys::fail(d::EMFILE_);
    if (getrandom(&init.guard, sizeof init.guard, 0) != sizeof init.guard) return Sys::fail(d::EIO_);
    if (!copy_out(a[0], &init, sizeof init)) return Sys::fail(d::EFAULT_);
    int ctl = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (ctl < 0) return Sys::fail(d::err(errno));
    *entry = ctl;
    return Sys::ok(ctl);
  }
  if (fd < 0 || !descriptor(fd)) return Sys::fail(d::EBADF_);
  if (n == B___nexus_register) {
    uint32_t reg[64];
    if (a[2] != sizeof reg || a[4] != sizeof(Id)) return Sys::fail(d::EINVAL_);
    if (!copy_in(reg, a[1], sizeof reg)) return Sys::fail(d::EFAULT_);
    // The daemon also requests a general-purpose pipe at startup.
    // Only the fixed, keyed A2DP layout is supported here.
    if (reg[0] != 1 || reg[1] != 0x41f || reg[33] != 0 || reg[38] != 1 || reg[39] != 1 ||
        reg[40] != kSlots || reg[41] != kSlots || reg[42] != kBuffer)
      return Sys::fail(d::ENOTSUP_);
    if (controller >= 0) return Sys::fail(d::EBUSY_);
    Id id;
    if (!generate(id)) return Sys::fail(d::EIO_);
    if (!copy_out(a[3], id.data(), id.size())) return Sys::fail(d::EFAULT_);
    // A restarted bluetoothd must not inherit the old service's pipe.
    release = retire();
    controller = fd;
    provider = id;
    return Sys::ok();
  }
  if (fd != controller) return Sys::fail(d::EBADF_);
  if (n == B___nexus_set_opt) {
    Bind bind;
    if (a[1] != 21 || a[3] != sizeof bind) return Sys::fail(d::ENOTSUP_);
    if (!copy_in(&bind, a[2], sizeof bind)) return Sys::fail(d::EFAULT_);
    if (bind.port > 1 || bind.instance != pipe->instance || bind.instance == Id{} ||
        bind.flags != 4 || bind.length != sizeof(Id)) return Sys::fail(d::EINVAL_);
    Id key;
    if (!copy_in(&key, bind.key, sizeof key)) return Sys::fail(d::EFAULT_);
    if (key == Id{} || pipe->key[bind.port] != Id{}) return Sys::fail(d::EINVAL_);
    pipe->key[bind.port] = key;
    return Sys::ok();
  }
  Id id;
  if (a[2] != id.size()) return Sys::fail(d::EINVAL_);
  if (!copy_in(&id, a[1], id.size())) return Sys::fail(d::EFAULT_);
  switch (n) {
    case B___nexus_create: {
      if (a[4] != sizeof(Id) || id != provider) return Sys::fail(d::EINVAL_);
      if (pipe->instance != Id{}) return Sys::fail(d::EBUSY_);
      Id fresh;
      if (!generate(fresh)) return Sys::fail(d::EIO_);
      if (!copy_out(a[3], fresh.data(), fresh.size())) return Sys::fail(d::EFAULT_);
      pipe->instance = fresh;
      return Sys::ok();
    }
    case B___nexus_destroy:
      if (id != pipe->instance || id == Id{}) return Sys::fail(d::ENOENT_);
      release = retire();
      return Sys::ok();
    case B___nexus_deregister:
      if (id != provider || pipe->instance != Id{}) return Sys::fail(d::EINVAL_);
      controller = -1;
      provider = {};
      return Sys::ok();
    default:
      return Sys::fail(d::ENOTSUP_);
  }
}

}  // namespace

void init() { pipe = shm::make<Pipe>(); }

void reset_after_fork() {
  // Spawn file actions may close inherited descriptors. The child owns
  // neither the parent's channel nor the right to retire the shared pipe.
  for (auto& entry : controllers) entry = -1;
  controller = -1;
  provider = {};
  channel.fd = -1;
  channel.address = 0;
  channel.instance = {};
  channel.port = channel.tx = channel.rx = channel.tail = 0;
}

bool call(const char* path, int number, const uint64_t* args, Sys* result) {
  if (!pipe || (!daemon(path) && strcmp(path, "/usr/libexec/audiomxd"))) return false;
  uint64_t release = 0;
  {
    shm::Hold hold(pipe->lock);
    *result = run(daemon(path), number, args, release);
  }
  if (release) fileport::port_gone(release);
  return true;
}

void closed(int fd) {
  if (!pipe || fd < 0 || (fd != channel.fd && !descriptor(fd))) return;
  uint64_t release = 0;
  {
    shm::Hold hold(pipe->lock);
    if (fd == channel.fd) {
      channel.fd = -1;
      if (channel.address) vm::deallocate(std::exchange(channel.address, 0), kSize);
    }
    if (auto* entry = descriptor(fd)) *entry = -1;
    if (fd == controller) {
      controller = -1;
      provider = {};
      release = retire();
    }
  }
  if (release) fileport::port_gone(release);
}
}  // namespace idroid::bluetooth::audio
