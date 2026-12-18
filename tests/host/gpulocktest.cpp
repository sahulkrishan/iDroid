// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of the GPU client's lock around a connection handshake (kernel/gpu.cpp): a
// call that has to make a connection waits for the host's reply, and the client's close
// must not wait behind it, nor leave that connection unseen: the close is what shuts it
// down. Against an in-process AF_UNIX SOCK_SEQPACKET mock gpu-host whose open reply is
// held, a close from another thread returns at once and the waiting call ends.
//   scripts/test-host.sh
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "../../kernel/gpu.h"
#include "../../kernel/gpu_link.h"
#include "../../kernel/shm.h"
#include "../../kernel/vm.h"

namespace idroid {
char g_exe_path[1024] = "gpulocktest";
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
  fputc(10, stderr);
  abort();
}
namespace path {
const char* root() { return ""; }
const char* shm_dir() { return "/tmp"; }
}  // namespace path
namespace vm {
uint64_t allocate(uint64_t len, uint64_t, uint64_t) {
  void* p = mmap(nullptr, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  return p == MAP_FAILED ? 0 : reinterpret_cast<uint64_t>(p);
}
void release(uint64_t addr, uint64_t len) { munmap(reinterpret_cast<void*>(addr), len); }
}  // namespace vm
namespace iosurface {
// No surface RAM: a surface block call is refused before it reaches the host.
bool pages_for_gpu(uint32_t, uint64_t, uint64_t, uint64_t*, uint64_t*) { return false; }
}  // namespace iosurface
namespace shm {
void* alloc(size_t n) { return calloc(1, n); }
void* alloc_raw(size_t n) { return calloc(1, n); }
void free(void*) {}
void zero(void*, size_t) {}
void Lock::lock() {
  while (s_.exchange(1, std::memory_order_acquire) != 0) {
  }
}
void Lock::unlock() { s_.store(0, std::memory_order_release); }
void wake_all(std::atomic<uint32_t>* word) { word->fetch_add(1, std::memory_order_release); }
void futex_wake_one(std::atomic<uint32_t>*) {}
void futex_wake_all(std::atomic<uint32_t>*) {}
bool wait(std::atomic<uint32_t>*, uint32_t, int64_t, bool*) { return true; }
void quiesce_others() {}
void reset_after_fork() {}
QuiesceGuard::QuiesceGuard() {}
QuiesceGuard::~QuiesceGuard() {}
}  // namespace shm
}  // namespace idroid

using namespace idroid;

namespace {

int failures;
void check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok" : "FAIL", what);
  if (!ok) ++failures;
}

int64_t now_ms() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

bool send_reply(int fd, const gpulink::Reply& rp, const void* extra, size_t extra_len, int pass_fd = -1) {
  iovec iov[2] = {{const_cast<gpulink::Reply*>(&rp), sizeof rp}, {const_cast<void*>(extra), extra_len}};
  msghdr msg{};
  msg.msg_iov = iov;
  msg.msg_iovlen = extra_len ? 2 : 1;
  alignas(cmsghdr) char cbuf[CMSG_SPACE(sizeof(int))];
  if (pass_fd >= 0) {
    memset(cbuf, 0, sizeof cbuf);
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof cbuf;
    cmsghdr* cm = CMSG_FIRSTHDR(&msg);
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cm), &pass_fd, sizeof pass_fd);
  }
  ssize_t n;
  do n = sendmsg(fd, &msg, MSG_NOSIGNAL);
  while (n < 0 && errno == EINTR);
  return n == static_cast<ssize_t>(sizeof rp + extra_len);
}

// The device record (kernel/gpu.cpp's Record), then device info version 3 with the GPU
// host's row alignment, and no video caps.
struct Record {
  uint32_t magic, wire_version;
  uint64_t region_size, features, taken;
  uint32_t features_ext, device_info_size, video_caps_size, reserved;
};
static_assert(sizeof(Record) == 48);

struct MockHost {
  int listen_fd = -1;
  int region_fd = -1;
  std::string name;
  std::atomic<bool> open_seen{false};
  std::atomic<bool> stop{false};
  std::thread thread;
  std::vector<std::thread> workers;

  void serve() {
    while (!stop.load()) {
      pollfd ready{listen_fd, POLLIN, 0};
      if (poll(&ready, 1, 50) <= 0) continue;
      int fd = accept4(listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
      if (fd < 0) continue;
      workers.emplace_back([this, fd] { connection(fd); });
    }
  }

  void connection(int fd) {
    std::vector<uint8_t> buf(sizeof(gpulink::Request) + gpulink::kStructMax);
    while (true) {
      ssize_t n;
      do n = recv(fd, buf.data(), buf.size(), 0);
      while (n < 0 && errno == EINTR);
      if (n < static_cast<ssize_t>(sizeof(gpulink::Request))) break;
      gpulink::Request rq{};
      memcpy(&rq, buf.data(), sizeof rq);
      gpulink::Reply rp{};
      std::vector<uint8_t> payload;
      int pass_fd = -1;
      switch (rq.op) {
        case gpulink::kHello: {
          Record r{};
          r.magic = 0x56444749;  // IGDV
          r.wire_version = 3;
          r.region_size = 4ull << 20;
          r.device_info_size = 0x460;
          payload.assign(sizeof r + r.device_info_size, 0);
          memcpy(payload.data(), &r, sizeof r);
          uint32_t version = 3, rows = 64;
          memcpy(payload.data() + sizeof r, &version, sizeof version);
          memcpy(payload.data() + sizeof r + 0x454, &rows, sizeof rows);
          rp.struct_out_size = static_cast<uint32_t>(payload.size());
          break;
        }
        case gpulink::kOpen: {
          open_seen.store(true, std::memory_order_release);
          // Held until the test has measured its close: a handshake in flight.
          while (!stop.load() && !release_open.load(std::memory_order_acquire)) usleep(1000);
          rp.client = 1;
          rp.key = 2;
          pass_fd = region_fd;
          break;
        }
        default:
          break;
      }
      if (!send_reply(fd, rp, payload.data(), payload.size(), pass_fd)) break;
    }
    close(fd);
  }

  std::atomic<bool> release_open{false};
};

}  // namespace

int main() {
  MockHost host;
  host.region_fd = memfd_create("gpulocktest-region", MFD_CLOEXEC);
  if (host.region_fd < 0 || ftruncate(host.region_fd, 4ull << 20) != 0) return 1;
  host.listen_fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  char name[64];
  snprintf(name, sizeof name, "@yd7-gpulocktest-%d", static_cast<int>(getpid()));
  host.name = name;
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  memcpy(addr.sun_path, name, strlen(name));
  addr.sun_path[0] = 0;  // the abstract namespace
  const socklen_t len = offsetof(sockaddr_un, sun_path) + strlen(name);
  if (host.listen_fd < 0 || bind(host.listen_fd, reinterpret_cast<sockaddr*>(&addr), len) != 0 ||
      listen(host.listen_fd, 8) != 0)
    return 1;
  host.thread = std::thread([&] { host.serve(); });

  check(gpu::use_host(host.name.c_str()), "use_host adopts the mock device");
  check(gpu::open(gpu::kBundleClient) == 0, "open of the accelerator client");

  int32_t call_result = 0;
  std::atomic<int64_t> call_done{0};
  std::thread call([&] {
    std::vector<uint64_t> out;
    std::vector<uint8_t> struct_out;
    const uint64_t in[] = {0};
    call_result = gpu::method(gpu::kBundleClient, 0x102 /* free */, in, "", 0, out, struct_out);
    call_done = now_ms();
  });
  // Lets the held handshake finish if the checks below cannot: a failure is a wrong
  // answer, not a test that hangs.
  std::atomic<bool> done{false};
  std::thread watchdog([&] {
    for (int i = 0; i < 2000 && !done.load(std::memory_order_acquire); ++i) usleep(1000);
    if (!done.load(std::memory_order_acquire)) host.release_open.store(true, std::memory_order_release);
  });
  const int64_t start = now_ms();
  while (!host.open_seen.load(std::memory_order_acquire) && now_ms() - start < 2000) usleep(1000);
  check(host.open_seen.load(), "the call is in its connection handshake");

  const int64_t before_close = now_ms();
  gpu::close(gpu::kBundleClient);
  const int64_t close_ms = now_ms() - before_close;
  check(close_ms < 500, "close is not held behind the handshake");

  // The close shut the handshake's connection down, so the call ends with it.
  while (!call_done && now_ms() - before_close < 1500) usleep(1000);
  check(call_done != 0 && call_done - before_close < 1200, "the call ends with the client's close");

  done.store(true, std::memory_order_release);
  host.release_open.store(true, std::memory_order_release);
  watchdog.join();
  call.join();
  check(call_result == static_cast<int32_t>(0xE00002D8) /* NotReady */ ||
            call_result == static_cast<int32_t>(0xE00002CD) /* NotOpen */,
        "the call reports the closed client");
  host.stop.store(true, std::memory_order_release);
  host.thread.join();
  for (auto& worker : host.workers) worker.join();
  close(host.listen_fd);
  close(host.region_fd);
  printf("gpulocktest: %s\n", failures ? "FAILED" : "all ok");
  return failures ? 1 : 0;
}
