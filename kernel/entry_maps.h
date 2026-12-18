// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once
#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstring>

namespace idroid::memobj {

// A mapping rules out a backing immediately. An unseen backing needs EOF
// from every process before the collector may consider freeing it.
template <size_t N, typename Read>
bool exclude_mapped_entries(bool (&cand)[N], size_t& remaining, Read read) {
  constexpr char prefix[] = "/.ikernel-shm/mem-";
  constexpr size_t overlap = sizeof prefix - 1 + 10;  // file_of prints an int in decimal
  constexpr size_t block = 64 << 10;
  static thread_local char chunk[block + overlap + 1];
  size_t kept = 0;
  for (;;) {
    const auto got = read(chunk + kept, block);
    if (got < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    const size_t n = kept + static_cast<size_t>(got);
    chunk[n] = 0;
    const char* p = chunk;
    while ((p = strstr(p, prefix))) {
      p += sizeof prefix - 1;
      unsigned id;
      const auto result = std::from_chars(p, chunk + n, id);
      if (result.ptr == chunk + n && got) break;  // more digits may follow
      if (result.ec == std::errc{} && id > 0 && id < N && cand[id]) {
        cand[id] = false;
        if (--remaining == 0) return true;
      }
      p = result.ptr;
    }
    if (!got) return true;
    // A read may split the prefix or the id. A repeated name consumes no second candidate.
    kept = std::min(n, overlap);
    memmove(chunk, chunk + n - kept, kept);
  }
}

}  // namespace idroid::memobj
