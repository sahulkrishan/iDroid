// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of record_system_event's strings (kernel/system_event.h): the two sizes the call
// keeps them in, EFAULT where they cannot be read (a null address, unreadable memory),
// ENAMETOOLONG where one does not end within its size, and reading whole where a string
// reaches into the next page instead of failing on the page past it. The reader takes one
// host page (4 KiB) at a time, so a 4 KiB host's unmapped pages past a string are not read.
//   scripts/test-host.sh
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "../../kernel/system_event.h"

namespace {

namespace d = idroid::darwin;
using idroid::trap::event_detail::kEventMax;
using idroid::trap::event_detail::kPayloadMax;
using idroid::trap::event_detail::read_string;

constexpr uint64_t kHostPage = 4096;
constexpr uint64_t kBase = 0x10000000;  // page aligned
constexpr size_t kPages = 4;

uint8_t g_mem[kHostPage * kPages];
bool g_fault = false;  // as of unmapped memory: nothing reads

int failures = 0;

void check(bool ok, const char* what) {
  if (!ok) {
    fprintf(stderr, "FAIL %s\n", what);
    ++failures;
  } else {
    printf("ok %s\n", what);
  }
}

bool copy_in(void* dst, uint64_t src, size_t n) {
  if (g_fault || !n || src < kBase || src + n > kBase + sizeof g_mem) return false;
  memcpy(dst, g_mem + (src - kBase), n);
  return true;
}

void clear() { memset(g_mem, 0, sizeof g_mem); }

void put(uint64_t addr, const char* s) {
  memcpy(g_mem + (addr - kBase), s, strlen(s) + 1);
}

void fill(uint64_t addr, char c, size_t n) { memset(g_mem + (addr - kBase), c, n); }

}  // namespace

int main() {
  char out[kEventMax];
  char payload[kPayloadMax];

  check(kEventMax == 64 && kPayloadMax == 96, "the event and payload sizes are 64 and 96 bytes");

  check(read_string(0, out, kEventMax, copy_in) == d::EFAULT_, "a null address returns EFAULT");

  g_fault = true;
  check(read_string(kBase + 16, out, kEventMax, copy_in) == d::EFAULT_, "unreadable memory returns EFAULT");
  g_fault = false;

  clear();
  put(kBase + 16, "boot task");
  check(read_string(kBase + 16, out, kEventMax, copy_in) == 0 && strcmp(out, "boot task") == 0,
        "an event of a few bytes reads whole");

  // The last byte of the size is the NUL: 63 characters fit.
  {
    char exact[kEventMax];
    memset(exact, 'x', kEventMax - 1);
    exact[kEventMax - 1] = 0;
    clear();
    put(kBase + 16, exact);
    check(read_string(kBase + 16, out, kEventMax, copy_in) == 0 && out[kEventMax - 1] == 0,
          "an event of the full size less its NUL reads whole");
  }

  clear();
  fill(kBase + 16, 'x', kEventMax);
  check(read_string(kBase + 16, out, kEventMax, copy_in) == d::ENAMETOOLONG_,
        "an event with no NUL within 64 bytes returns ENAMETOOLONG");

  clear();
  fill(kBase + 16, 'x', 200);
  check(read_string(kBase + 16, out, kEventMax, copy_in) == d::ENAMETOOLONG_,
        "an event whose NUL lies past 64 bytes returns ENAMETOOLONG");

  clear();
  put(kBase + 2 * kHostPage - 4, "abc");
  check(read_string(kBase + 2 * kHostPage - 4, out, kEventMax, copy_in) == 0 && strcmp(out, "abc") == 0,
        "an event ending within its page reads whole");

  // Its NUL is the first byte of the next page: only that page is read, not the ones past it.
  clear();
  put(kBase + 2 * kHostPage - 1, "a");
  check(read_string(kBase + 2 * kHostPage - 1, out, kEventMax, copy_in) == 0 && strcmp(out, "a") == 0,
        "an event whose NUL is in the next page reads whole");

  // Nothing past the last page is read: a string that does not end within the mapped memory
  // fails where the memory itself is not there.
  clear();
  fill(kBase + kPages * kHostPage - 1, 'a', 1);
  check(read_string(kBase + kPages * kHostPage - 1, out, kEventMax, copy_in) == d::EFAULT_,
        "an event that does not end within the mapped memory returns EFAULT");

  clear();
  char long_payload[kPayloadMax];
  memset(long_payload, 'p', kPayloadMax - 1);
  long_payload[kPayloadMax - 1] = 0;
  put(kBase + 16, long_payload);
  check(read_string(kBase + 16, payload, kPayloadMax, copy_in) == 0 && payload[kPayloadMax - 1] == 0,
        "a payload of the full size less its NUL reads whole");

  if (failures) return 1;
  printf("all systemeventtest checks passed\n");
  return 0;
}
