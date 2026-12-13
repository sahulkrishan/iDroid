// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of kernel/torch.cpp and kernel/hostlink.cpp (built for Android, run on
// the device or arm64 Linux runner via scripts/test-host.sh):
// 1. Hardware capability preservation across TorchSession disconnect vs initial unknown state.
// 2. Simultaneous owner pidfd death + new ON command wake in TorchSession::handle_poll.
// 3. Inherited writable /dev/idroid-torch descriptors across fork() and dup().
// 4. O_WRONLY packet-mode (O_DIRECT) framing preserved with O_NONBLOCK.
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../../kernel/battery.h"
#include "../../kernel/hostlink.h"
#include "../../kernel/pidfd.h"
#include "../../kernel/shm.h"
#include "../../kernel/signals.h"
#include "../../kernel/torch.h"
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

static bool wait_desired(uint32_t want_op, int32_t want_owner, float want_level, int timeout_ms = 2000) {
  for (int i = 0; i < timeout_ms / 5; ++i) {
    uint32_t op = 0, gen = 0;
    float level = 0.0f;
    int32_t owner = 0;
    if (torch::desired(&op, &level, &gen, &owner) && op == want_op &&
        (want_owner < 0 || owner == want_owner) &&
        (want_op != torch::kRequestOn || std::fabs(level - want_level) < 0.01f)) {
      return true;
    }
    usleep(5000);
  }
  return false;
}

static bool recv_request(int fd, torch::Request* out, int timeout_ms = 1000) {
  pollfd pfd = {fd, POLLIN, 0};
  if (poll(&pfd, 1, timeout_ms) <= 0) return false;
  uint8_t buf[sizeof(torch::Request)];
  size_t have = 0;
  while (have < sizeof buf) {
    ssize_t r = recv(fd, buf + have, sizeof buf - have, 0);
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) return false;
    have += static_cast<size_t>(r);
  }
  memcpy(out, buf, sizeof *out);
  return true;
}

static pid_t fork_with_torch() {
  torch::before_fork();
  hostlink::torch_before_fork();
  pid_t pid = fork();
  hostlink::torch_after_fork(pid == 0);
  torch::after_fork(pid == 0);
  if (pid < 0) fatal("torchtest: fork failed");
  return pid;
}

static bool read_status(int fd, torch::Status* out, int timeout_ms = 1000) {
  pollfd pfd = {fd, POLLIN, 0};
  if (poll(&pfd, 1, timeout_ms) <= 0) return false;
  ssize_t r = read(fd, out, sizeof *out);
  return r == static_cast<ssize_t>(sizeof *out);
}

// Covers disabled bridge (flags == 0) vs active listener awaiting first Android report
// (kFlagBridgeEnabled without kFlagKnown) vs confirmed flash/flashless capability preserved
// when TorchLink disconnects (availability and ON cleared separately).
static void test_status_capability_across_disconnect() {
  int ro = torch::open_device(O_RDONLY, true, true);
  check(ro >= 0, "open O_RDONLY for capability test");
  torch::Status st{};
  check(read_status(ro, &st) && st.magic == torch::kStatusMagic && st.flags == 0 &&
            st.max_strength == 0 && st.level == 0.0f,
        "initial status with disabled bridge has neither kFlagBridgeEnabled nor kFlagKnown");

  // Enabling the host torch listener sets kFlagBridgeEnabled before the first Android report.
  torch::set_bridge_enabled();
  check(read_status(ro, &st) && st.magic == torch::kStatusMagic &&
            st.flags == torch::kFlagBridgeEnabled && st.max_strength == 0 && st.level == 0.0f,
        "enabled bridge awaiting first report sets kFlagBridgeEnabled with kFlagKnown clear");

  int client_pair[2] = {-1, -1};
  check(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, client_pair) == 0,
        "capability test socketpair");
  int wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  check(wake >= 0, "capability test wake");

  hostlink::TorchSession s;
  s.wake = wake;
  s.client = client_pair[0];
  s.self_host_pid = static_cast<int32_t>(getpid());

  // Android reports a flash-equipped device that is currently ON.
  torch::Status flash_on{torch::kStatusMagic,
                         torch::kFlagKnown | torch::kFlagHasFlash | torch::kFlagAvailable |
                             torch::kFlagOn,
                         21, 0.5f};
  check(write(client_pair[1], &flash_on, sizeof flash_on) == static_cast<ssize_t>(sizeof flash_on),
        "send flash ON status");
  check(s.handle_poll(0, 0, POLLIN, 0, s.client, -1, 0), "handle_poll flash ON status");
  check(read_status(ro, &st) &&
            st.flags == (torch::kFlagBridgeEnabled | torch::kFlagKnown | torch::kFlagHasFlash |
                         torch::kFlagAvailable | torch::kFlagOn) &&
            st.max_strength == 21 && std::fabs(st.level - 0.5f) < 0.01f,
        "guest sees flash ON status with kFlagBridgeEnabled and kFlagKnown");

  // Android disconnects: availability and ON clear, but kFlagBridgeEnabled, kFlagKnown,
  // kFlagHasFlash, and max_strength remain preserved so TorchLevel stays discoverable.
  close(client_pair[1]);
  check(s.handle_poll(0, 0, POLLHUP, 0, s.client, -1, 0), "handle_poll client disconnect");
  check(read_status(ro, &st) &&
            st.flags == (torch::kFlagBridgeEnabled | torch::kFlagKnown | torch::kFlagHasFlash) &&
            st.max_strength == 21 && st.level == 0.0f,
        "disconnect preserves flash capability while clearing availability and ON");

  // Confirmed flashless device: kFlagKnown set, kFlagHasFlash clear, preserved across disconnect.
  int pair2[2] = {-1, -1};
  check(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair2) == 0,
        "flashless test socketpair");
  s.client = pair2[0];
  torch::Status no_flash{torch::kStatusMagic, torch::kFlagKnown, 0, 0.0f};
  check(write(pair2[1], &no_flash, sizeof no_flash) == static_cast<ssize_t>(sizeof no_flash),
        "send flashless status");
  check(s.handle_poll(0, 0, POLLIN, 0, s.client, -1, 0), "handle_poll flashless status");
  check(read_status(ro, &st) && st.flags == (torch::kFlagBridgeEnabled | torch::kFlagKnown) &&
            st.max_strength == 0 && st.level == 0.0f,
        "guest sees confirmed flashless status");
  close(pair2[1]);
  check(s.handle_poll(0, 0, POLLHUP, 0, s.client, -1, 0), "handle_poll flashless disconnect");
  check(read_status(ro, &st) && st.flags == (torch::kFlagBridgeEnabled | torch::kFlagKnown) &&
            st.max_strength == 0 && st.level == 0.0f,
        "disconnect preserves confirmed flashless status");

  s.shutdown();
  close(wake);
  close(ro);
}

// Covers the race where owner A exits as process B submits an ON request and poll()
// returns both the old pidfd event and the command wake in the same iteration.
static void test_simultaneous_owner_exit_and_new_on() {
  int probe = pidfd::open(getpid());
  if (probe < 0) {
    printf("torchtest: skipping pidfd race test (pidfd_open unavailable)\n");
    return;
  }
  close(probe);
  int go_b[2] = {-1, -1};
  int hold_a[2] = {-1, -1};
  int hold_b[2] = {-1, -1};
  check(pipe2(go_b, O_CLOEXEC) == 0, "pipe go_b");
  check(pipe2(hold_a, O_CLOEXEC) == 0, "pipe hold_a");
  check(pipe2(hold_b, O_CLOEXEC) == 0, "pipe hold_b");

  pid_t pid_a = fork_with_torch();
  if (pid_a == 0) {
    close(go_b[0]);
    close(go_b[1]);
    close(hold_a[1]);
    close(hold_b[0]);
    close(hold_b[1]);
    int fd = torch::open_device(O_RDWR, true, false);
    if (fd < 0) _exit(10);
    torch::Request req{torch::kRequestMagic, torch::kRequestOn, 0.4f};
    if (write(fd, &req, sizeof req) != static_cast<ssize_t>(sizeof req)) _exit(11);
    char ch;
    while (read(hold_a[0], &ch, 1) < 0 && errno == EINTR) {}
    _exit(0);
  }

  pid_t pid_b = fork_with_torch();
  if (pid_b == 0) {
    close(go_b[1]);
    close(hold_a[0]);
    close(hold_a[1]);
    close(hold_b[1]);
    char ch;
    while (read(go_b[0], &ch, 1) < 0 && errno == EINTR) {}
    int fd = torch::open_device(O_RDWR, true, false);
    if (fd < 0) _exit(20);
    torch::Request req{torch::kRequestMagic, torch::kRequestOn, 0.8f};
    if (write(fd, &req, sizeof req) != static_cast<ssize_t>(sizeof req)) _exit(21);
    while (read(hold_b[0], &ch, 1) < 0 && errno == EINTR) {}
    _exit(0);
  }

  close(go_b[0]);
  close(hold_a[0]);
  close(hold_b[0]);

  check(wait_desired(torch::kRequestOn, pid_a, 0.4f), "A ON recorded");

  int client_pair[2] = {-1, -1};
  check(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, client_pair) == 0, "client socketpair");
  int wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  check(wake >= 0, "wake eventfd");

  hostlink::TorchSession s;
  s.wake = wake;
  s.client = client_pair[0];
  s.self_host_pid = static_cast<int32_t>(getpid());
  s.send_desired();

  torch::Request r{};
  check(recv_request(client_pair[1], &r) && r.magic == torch::kRequestMagic &&
            r.on == torch::kRequestOn && std::fabs(r.level - 0.4f) < 0.01f,
        "client received A ON");
  check(s.owner_pidfd >= 0 && s.watched_pid == pid_a, "watching owner A pidfd");

  // Capture the poll() watch identity before both events arrive simultaneously.
  const int polled_client = s.client;
  const int polled_owner_pidfd = s.owner_pidfd;
  const int32_t polled_owner_pid = s.watched_pid;

  // Kill A (do not reap yet) and wait for A's pidfd to become readable.
  kill(pid_a, SIGKILL);
  pollfd apfd = {polled_owner_pidfd, POLLIN, 0};
  check(poll(&apfd, 1, 2000) > 0 && (apfd.revents & POLLIN), "A pidfd signaled");

  // Simultaneously have B submit a new ON request and signal the command wake eventfd.
  char go = 1;
  check(write(go_b[1], &go, 1) == 1, "signal B");
  check(wait_desired(torch::kRequestOn, pid_b, 0.8f), "B ON recorded");
  uint64_t one = 1;
  check(write(wake, &one, sizeof one) == sizeof one, "write wake");

  // Deliver BOTH command wake (fds[1]) and old pidfd death (fds[3]) from the same poll().
  check(s.handle_poll(0, POLLIN, 0, POLLIN, polled_client, polled_owner_pidfd, polled_owner_pid),
        "handle_poll simultaneous exit + ON");

  // Client must receive B's ON and MUST NOT receive a spurious RELEASE for B.
  check(recv_request(client_pair[1], &r) && r.magic == torch::kRequestMagic &&
            r.on == torch::kRequestOn && std::fabs(r.level - 0.8f) < 0.01f,
        "client received B ON");
  pollfd extra = {client_pair[1], POLLIN, 0};
  check(poll(&extra, 1, 50) == 0, "no spurious release after B ON");
  check(s.watched_pid == pid_b && s.owner_pidfd >= 0, "now watching owner B pidfd");
  check(wait_desired(torch::kRequestOn, pid_b, 0.8f, 50), "B remains active owner");

  // Now killing B must actually release B's torch request.
  const int b_pidfd = s.owner_pidfd;
  const int32_t b_watched = s.watched_pid;
  kill(pid_b, SIGKILL);
  pollfd bpfd = {b_pidfd, POLLIN, 0};
  check(poll(&bpfd, 1, 2000) > 0 && (bpfd.revents & POLLIN), "B pidfd signaled");
  check(s.handle_poll(0, 0, 0, POLLIN, s.client, b_pidfd, b_watched), "handle_poll B exit");
  check(recv_request(client_pair[1], &r) && r.magic == torch::kRequestMagic &&
            r.on == torch::kRequestRelease,
        "client received RELEASE after B exit");

  s.shutdown();
  close(client_pair[1]);
  close(wake);
  close(go_b[1]);
  close(hold_a[1]);
  close(hold_b[1]);
  waitpid(pid_a, nullptr, 0);
  waitpid(pid_b, nullptr, 0);
}

// Covers the non-pidfd fallback path used on Android 10 (API 29) and kernels without
// pidfd_open: live owners remain active without a pidfd, and a dead reaped owner is
// released on the next desired-state sync.
static void test_owner_watch_without_pidfd() {
  torch::request(false, 0.0f);
  check(wait_desired(torch::kRequestOff, 0, 0.0f), "fallback reset to OFF");

  int hold_a[2] = {-1, -1};
  check(pipe2(hold_a, O_CLOEXEC) == 0, "fallback pipe hold_a");

  pid_t pid_a = fork_with_torch();
  if (pid_a == 0) {
    close(hold_a[1]);
    int fd = torch::open_device(O_RDWR, true, false);
    if (fd < 0) _exit(40);
    torch::Request req{torch::kRequestMagic, torch::kRequestOn, 0.45f};
    if (write(fd, &req, sizeof req) != static_cast<ssize_t>(sizeof req)) _exit(41);
    char ch;
    while (read(hold_a[0], &ch, 1) < 0 && errno == EINTR) {}
    _exit(0);
  }
  close(hold_a[0]);

  check(wait_desired(torch::kRequestOn, pid_a, 0.45f), "fallback A ON recorded");

  int client_pair[2] = {-1, -1};
  check(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, client_pair) == 0, "fallback client socketpair");

  hostlink::TorchSession s;
  s.client = client_pair[0];
  s.self_host_pid = static_cast<int32_t>(getpid());
  s.allow_pidfd = false;
  s.send_desired();

  torch::Request r{};
  check(recv_request(client_pair[1], &r) && r.magic == torch::kRequestMagic &&
            r.on == torch::kRequestOn && std::fabs(r.level - 0.45f) < 0.01f,
        "fallback client received A ON");
  check(s.owner_pidfd < 0 && s.watched_pid == 0, "fallback leaves pidfd unset");
  check(s.sync_owner_watch(torch::kRequestOn, pid_a), "fallback keeps live owner A");
  check(wait_desired(torch::kRequestOn, pid_a, 0.45f, 50), "fallback A remains active while live");

  // Kill and reap A so kill(pid_a, 0) returns ESRCH, then resync desired state.
  kill(pid_a, SIGKILL);
  waitpid(pid_a, nullptr, 0);
  check(wait_desired(torch::kRequestOn, pid_a, 0.45f, 50),
        "fallback stale A ON persists until resync");
  s.send_desired();
  check(recv_request(client_pair[1], &r) && r.magic == torch::kRequestMagic &&
            r.on == torch::kRequestRelease,
        "fallback client received RELEASE after A reaped");
  check(wait_desired(torch::kRequestRelease, 0, 0.0f, 50), "fallback desired state released");

  s.shutdown();
  close(client_pair[1]);
  close(hold_a[1]);
}

// Covers inherited writable descriptors: child writing ON through an inherited descriptor
// while parent keeps its copy open must not attribute ownership to the parent.
static void test_inherited_descriptor_writes() {
  torch::request(false, 0.0f);
  check(wait_desired(torch::kRequestOff, 0, 0.0f), "reset to OFF");

  int rw = torch::open_device(O_RDWR, false, true);
  int wo = torch::open_device(O_WRONLY, false, true);
  check(rw >= 0 && wo >= 0, "parent open rw and wo");
  check(!torch::is_inherited_writable(rw), "parent rw not inherited");
  check(!torch::is_inherited_writable(wo), "parent wo not inherited");

  pid_t child = fork_with_torch();
  if (child == 0) {
    if (!torch::is_inherited_writable(rw)) _exit(30);
    int dup_rw = dup(rw);
    if (dup_rw < 0 || !torch::is_inherited_writable(dup_rw)) _exit(31);
    close(dup_rw);
    if (!torch::is_inherited_writable(wo)) _exit(32);

    int own = torch::open_device(O_RDWR, true, true);
    if (own < 0 || torch::is_inherited_writable(own)) _exit(33);
    close(own);

    // Even a direct write bypassing bsd.cpp on O_RDWR must be rejected via SO_PASSCRED.
    torch::Request on_req{torch::kRequestMagic, torch::kRequestOn, 0.7f};
    if (write(rw, &on_req, sizeof on_req) != static_cast<ssize_t>(sizeof on_req)) _exit(34);
    _exit(0);
  }
  int wst = 0;
  check(waitpid(child, &wst, 0) == child && WIFEXITED(wst) && WEXITSTATUS(wst) == 0,
        "inherited-descriptor child checks");

  usleep(50000);
  uint32_t op = torch::kRequestOn, gen = 0;
  int32_t owner = -1;
  check(torch::desired(&op, nullptr, &gen, &owner) && op == torch::kRequestOff && owner == 0,
        "child direct write on inherited O_RDWR did not claim parent ownership");

  // Parent's open descriptor must still work cleanly and release on close.
  torch::Request p_on{torch::kRequestMagic, torch::kRequestOn, 0.6f};
  check(write(rw, &p_on, sizeof p_on) == static_cast<ssize_t>(sizeof p_on), "parent write ON");
  check(wait_desired(torch::kRequestOn, static_cast<int32_t>(getpid()), 0.6f), "parent ON accepted");
  close(rw);
  close(wo);
  check(wait_desired(torch::kRequestRelease, 0, 0.0f), "parent close released ON");
}

// Covers O_WRONLY O_DIRECT packet-mode pipe framing across O_NONBLOCK status flag updates.
static void test_wronly_packet_mode() {
  int wo = torch::open_device(O_WRONLY, true, false);
  check(wo >= 0, "open O_WRONLY");
  int fl = fcntl(wo, F_GETFL);
  check(fl >= 0 && (fl & O_DIRECT) != 0, "O_WRONLY has O_DIRECT packet flag");
  check(fcntl(wo, F_SETFL, (fl & O_DIRECT) | O_NONBLOCK) == 0, "set O_NONBLOCK preserving O_DIRECT");
  int fl2 = fcntl(wo, F_GETFL);
  check(fl2 >= 0 && (fl2 & (O_DIRECT | O_NONBLOCK)) == (O_DIRECT | O_NONBLOCK),
        "O_DIRECT and O_NONBLOCK both set");

  torch::Request on_req{torch::kRequestMagic, torch::kRequestOn, 0.5f};
  torch::Request off_req{torch::kRequestMagic, torch::kRequestOff, 0.0f};
  for (int i = 0; i < 8; ++i) {
    check(write(wo, &on_req, sizeof on_req) == static_cast<ssize_t>(sizeof on_req),
          "O_WRONLY burst write ON");
    check(write(wo, &off_req, sizeof off_req) == static_cast<ssize_t>(sizeof off_req),
          "O_WRONLY burst write OFF");
  }
  usleep(50000);
  pollfd pfd = {wo, 0, 0};
  check(poll(&pfd, 1, 0) == 0 && !(pfd.revents & (POLLERR | POLLHUP)),
        "O_WRONLY pipe remained healthy after back-to-back writes");
  check(write(wo, &on_req, sizeof on_req) == static_cast<ssize_t>(sizeof on_req),
        "O_WRONLY write after burst");
  check(wait_desired(torch::kRequestOn, static_cast<int32_t>(getpid()), 0.5f),
        "O_WRONLY final ON processed");
  close(wo);
  check(wait_desired(torch::kRequestRelease, 0, 0.0f), "O_WRONLY close released ON");
}

int main() {
  shm::init();
  torch::init();
  test_status_capability_across_disconnect();
  test_simultaneous_owner_exit_and_new_on();
  test_owner_watch_without_pidfd();
  test_inherited_descriptor_writes();
  test_wronly_packet_mode();
  if (failures != 0) {
    fprintf(stderr, "%d torchtest failure(s)\n", failures);
    return 1;
  }
  printf("torchtest: ok\n");
  return 0;
}
