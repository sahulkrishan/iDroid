// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of shm::alloc, shm::alloc_raw, and punched-hole large-block reuse.
//   scripts/test-host.sh
#include <sys/mman.h>
#include <unistd.h>

#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "../../kernel/shm.h"

namespace idroid {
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
}  // namespace idroid

using namespace idroid;

static int failures;

static void check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok" : "FAIL", what);
  if (!ok) ++failures;
}

static bool all_zero(const uint8_t* p, size_t n) {
  for (size_t i = 0; i < n; ++i)
    if (p[i] != 0) return false;
  return true;
}

// Residency is checked after zero/free returns. A later shmem collapse can
// repopulate a correctly punched hole without any access by this process.
// Exclude that independent operation on these test pages, not on the arena
// in production. Kernels without THP may reject the advice; still run every
// residency assertion there rather than skipping the check.
static void exclude_collapse(void* p, size_t n) {
  const size_t page = sysconf(_SC_PAGESIZE), mask = page - 1;
  const uintptr_t lo = reinterpret_cast<uintptr_t>(p) & ~mask;
  const uintptr_t hi = (reinterpret_cast<uintptr_t>(p) + n + mask) & ~mask;
  const int rc = madvise(reinterpret_cast<void*>(lo), hi - lo, MADV_NOHUGEPAGE);
  check(rc == 0 || errno == EINVAL, "set the residency fixture's local collapse policy");
}

static size_t count_resident_pages(void* addr, size_t len, size_t page) {
  std::vector<unsigned char> vec(len / page, 0);
  if (mincore(addr, len, vec.data()) != 0) {
    fprintf(stderr, "mincore failed: %s\n", strerror(errno));
    return static_cast<size_t>(-1);
  }
  size_t resident = 0;
  for (size_t i = 0; i < vec.size(); ++i)
    if (vec[i] & 1) {
      if (!resident) fprintf(stderr, "first resident page: %zu of %zu\n", i, vec.size());
      ++resident;
    }
  return resident;
}

static void check_tail_non_resident(const void* p, size_t n, const char* what) {
  const size_t page = sysconf(_SC_PAGESIZE);
  const uintptr_t mask = page - 1;
  uintptr_t page1 = (reinterpret_cast<uintptr_t>(p) + mask) & ~mask;
  uintptr_t end_aligned = (reinterpret_cast<uintptr_t>(p) + n + mask) & ~mask;
  size_t tail_len = static_cast<size_t>(end_aligned - page1);
  check(tail_len == n, "punched tail length covers final partial page");
  check(count_resident_pages(reinterpret_cast<void*>(page1), tail_len, page) == 0, what);
}

int main() {
  shm::init();

  // 1. Small/medium reused blocks zero all requested bytes after dirty free (via alloc & alloc_raw).
  for (size_t n : {size_t{1}, size_t{17}, size_t{4096}, size_t{65536}, size_t{524288}}) {
    uint8_t* p1 = static_cast<uint8_t*>(shm::alloc(n));
    check(p1 != nullptr && all_zero(p1, n), "small fresh alloc is zero");
    memset(p1, 0xA5, n);
    shm::free(p1);

    uint8_t* p2 = static_cast<uint8_t*>(shm::alloc(n));
    check(p2 == p1 && all_zero(p2, n), "small reused alloc is zeroed");
    shm::free(p2);

    uint8_t* p3 = static_cast<uint8_t*>(shm::alloc_raw(n));
    check(p3 == p1, "small alloc_raw reuses free list slot");
    memset(p3, 0x5A, n);
    shm::free(p3);

    uint8_t* p4 = static_cast<uint8_t*>(shm::alloc(n));
    check(p4 == p1 && all_zero(p4, n), "small alloc after alloc_raw+free is zeroed");
    shm::free(p4);
  }

  // 2. Large (>1 MiB) reused block keeps punched zero holes instead of re-faulting every page.
  constexpr size_t kBig = 2 * 1024 * 1024;
  const size_t page = sysconf(_SC_PAGESIZE);
  uint8_t* b1 = static_cast<uint8_t*>(shm::alloc(kBig));
  check(b1 != nullptr, "large fresh alloc succeeds");
  exclude_collapse(b1, kBig);
  memset(b1, 0xA5, page);
  b1[kBig / 2] = 0xA5;
  b1[kBig - 1] = 0xA5;
  shm::free(b1);

  uint8_t* b2 = static_cast<uint8_t*>(shm::alloc(kBig));
  check(b2 == b1, "large reused alloc pops same block");
  check_tail_non_resident(b2, kBig, "large reused alloc leaves punched pages non-resident");
  check(b2[0] == 0 && b2[4079] == 0 && b2[4080] == 0 && b2[kBig / 2] == 0 && b2[kBig - 1] == 0,
        "large reused alloc reads zero across head page and punched holes");
  check(all_zero(b2, page), "both sides of the host page boundary are zero");
  shm::free(b2);

  // 3. alloc_raw on large block followed by alloc still yields clean zeroed memory.
  uint8_t* b3 = static_cast<uint8_t*>(shm::alloc_raw(kBig));
  check(b3 == b1, "large alloc_raw reuses block");
  b3[0] = 0x3C;
  b3[4080] = 0x3C;
  b3[kBig / 2] = 0x3C;
  b3[kBig - 1] = 0x3C;
  check(b3[0] == 0x3C && b3[kBig / 2] == 0x3C && b3[kBig - 1] == 0x3C,
        "large alloc_raw accepts writes");
  shm::free(b3);

  uint8_t* b4 = static_cast<uint8_t*>(shm::alloc(kBig));
  check(b4 == b1, "large alloc after alloc_raw reuses block");
  check_tail_non_resident(b4, kBig, "large alloc after alloc_raw preserves zero-hole residency");
  check(all_zero(b4, kBig), "large alloc after alloc_raw+free is zero across full 2 MiB");
  shm::free(b4);

  // A page-aligned start and a partial last page must keep the following bytes.
  auto* bytes = static_cast<uint8_t*>(shm::alloc(4 * page));
  exclude_collapse(bytes, 4 * page);
  const uintptr_t mask = page - 1;
  auto* start = reinterpret_cast<uint8_t*>((reinterpret_cast<uintptr_t>(bytes) + page) & ~mask);
  const size_t len = page + page / 2;
  memset(start - 1, 0x5A, len + 2);
  shm::zero(start, len);
  check(count_resident_pages(start, page, page) == 0, "zero releases the complete host page");
  check(all_zero(start, len) && start[-1] == 0x5A && start[len] == 0x5A,
        "zero retains the bytes on either side of the range");
  shm::free(bytes);

  if (failures) {
    fprintf(stderr, "shmtest: %d failed\n", failures);
    return 1;
  }
  printf("shmtest: all ok\n");
  return 0;
}
