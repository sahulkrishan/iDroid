// SPDX-License-Identifier: GPL-3.0-or-later

// Two guest roles with the kernel's fileport relay, no firmware or radio.
// Build the guest requests by ABI offset, independently of the kernel structs.
#include <poll.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>

#include "../../kernel/bluetooth_audio.h"
#include "../../kernel/darwin.h"
#include "../../kernel/fileport.h"
#include "../../kernel/gen/trap_names.inc"
#include "../../kernel/ipc.h"
#include "../../kernel/log.h"
#include "../../kernel/shm.h"
#include "../../kernel/trap.h"
#include "../../kernel/vm.h"

namespace idroid {
bool thread_ending() { return false; }
int create_host_thread(pthread_t* t, const pthread_attr_t* attr, void* (*fn)(void*), void* arg) {
  return pthread_create(t, attr, fn, arg);
}
namespace kevent {
void fd_duplicated(int, int) {}
void fd_gone(int) {}
}
namespace iosurface { void port_gone(uint32_t) {} }
namespace trap {
void necp_duplicated(int, int, bool, bool) {}
void net_fd_closed(int fd) { bluetooth::audio::closed(fd); }
bool copy_in(void* to, uint64_t from, size_t size) {
  if (!from) return false;
  memcpy(to, reinterpret_cast<void*>(from), size);
  return true;
}
bool copy_out(uint64_t to, const void* from, size_t size) {
  if (!to) return false;
  memcpy(reinterpret_cast<void*>(to), from, size);
  return true;
}
}
namespace vm {
int map_anon(uint64_t* addr, uint64_t size, uint64_t, uint32_t, int prot) {
  void* p = mmap(nullptr, size, prot, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
  *addr = reinterpret_cast<uint64_t>(p);
  return p == MAP_FAILED;
}
int deallocate(uint64_t addr, uint64_t size) { return munmap(reinterpret_cast<void*>(addr), size); }
}
}  // namespace idroid

using namespace idroid;
using namespace idroid::gen;
namespace audio = idroid::bluetooth::audio;
namespace d = idroid::darwin;
using Id = std::array<uint8_t, 16>;
constexpr const char* server = "/usr/sbin/bluetoothd";
constexpr const char* client = "/usr/libexec/audiomxd";

static uint64_t ptr(void* p) { return reinterpret_cast<uint64_t>(p); }

template <class T> static void put(uint8_t* p, size_t offset, T v) {
  memcpy(p + offset, &v, sizeof v);
}

template <class T> static T get(uint8_t* p, size_t offset) {
  T v;
  memcpy(&v, p + offset, sizeof v);
  return v;
}

static int invoke(const char* role, int n, uint64_t a = 0, uint64_t b = 0, uint64_t c = 0,
                  uint64_t d = 0, uint64_t e = 0) {
  uint64_t args[] = {a,b,c,d,e};
  trap::Sys result;
  assert(audio::call(role, n, args, &result));
  return result.err ? -result.err : static_cast<int>(result.v0);
}

static void drop(int fd) {
  audio::closed(fd);
  assert(close(fd) == 0);
}

static int connect(const char* role, unsigned port, const Id& id, Id key) {
  uint8_t req[72]{};
  put(req, 0, 1u);
  put(req, 8, UINT32_MAX);
  put(req, 12, uint16_t(port));
  put(req, 14, id);
  put(req, 32, ptr(&key));
  put(req, 40, 16u);
  return invoke(role, B___channel_open, ptr(req), sizeof req);
}

static uint8_t* rings(const char* role, int fd) {
  uint8_t data[384]{};
  assert(invoke(role, B___channel_get_info, fd, ptr(data), 383) == -d::EINVAL_);
  assert(invoke(role, B___channel_get_info, fd, ptr(data), 384) == 0);
  auto* mem = get<uint8_t*>(data, 288);
  assert(mem && get<unsigned>(mem, 4) >> 31);
  return mem;
}

static void transfer(const char* role, int fd, uint8_t* mem, bool transmit, uint32_t tag) {
  uint64_t base = get<uint64_t>(mem, transmit ? 368 : 384);
  auto* ring = mem + base;
  unsigned head = get<unsigned>(ring, 0), slots = get<unsigned>(ring, 12);
  assert(slots == 8 && head < slots);
  auto* desc = ring + get<uint64_t>(ring, 56);
  unsigned index = get<unsigned>(desc, 8 * head);
  auto* md = ring + get<uint64_t>(ring, 48) + index * get<uint16_t>(ring, 24);
  auto* buf = ring + get<uint64_t>(ring, 32) + get<unsigned>(md, 68) * get<unsigned>(ring, 16);
  if (transmit) {
    assert(head != get<unsigned>(ring, 4));
    put(buf, 0, tag);
    put(md, 32, 4u);
    put(md, 84, 4u);
  } else {
    pollfd p{fd, POLLIN, 0};
    assert(poll(&p, 1, 3000) == 1);
    assert(invoke(role, B___channel_sync, fd, 1) == 0);
    assert(head != get<unsigned>(ring, 4) && get<unsigned>(md, 32) == 4);
    assert(get<unsigned>(buf, 0) == tag);
  }
  put(ring, 0, (head + 1) % slots);
  if (transmit) {
    if (tag == 1) {
      put(md, 32, 2049u);
      assert(invoke(role, B___channel_sync, fd, 0) == -d::EINVAL_);
      put(md, 32, 4u);
    }
    assert(invoke(role, B___channel_sync, fd, 0) == 0);
  }
}

static Id round_trip(int controller, Id provider, Id previous, int pid) {
  Id instance{};
  assert(invoke(server, B___nexus_create, controller, ptr(&provider), 16, ptr(&instance), 16) == 0);
  assert(instance != previous && instance != Id{});
  Id keys[2]{{1}, {2}};
  for (unsigned i = 0; i < 2; ++i) {
    uint8_t binding[56]{};
    put(binding, 0, instance);
    put(binding, 16, uint16_t(i));
    put(binding, 20, 4u);
    put(binding, 40, ptr(&keys[i]));
    put(binding, 48, 16u);
    assert(invoke(server, B___nexus_set_opt, controller, 21, ptr(binding), 56) == 0);
  }
  assert(connect(server, 1, previous, keys[1]) == -d::EACCES_);
  assert(connect(client, 0, instance, keys[1]) == -d::EACCES_);
  assert(connect(client, 1, instance, keys[1]) == -d::ENOTSUP_);

  int fd = connect(server, 1, instance, keys[1]);
  assert(fd >= 0);
  uint8_t* mem = rings(server, fd);
  assert(invoke(server, B___channel_sync, fd, 3) == -d::EINVAL_);
  int task = ipc::task_create_for_spawn(pid, ipc::current_task());
  assert(task >= 0);
  fileport::before_fork();
  pid_t child = fork();
  if (!child) audio::reset_after_fork();
  fileport::after_fork(child == 0);
  assert(child >= 0);
  if (!child) {
    // Simulate CLOEXEC_DEFAULT before opening the client's own channel.
    assert(invoke(server, B___channel_sync, fd, 0) == -d::EBADF_);
    assert(invoke(server, B___nexus_destroy, controller, ptr(&instance), 16) == -d::EBADF_);
    drop(fd);
    drop(controller);
    ipc::become_task(task);
    fd = connect(client, 0, instance, keys[0]);
    assert(fd >= 0);
    mem = rings(client, fd);
    for (unsigned i = 1; i <= 24; ++i) {
      transfer(client, fd, mem, true, i);
      transfer(client, fd, mem, false, i + 42);
    }
    drop(fd);
    _exit(0);
  }
  for (unsigned i = 1; i <= 24; ++i) {
    transfer(server, fd, mem, false, i);
    transfer(server, fd, mem, true, i + 42);
  }
  int status = 0;
  assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
  drop(fd);
  assert(invoke(server, B___nexus_destroy, controller, ptr(&instance), 16) == 0);
  assert(connect(server, 1, instance, keys[1]) == -d::EACCES_);
  return instance;
}

int main() {
  rlimit was, now;
  assert(fileport::raise_open_files(was, now));
  shm::init();
  log_init();
  ipc::init(100);
  fileport::init(false);
  uint64_t none[5]{};
  trap::Sys result;
  assert(!audio::call(server, B___nexus_open, none, &result));
  audio::init();
  assert(!audio::call("/tmp/bluetoothd", B___nexus_open, none, &result));
  uint32_t init[4] = {1};
  assert(invoke(server, B___nexus_open, ptr(init), 8) == -d::EINVAL_);
  int controller = invoke(server, B___nexus_open, ptr(init), sizeof init);
  assert(controller >= 0);
  uint32_t reg[64] = {1, 0x41f};
  reg[38] = reg[39] = 1;
  reg[40] = reg[41] = 8;
  Id provider{};
  assert(invoke(server, B___nexus_register, controller, ptr(reg), sizeof reg, ptr(&provider), 16) == -d::ENOTSUP_);
  reg[42] = 2048;
  assert(invoke(server, B___nexus_register, controller + 100, ptr(reg), sizeof reg, ptr(&provider), 16)
         == -d::EBADF_);
  assert(invoke(server, B___nexus_register, controller, ptr(reg), sizeof reg, ptr(&provider), 16) == 0);
  Id first = round_trip(controller, provider, {}, 101);
  round_trip(controller, provider, first, 102);
  assert(invoke(server, B___nexus_deregister, controller, ptr(&provider), 16) == 0);
  drop(controller);
  assert(invoke(server, B___nexus_register, controller, ptr(reg), sizeof reg, ptr(&provider), 16)
         == -d::EBADF_);
  puts("bluetoothaudiotest: ok");
  fflush(stdout);
  _exit(0);
}
