// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The event and payload of record_system_event (bsd_misc.cpp): what a guest system reports
// about itself, in two strings of the sizes the call keeps them in.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "darwin.h"

namespace idroid::trap::event_detail {

// A string is held in this many bytes, its last one the NUL: the sizes XNU's os/system_event_log.h
// keeps them in (SYSTEM_EVENT_EVENT_MAX, SYSTEM_EVENT_PAYLOAD_MAX), which the guest's system
// event log writes its strings within.
inline constexpr size_t kEventMax = 64, kPayloadMax = 96;

// The guest's NUL-terminated string within cap bytes, into out. 0 where it was read whole;
// EFAULT where the bytes cannot be read (a null address among them), ENAMETOOLONG where no
// NUL comes within cap. Read to the end of a host page at a time (4 KiB: no host page is
// smaller), so that a string which ends before unmapped memory is read whole instead of
// failing on the page past it.
template <typename CopyIn>
int read_string(uint64_t addr, char* out, size_t cap, CopyIn&& copy_in) {
  namespace d = idroid::darwin;
  if (!addr) return d::EFAULT_;
  size_t len = 0;
  while (len < cap) {
    size_t n = std::min<size_t>(cap - len, 4096 - ((addr + len) & 4095));
    if (!copy_in(out + len, addr + len, n)) return d::EFAULT_;
    if (void* nul = std::memchr(out + len, 0, n)) {
      len = static_cast<size_t>(static_cast<char*>(nul) - out);
      out[len] = 0;
      return 0;
    }
    len += n;
  }
  return d::ENAMETOOLONG_;
}

}  // namespace idroid::trap::event_detail
