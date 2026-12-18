// SPDX-License-Identifier: GPL-3.0-or-later

// Unit tests for vm::private_file_tail() and the 16 KiB guest-page zero-fill tail overlay
// applied by do_mmap() on 4 KiB Linux hosts.
#include "../../kernel/vm.h"

#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

using idroid::vm::kPage;
using idroid::vm::private_file_tail;
using idroid::vm::Range;

int failures = 0;

void check(bool cond, const char* msg) {
  if (!cond) {
    fprintf(stderr, "FAIL: %s\n", msg);
    ++failures;
  }
}

void check_range(Range got, uint64_t lo, uint64_t hi, const char* msg) {
  if (got.lo != lo || got.hi != hi) {
    fprintf(stderr, "FAIL: %s (got [%#llx, %#llx), want [%#llx, %#llx))\n", msg,
            static_cast<unsigned long long>(got.lo), static_cast<unsigned long long>(got.hi),
            static_cast<unsigned long long>(lo), static_cast<unsigned long long>(hi));
    ++failures;
  }
}

void test_tail_ranges() {
  constexpr uint64_t kHost4k = 4096;
  // Empty file or offset at EOF: no guest page backed, reading offset 0 must still SIGBUS.
  check_range(private_file_tail(0, kPage, kHost4k), 0, 0, "empty file has no tail");
  // Small files within a single 16 KiB guest page.
  check_range(private_file_tail(1, kPage, kHost4k), 0x1000, 0x4000, "1-byte file fills 4K..16K");
  check_range(private_file_tail(4095, kPage, kHost4k), 0x1000, 0x4000, "4095-byte file fills 4K..16K");
  check_range(private_file_tail(4096, kPage, kHost4k), 0x1000, 0x4000, "4 KiB file fills 4K..16K");
  check_range(private_file_tail(4097, kPage, kHost4k), 0x2000, 0x4000, "4097-byte file fills 8K..16K");
  check_range(private_file_tail(8192, 2 * kPage, kHost4k), 0x2000, 0x4000,
              "8 KiB file mapped 32 KiB fills 8K..16K only");
  check_range(private_file_tail(12288, kPage, kHost4k), 0x3000, 0x4000, "12 KiB file fills 12K..16K");
  check_range(private_file_tail(12289, kPage, kHost4k), 0, 0,
              "12289-byte file already reaches final 4 KiB sub-page");
  check_range(private_file_tail(16384, 2 * kPage, kHost4k), 0, 0,
              "16 KiB-aligned file needs no tail; second guest page stays SIGBUS");
  // Multi-page files ending mid-16 KiB page.
  check_range(private_file_tail(kPage + 8192, 4 * kPage, kHost4k), 0x6000, 0x8000,
              "24 KiB file fills 24K..32K only");
  // File covers or exceeds the mapping length.
  check_range(private_file_tail(2 * kPage, 2 * kPage, kHost4k), 0, 0, "in_file == len");
  check_range(private_file_tail(3 * kPage, 2 * kPage, kHost4k), 0, 0, "in_file > len");
  // 16 KiB host kernel needs no sub-page tail.
  check_range(private_file_tail(8192, 2 * kPage, kPage), 0, 0, "16 KiB host needs no tail");
  // Invalid host_page inputs are rejected cleanly.
  check_range(private_file_tail(8192, 2 * kPage, 0), 0, 0, "host_page == 0");
  check_range(private_file_tail(8192, 2 * kPage, 3000), 0, 0, "non-power-of-two host_page");
}

int read_byte_in_child(const volatile uint8_t* ptr) {
  pid_t pid = fork();
  if (pid < 0) return -1;
  if (pid == 0) {
    uint8_t v = *ptr;
    _exit(v);
  }
  int status = 0;
  if (waitpid(pid, &status, 0) < 0) return -1;
  if (WIFSIGNALED(status)) return -WTERMSIG(status);
  if (WIFEXITED(status)) return WEXITSTATUS(status);
  return -1;
}

void test_live_private_mmap_tail() {
  const long hpage_raw = sysconf(_SC_PAGESIZE);
  const uint64_t host_page = hpage_raw > 0 ? static_cast<uint64_t>(hpage_raw) : 4096ull;
  if (host_page >= kPage) {
    printf("mmaptailtest: host page is %llu bytes, skipping 4 KiB live mmap test\n",
           static_cast<unsigned long long>(host_page));
    return;
  }

  char path[] = "/data/local/tmp/idroid-mmaptail.XXXXXX";
  int fd = mkstemp(path);
  if (fd < 0) {
    char fallback[] = "/tmp/idroid-mmaptail.XXXXXX";
    fd = mkstemp(fallback);
    if (fd >= 0) unlink(fallback);
  } else {
    unlink(path);
  }
  check(fd >= 0, "create temporary test file");
  if (fd < 0) return;

  constexpr size_t kFileSize = 8192;
  constexpr size_t kMapLen = 2 * kPage;  // 32 KiB
  uint8_t buf[kFileSize];
  memset(buf, 0x5a, sizeof buf);
  check(write(fd, buf, sizeof buf) == static_cast<ssize_t>(sizeof buf), "write 8 KiB file");

  void* base = mmap(nullptr, kMapLen, PROT_READ, MAP_PRIVATE, fd, 0);
  check(base != MAP_FAILED, "mmap 32 KiB MAP_PRIVATE over 8 KiB file");
  if (base == MAP_FAILED) {
    close(fd);
    return;
  }

  const Range tail = private_file_tail(kFileSize, kMapLen, host_page);
  check_range(tail, 0x2000, 0x4000, "live 8 KiB file tail is [8 KiB, 16 KiB)");
  void* overlaid = mmap(static_cast<uint8_t*>(base) + tail.lo, static_cast<size_t>(tail.hi - tail.lo),
                        PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  check(overlaid != MAP_FAILED, "overlay anonymous zero tail");

  const volatile uint8_t* p = static_cast<const volatile uint8_t*>(base);
  check(read_byte_in_child(p + 0) == 0x5a, "byte 0 reads file contents");
  check(read_byte_in_child(p + 8191) == 0x5a, "byte 8191 reads file contents");
  check(read_byte_in_child(p + 8192) == 0, "byte 8192 (+0x2000) reads 0 without SIGBUS");
  check(read_byte_in_child(p + 16383) == 0, "byte 16383 (+0x3fff) reads 0 without SIGBUS");
  check(read_byte_in_child(p + 16384) == -SIGBUS,
        "byte 16384 (+0x4000, next 16 KiB guest page) still raises SIGBUS");

  munmap(base, kMapLen);
  close(fd);
}

}  // namespace

int main() {
  test_tail_ranges();
  test_live_private_mmap_tail();
  printf("mmaptailtest: %s (%d failure(s))\n", failures ? "FAIL" : "ok", failures);
  return failures != 0;
}
