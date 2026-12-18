// SPDX-License-Identifier: GPL-3.0-or-later
// Exercise the actual header reader on synthetic non-executed memfd contents.
#include <sys/syscall.h>
#include <unistd.h>
#include <cassert>
#include <cstdlib>
#include "../../kernel/loader.h"

namespace idroid::loader {
static int header_reads;
static size_t probe_limit;
static ssize_t pread(int fd, void* dst, size_t size, off_t offset) {
  if (++header_reads == 1 && probe_limit && size > probe_limit) size = probe_limit;
  return ::pread(fd, dst, size, offset);
}
}
#include "../../kernel/loader.cpp"

static bool test_mac;
bool idroid::identity::mac() { return test_mac; }
uint32_t idroid::g_log_mask;
void idroid::logf(const char*, ...) {}
void idroid::fatal(const char*, ...) { std::abort(); }

static void check_macho_header() {
  using namespace idroid::loader;
  using namespace idroid::macho;
  int fd = static_cast<int>(syscall(SYS_memfd_create, "header", 1));
  if (fd < 0) std::abort();
  uint8_t hdr[kHeaderSize];
  uint64_t base, limit;
  auto read_header = [&](size_t size, size_t probe = 0) {
    header_reads = 0;
    probe_limit = probe;
    base = 0;
    limit = size;
    return read_macho_header(fd, "fixture", base, limit, hdr);
  };
  uint32_t thin[8] = {kMagic64, kCpuTypeArm64, 2, 2, 0, 0, 0, 0};
  for (uint32_t type : {2u, 7u}) {
    thin[3] = type;
    if (pwrite(fd, thin, sizeof thin, 0) != sizeof thin) std::abort();
    assert(read_header(sizeof thin) && header_reads == 1 && !memcmp(hdr, thin, sizeof thin));
    assert(base == 0 && limit == sizeof thin);
  }
  assert(read_header(sizeof thin, 8) && header_reads == 2 && parse_header(hdr).filetype == 7);
  assert(!read_header(sizeof thin - 1));
  if (ftruncate(fd, sizeof thin - 1)) std::abort();
  assert(!read_header(sizeof thin));  // shrank since fstat

  for (bool wide : {false, true}) {
    uint32_t fat[18] = {};
    fat[0] = __builtin_bswap32(wide ? 0xcafebabf : 0xcafebabe);
    fat[1] = __builtin_bswap32(2);
    for (int i : {0, 1}) {
      uint32_t* a = fat + 2 + i * (wide ? 8 : 5);
      a[0] = __builtin_bswap32(kCpuTypeArm64);
      a[1] = __builtin_bswap32(i * 2);
      a[wide ? 3 : 2] = __builtin_bswap32(128 + i * 64);
      a[wide ? 5 : 3] = __builtin_bswap32(sizeof thin);
      thin[2] = i * 2;
      if (pwrite(fd, thin, sizeof thin, 128 + i * 64) != sizeof thin) std::abort();
    }
    if (pwrite(fd, fat, sizeof fat, 0) != sizeof fat) std::abort();
    test_mac = false;
    assert(read_header(224) && base == 128 && limit == 32 && parse_header(hdr).cpusubtype == 0);
    test_mac = true;
    assert(read_header(224) && base == 192 && limit == 32 && parse_header(hdr).cpusubtype == 2);
    assert(read_header(224, 8) && base == 192 && limit == 32 && parse_header(hdr).cpusubtype == 2);
    assert(read_header(223) && base == 128 && parse_header(hdr).cpusubtype == 0);
    assert(!read_header(159));
    fat[2 + (wide ? 5 : 3)] = __builtin_bswap32(31);
    if (pwrite(fd, fat, sizeof fat, 0) != sizeof fat) std::abort();
    assert(!read_header(159));  // first slice fits, but not its header
  }
  test_mac = false;
  close(fd);
  printf("Mach-O headers: 1 pread each for executable and dyld, short reads and fat32/64 selection ok\n");
}

int main() { check_macho_header(); }
