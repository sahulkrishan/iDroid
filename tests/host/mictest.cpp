// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of /dev/idroid-mic's app-private Unix-domain socket transport and peer UID check
// (kernel/hostlink.cpp). Built for Android or arm64 Linux via scripts/test-host.sh.
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../../kernel/battery.h"
#include "../../kernel/hostlink.h"
#include "../../kernel/shm.h"
#include "../../kernel/wifi.h"

namespace idroid {
void logf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
}
[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
  abort();
}
int create_host_thread(pthread_t* t, const pthread_attr_t* attr, void* (*fn)(void*), void* arg) {
  return pthread_create(t, attr, fn, arg);
}
namespace battery {
void report(const Report&) {}
}  // namespace battery
namespace wifi {
void report(const Report&) {}
}  // namespace wifi
}  // namespace idroid

using namespace idroid;

static int failures = 0;

static void check(bool cond, const char* msg) {
  if (!cond) {
    fprintf(stderr, "FAIL: %s (errno=%d)\n", msg, errno);
    ++failures;
  }
}

static bool recv_exact(int fd, void* dst, size_t len, int timeout_ms = 2000) {
  uint8_t* p = static_cast<uint8_t*>(dst);
  size_t have = 0;
  while (have < len) {
    pollfd pfd = {fd, POLLIN, 0};
    if (poll(&pfd, 1, timeout_ms) <= 0) return false;
    ssize_t r = recv(fd, p + have, len - have, 0);
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) return false;
    have += static_cast<size_t>(r);
  }
  return true;
}

int main() {
  setvbuf(stdout, nullptr, _IONBF, 0);

  // 1. Peer UID authorization policy (rejects unauthorized uid, accepts matching uid).
  const uid_t self_uid = getuid();
  check(hostlink::mic_peer_authorized(self_uid, self_uid), "same uid peer authorized");
  check(!hostlink::mic_peer_authorized(self_uid + 1, self_uid), "different uid peer rejected");

  // 2. Bind an AF_UNIX listener simulating Android's MicLink server.
  char sock_path[108] = {};
  const char* dirs[] = {getenv("TMPDIR"), "/tmp", "/data/local/tmp"};
  int ls = -1;
  bool saw_eacces = false;
  int unexpected_err = 0;
  for (const char* d : dirs) {
    if (!d || !d[0]) continue;
    struct stat st{};
    if (stat(d, &st) != 0 || !S_ISDIR(st.st_mode)) continue;
    snprintf(sock_path, sizeof sock_path, "%s/idroid-mictest-%d.sock", d, static_cast<int>(getpid()));
    unlink(sock_path);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) continue;
    sockaddr_un sa{};
    sa.sun_family = AF_UNIX;
    if (strlen(sock_path) < sizeof sa.sun_path) {
      strcpy(sa.sun_path, sock_path);
      if (bind(fd, reinterpret_cast<sockaddr*>(&sa), sizeof sa) == 0 && listen(fd, 1) == 0) {
        ls = fd;
        break;
      }
      int err = errno;
      if (err == EACCES || err == EPERM) saw_eacces = true;
      else if (!unexpected_err) unexpected_err = err;
    }
    close(fd);
    unlink(sock_path);
  }
  if (ls < 0 && saw_eacces && !unexpected_err) {
    printf("skip bound Unix socket mic transport checks (EACCES)\n");
    if (failures) {
      fprintf(stderr, "mictest: %d failed\n", failures);
      return 1;
    }
    printf("mictest: policy checks ok\n");
    return 0;
  }
  check(ls >= 0, "bind AF_UNIX mic listener");
  if (ls < 0) return 1;

  hostlink::g_mic_socket = sock_path;
  int mic_fd = hostlink::mic_open(true);
  check(mic_fd >= 0 && hostlink::is_mic_fd(mic_fd), "mic_open creates mic fd");

  pollfd lpfd = {ls, POLLIN, 0};
  int peer = -1;
  if (poll(&lpfd, 1, 2000) == 1) peer = accept4(ls, nullptr, nullptr, SOCK_CLOEXEC);
  check(peer >= 0, "accept Unix connection from mic_main");

  if (peer >= 0) {
    ucred uc{};
    socklen_t ulen = sizeof uc;
    check(getsockopt(peer, SOL_SOCKET, SO_PEERCRED, &uc, &ulen) == 0 && uc.uid == self_uid,
          "accept verifies peer uid");

    uint32_t hdr[4] = {};
    check(recv_exact(peer, hdr, sizeof hdr) &&
              hdr[0] == 0x434d4449u && hdr[1] == 48000u && hdr[2] == 1u && hdr[3] == 16u,
          "receive IDMC 48kHz mono 16-bit start header");

    // Empty ring returns EAGAIN without blocking.
    uint8_t out[16] = {};
    errno = 0;
    check(hostlink::mic_read(mic_fd, out, sizeof out) == -1 && errno == EAGAIN,
          "empty mic_read returns EAGAIN");

    const uint8_t sample[8] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};
    check(send(peer, sample, sizeof sample, MSG_NOSIGNAL) == static_cast<ssize_t>(sizeof sample),
          "send PCM bytes over Unix socket");

    ssize_t got = -1;
    for (int i = 0; i < 200 && got <= 0; ++i) {
      got = hostlink::mic_read(mic_fd, out, sizeof out);
      if (got < 0 && errno == EAGAIN) usleep(5000);
    }
    check(got == static_cast<ssize_t>(sizeof sample) && memcmp(out, sample, sizeof sample) == 0,
          "mic_read receives exact PCM bytes");

    check(hostlink::mic_close(mic_fd) && !hostlink::is_mic_fd(mic_fd),
          "mic_close stops capture cleanly");

    uint32_t stop_magic = 0;
    check(recv_exact(peer, &stop_magic, sizeof stop_magic) && stop_magic == 0x504f5453u,
          "receive STOP magic on close");
    close(peer);
  } else {
    hostlink::mic_close(mic_fd);
  }

  close(ls);
  unlink(sock_path);
  if (failures) {
    fprintf(stderr, "mictest: %d failed\n", failures);
    return 1;
  }
  printf("mictest: all ok\n");
  return 0;
}
