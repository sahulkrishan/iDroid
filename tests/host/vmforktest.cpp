// SPDX-License-Identifier: GPL-3.0-or-later

// A process forked while another of its threads is in vm.cpp's allocator or in
// make_shareable must still allocate and share memory itself (vm::before_fork and
// vm::share_before_fork, and their after_fork, as fork_guest calls them): launchd spawns while its other threads map
// memory, and a child that inherited one of those locks held stops for good.
//   scripts/test-host.sh
#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../../kernel/identity.h"
#include "../../kernel/log.h"
#include "../../kernel/memobj.h"
#include "../../kernel/vm.h"

namespace idroid {

uint32_t g_log_mask = 0;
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

namespace identity {
bool mac() { return false; }
}  // namespace identity

namespace memobj {
bool prepare_write(uint64_t, uint64_t) { return false; }
void forget_region(uint64_t, uint64_t) {}
void on_unmap(uint64_t, uint64_t) {}
void on_protect(uint64_t, uint64_t, int) {}
void reset_local() {}
bool region(uint64_t, Region*) { return false; }
}  // namespace memobj

}  // namespace idroid

using namespace idroid;

static int failures;

static void check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok" : "FAIL", what);
  if (!ok) ++failures;
}

static std::atomic<bool> g_stop{false};

// Marks a large range used and free again, over and over: the allocator's lock is held
// most of the time.
static void* mark_loop(void*) {
  constexpr uint64_t kAt = vm::kGuestLo + (1ull << 32), kLen = 1ull << 32;
  while (!g_stop.load(std::memory_order_relaxed)) {
    vm::mark(kAt, kLen, true);
    vm::mark(kAt, kLen, false);
  }
  return nullptr;
}

// Makes populated private memory shareable, over and over: its lock is held while the
// bytes move into the memory file.
static void* share_loop(void*) {
  constexpr size_t kLen = 16u << 20;
  while (!g_stop.load(std::memory_order_relaxed)) {
    void* m = mmap(nullptr, kLen, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED) break;
    memset(m, 0x5A, kLen);
    vm::make_shareable(reinterpret_cast<uint64_t>(m), kLen, PROT_READ | PROT_WRITE);
    munmap(m, kLen);
  }
  return nullptr;
}

// Forks `rounds` times while `loop` runs; each child does what the loop does once, under
// an alarm. Returns how many children were stopped (killed by the alarm) or failed.
static int fork_during(void* (*loop)(void*), int rounds, bool (*in_child)()) {
  g_stop = false;
  pthread_t t;
  pthread_create(&t, nullptr, loop, nullptr);
  usleep(20 * 1000);
  int bad = 0;
  for (int r = 0; r < rounds; ++r) {
    vm::before_fork();
    vm::share_before_fork();
    pid_t child = fork();
    vm::share_after_fork();
    vm::after_fork();
    if (child == 0) {
      alarm(2);
      _exit(in_child() ? 0 : 2);
    }
    int status = 0;
    if (child < 0 || waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0)
      ++bad;
    usleep(1000);
  }
  g_stop = true;
  pthread_join(t, nullptr);
  return bad;
}

static bool child_marks() {
  constexpr uint64_t kAt = vm::kGuestLo + (1ull << 34);
  vm::mark(kAt, vm::kPage, true);
  const bool used = !vm::is_free(kAt, vm::kPage);
  vm::mark(kAt, vm::kPage, false);
  return used && vm::is_free(kAt, vm::kPage);
}

static bool child_shares() {
  constexpr size_t kLen = 4 * vm::kPage;
  auto* m = static_cast<uint8_t*>(
      mmap(nullptr, kLen, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  if (m == MAP_FAILED) return false;
  m[0] = 0x11;
  if (!vm::make_shareable(reinterpret_cast<uint64_t>(m), kLen, PROT_READ | PROT_WRITE))
    return false;
  m[1] = 0x22;  // writable again
  return m[0] == 0x11 && m[1] == 0x22;
}

int main() {
  constexpr int kRounds = 40;
  int bad = fork_during(mark_loop, kRounds, child_marks);
  printf("  allocator: %d of %d children stopped or failed\n", bad, kRounds);
  check(bad == 0, "a child forked while another thread holds the allocator's lock allocates");

  bad = fork_during(share_loop, kRounds, child_shares);
  printf("  make_shareable: %d of %d children stopped or failed\n", bad, kRounds);
  check(bad == 0, "a child forked during make_shareable makes memory shareable itself");

  check(child_marks() && child_shares(), "the parent allocates and shares after the forks");
  if (failures) {
    printf("%d failure(s)\n", failures);
    return 1;
  }
  printf("all passed\n");
  return 0;
}
