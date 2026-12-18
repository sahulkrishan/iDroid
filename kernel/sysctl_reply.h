// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>

#include "darwin.h"

namespace idroid::trap::sysctl_detail {

// Writes a sysctl.name2oid reply (an int[] OID) into the guest's oldp/oldlenp
// buffers, matching XNU's copyin/copyout and ENOMEM/EFAULT semantics.
// Returns 0 on success or a Darwin errno (EFAULT_ / ENOMEM_) on failure.
template <typename CopyIn, typename CopyOut>
int write_oid_reply(uint64_t oldp, uint64_t oldlenp, const void* oid, uint64_t size,
                    CopyIn&& copy_in, CopyOut&& copy_out) {
  namespace d = idroid::darwin;
  if (!oldlenp) return oldp ? d::EFAULT_ : 0;
  uint64_t cap = 0;
  if (oldp && !copy_in(&cap, oldlenp, sizeof cap)) return d::EFAULT_;
  if (!copy_out(oldlenp, &size, sizeof size)) return d::EFAULT_;
  if (!oldp) return 0;
  if (cap < size) return d::ENOMEM_;
  return copy_out(oldp, oid, static_cast<size_t>(size)) ? 0 : d::EFAULT_;
}

// A part of an answer that XNU's handler writes with one SYSCTL_OUT.
struct Piece {
  const void* data;
  uint64_t size;
};

// A dotted name's pieces as XNU's sysctl.name writes them: each component, a dot before
// every one after the first, then the NUL. Returns how many (0 when cap is too small).
inline size_t name_pieces(const char* name, Piece* out, size_t cap) {
  size_t count = 0;
  for (const char* c = name;;) {
    const char* dot = c;
    while (*dot && *dot != '.') ++dot;
    if (c != name) {
      if (count == cap) return 0;
      out[count++] = {".", 1};
    }
    if (count == cap) return 0;
    out[count++] = {c, static_cast<uint64_t>(dot - c)};
    if (!*dot) break;
    c = dot + 1;
  }
  if (count == cap) return 0;
  out[count++] = {"", 1};
  return count;
}

// Writes an answer made of pieces into the guest's oldp/oldlenp as XNU's SYSCTL_OUT does
// (sysctl.name, sysctl.oidfmt; tests/abi/oidfmt.c): each piece whole or not at all, the
// first that does not fit ends it with ENOMEM, and *oldlenp is the length of the pieces
// written; a buffer with no length holds none. Without a buffer, *oldlenp is the whole
// answer's length. Returns 0 or a Darwin errno (ENOMEM_ / EFAULT_).
template <typename CopyIn, typename CopyOut>
int write_pieces(uint64_t oldp, uint64_t oldlenp, const Piece* pieces, size_t count,
                 CopyIn&& copy_in, CopyOut&& copy_out) {
  namespace d = idroid::darwin;
  uint64_t cap = 0, done = 0;
  if (oldp && oldlenp && !copy_in(&cap, oldlenp, sizeof cap)) return d::EFAULT_;
  int err = 0;
  for (size_t i = 0; i < count; ++i) {
    if (oldp) {
      if (cap - done < pieces[i].size) {
        err = d::ENOMEM_;
        break;
      }
      if (pieces[i].size && !copy_out(oldp + done, pieces[i].data, static_cast<size_t>(pieces[i].size)))
        return d::EFAULT_;
    }
    done += pieces[i].size;
  }
  if (oldlenp && !copy_out(oldlenp, &done, sizeof done)) return d::EFAULT_;
  return err;
}

}  // namespace idroid::trap::sysctl_detail
