// SPDX-License-Identifier: GPL-3.0-or-later

// Bounded Mach-O LC_CODE_SIGNATURE parser used by kernel/codesign.cpp (and directly
// unit-tested by tests/host/codesigntest.cpp without arm64 trap dependencies).
#pragma once

#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace idroid::trap::codesign_parse {

inline constexpr uint32_t kMaxSigBytes = 64u * 1024u * 1024u;

inline uint32_t be32(const uint8_t* p) {
  return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}
inline uint32_t le32(const uint8_t* p) {
  uint32_t v;
  memcpy(&v, p, 4);
  return v;
}

// Minimal SHA-256 (FIPS 180-4) for computing CS_OPS_CDHASH from CodeDirectory blobs.
inline void sha256(const uint8_t* data, size_t len, uint8_t out[32]) {
  static constexpr uint32_t kK[64] = {
      0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
      0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
      0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
      0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
      0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
      0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
      0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
      0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
  };
  auto rotr = [](uint32_t x, unsigned n) { return (x >> n) | (x << (32 - n)); };
  uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                   0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  auto compress = [&](const uint8_t blk[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) w[i] = be32(blk + i * 4);
    for (int i = 16; i < 64; ++i) {
      uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
      uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 64; ++i) {
      uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
      uint32_t ch = (e & f) ^ ((~e) & g);
      uint32_t t1 = hh + S1 + ch + kK[i] + w[i];
      uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
      uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
      uint32_t t2 = S0 + maj;
      hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
  };
  size_t off = 0;
  for (; off + 64 <= len; off += 64) compress(data + off);
  uint8_t tail[128] = {};
  size_t rem = len - off;
  if (rem) memcpy(tail, data + off, rem);
  tail[rem] = 0x80;
  size_t total = (rem < 56) ? 64 : 128;
  uint64_t bits = static_cast<uint64_t>(len) * 8;
  for (int i = 0; i < 8; ++i) tail[total - 1 - i] = static_cast<uint8_t>(bits >> (i * 8));
  compress(tail);
  if (total == 128) compress(tail + 64);
  for (int i = 0; i < 8; ++i) {
    out[i * 4 + 0] = static_cast<uint8_t>(h[i] >> 24);
    out[i * 4 + 1] = static_cast<uint8_t>(h[i] >> 16);
    out[i * 4 + 2] = static_cast<uint8_t>(h[i] >> 8);
    out[i * 4 + 3] = static_cast<uint8_t>(h[i]);
  }
}

struct ParsedSig {
  char ident[256];
  char team[64];
  uint64_t slice_offset;
  uint64_t superblob_file_off;  // file offset of CS_SuperBlob (for on-demand CS_OPS_BLOB)
  uint64_t cd_file_off;         // file offset of chosen SHA-256 CodeDirectory (for on-demand CDHash)
  uint32_t cd_flags;
  uint8_t cdhash[20];
  bool has_cdhash;
  uint32_t cd_off;     // byte offset of chosen SHA-256 CodeDirectory within superblob
  uint32_t cd_len;     // byte length of chosen SHA-256 CodeDirectory
  bool cd_pending;     // true when cdhash is deferred until ensure_cdhash()
  uint8_t* superblob;  // CS_SuperBlob (0xfade0cc0) when keep_superblob=true; nullptr otherwise
  uint32_t superblob_len;
  uint8_t* ents;       // XML entitlements blob, with its header
  uint32_t ents_len;
  uint8_t* der;        // DER entitlements blob, with its header
  uint32_t der_len;
};

inline void free_parsed_sig(ParsedSig* s) {
  if (!s) return;
  free(s->superblob);
  free(s->ents);
  free(s->der);
  s->superblob = nullptr;
  s->ents = nullptr;
  s->der = nullptr;
  s->superblob_file_off = 0;
  s->superblob_len = 0;
  s->ents_len = 0;
  s->der_len = 0;
  s->cd_file_off = 0;
  s->cd_off = 0;
  s->cd_len = 0;
  s->cd_pending = false;
}

inline bool pread_all(int fd, void* buf, size_t len, uint64_t off) {
  auto* dst = static_cast<uint8_t*>(buf);
  size_t done = 0;
  while (done < len) {
    ssize_t n = pread(fd, dst + done, len - done, static_cast<off_t>(off + done));
    if (n < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (n == 0) {
      errno = EIO;
      return false;
    }
    done += static_cast<size_t>(n);
  }
  return true;
}

enum class CdhashResult {
  kOk,       // s->cdhash populated (s->has_cdhash == true)
  kAbsent,   // image has no SHA-256 CodeDirectory
  kIoError,  // deferred read from fd failed (caller should propagate error, not all-zero hash)
};

// Computes the SHA-256 CDHash lazily when parse_macho_signature() was called with
// eager_cdhash=false. When keep_superblob=false, callers pass an open `fd` to the image
// so the CodeDirectory can be read on demand without retaining the whole superblob in RAM.
inline CdhashResult ensure_cdhash_status(ParsedSig* s, int fd = -1) {
  if (!s) return CdhashResult::kAbsent;
  if (s->has_cdhash) return CdhashResult::kOk;
  if (!s->cd_pending || s->cd_len == 0 || s->cd_len > kMaxSigBytes) {
    s->cd_pending = false;
    return CdhashResult::kAbsent;
  }
  uint8_t digest[32];
  if (s->superblob) {
    if (s->cd_off > s->superblob_len || s->cd_len > s->superblob_len - s->cd_off) {
      s->cd_pending = false;
      return CdhashResult::kAbsent;
    }
    sha256(s->superblob + s->cd_off, s->cd_len, digest);
  } else {
    if (fd < 0) {
      errno = EBADF;
      return CdhashResult::kIoError;
    }
    uint8_t* buf = static_cast<uint8_t*>(malloc(s->cd_len));
    if (!buf) {
      errno = ENOMEM;
      return CdhashResult::kIoError;
    }
    bool ok = pread_all(fd, buf, s->cd_len, s->cd_file_off);
    const int saved_err = errno;
    if (ok) sha256(buf, s->cd_len, digest);
    free(buf);
    if (!ok) {
      errno = saved_err;
      return CdhashResult::kIoError;
    }
  }
  memcpy(s->cdhash, digest, 20);
  s->has_cdhash = true;
  s->cd_pending = false;
  return CdhashResult::kOk;
}

inline bool ensure_cdhash(ParsedSig* s, int fd = -1) {
  return ensure_cdhash_status(s, fd) == CdhashResult::kOk;
}

// Reads the embedded CS_SuperBlob on demand when keep_superblob=false.
// Caller owns *out (free()). On failure, sets *io_err (if non-null) to a Linux errno.
inline bool read_superblob(int fd, const ParsedSig& s, uint8_t** out, int* io_err = nullptr) {
  if (!out) return false;
  *out = nullptr;
  if (s.superblob_len < 12 || s.superblob_len > kMaxSigBytes) {
    if (io_err) *io_err = ENOENT;
    return false;
  }
  if (fd < 0) {
    if (io_err) *io_err = EBADF;
    return false;
  }
  uint8_t* buf = static_cast<uint8_t*>(malloc(s.superblob_len));
  if (!buf) {
    if (io_err) *io_err = ENOMEM;
    return false;
  }
  if (!pread_all(fd, buf, s.superblob_len, s.superblob_file_off)) {
    const int e = errno ? errno : EIO;
    free(buf);
    if (io_err) *io_err = e;
    return false;
  }
  if (be32(buf) != 0xfade0cc0) {
    free(buf);
    if (io_err) *io_err = EIO;
    return false;
  }
  *out = buf;
  return true;
}

inline void copy_bounded_cstr(char* dst, size_t cap, const uint8_t* src, size_t max_len) {
  if (!cap) return;
  size_t n = strnlen(reinterpret_cast<const char*>(src), max_len);
  if (n >= cap) n = cap - 1;
  memcpy(dst, src, n);
  dst[n] = '\0';
}

inline void replace_blob(uint8_t** dst, uint32_t* dst_len, const uint8_t* src, uint32_t len) {
  uint8_t* p = static_cast<uint8_t*>(malloc(len));
  if (!p) return;
  free(*dst);
  *dst = p;
  memcpy(*dst, src, len);
  *dst_len = len;
}

// Extracts the preferred SHA-256 CDHash (first 20 bytes) from a Mach-O LC_CODE_SIGNATURE
// SuperBlob at `sig_file_offset` of `sig_size` bytes in `fd`. Returns true if found.
inline bool parse_cdhash_at(int fd, uint64_t sig_file_offset, uint32_t sig_size,
                            uint8_t cdhash_out[20]) {
  if (!cdhash_out || sig_size < 12 || sig_size > kMaxSigBytes) return false;
  uint8_t* blob = static_cast<uint8_t*>(malloc(sig_size));
  if (!blob) return false;
  bool has_cdhash = false;
  if (pread(fd, blob, sig_size, static_cast<off_t>(sig_file_offset)) ==
          static_cast<ssize_t>(sig_size) &&
      be32(blob) == 0xfade0cc0) {
    uint32_t count = be32(blob + 8);
    const uint32_t max_count = (sig_size - 12) / 8;
    if (count > max_count) count = max_count;
    bool best_sha256 = false;
    for (uint32_t k = 0; k < count; ++k) {
      const uint32_t type = be32(blob + 12 + k * 8);
      const uint32_t boff = be32(blob + 16 + k * 8);
      if (boff > sig_size || sig_size - boff < 8) continue;
      const uint8_t* b = blob + boff;
      const uint32_t magic = be32(b), blen = be32(b + 4);
      if (blen < 8 || blen > sig_size - boff) continue;
      if (magic == 0xfade0c02 && (type == 0 || (type >= 0x1000 && type < 0x1005))) {
        const uint8_t htype = blen > 37 ? b[37] : 0;
        if (htype == 2 && (!has_cdhash || !best_sha256)) {
          uint8_t digest[32];
          sha256(b, blen, digest);
          memcpy(cdhash_out, digest, 20);
          has_cdhash = true;
          best_sha256 = true;
        }
      }
    }
  }
  free(blob);
  return has_cdhash;
}

// Reads the signature of a (thin or fat) arm64e Mach-O from `fd`.
// When eager_cdhash is false, SHA-256 hashing of the CodeDirectory is deferred until
// ensure_cdhash(s, fd) is called. When keep_superblob is false, the raw superblob is
// freed immediately and only its file offsets/lengths are recorded for on-demand reads.
inline bool parse_macho_signature(int fd, ParsedSig* s, bool eager_cdhash = true,
                                  bool keep_superblob = true) {
  uint8_t h[32];
  uint64_t base = 0;
  bool ok = false;
  if (!pread_all(fd, h, 32, 0)) return false;
  if (be32(h) == 0xCAFEBABE) {  // fat: pick arm64
    uint32_t n = be32(h + 4);
    bool found_arch = false;
    for (uint32_t i = 0; i < n && i < 8; ++i) {
      uint8_t a[20];
      if (!pread_all(fd, a, 20, 8 + i * 20)) break;
      if (be32(a) == 0x0100000C) {
        base = be32(a + 8);
        found_arch = true;
        if ((be32(a + 4) & 0xff) == 2) break;
      }
    }
    if (!found_arch || !pread_all(fd, h, 32, base)) return false;
  }
  if (le32(h) != 0xFEEDFACF) return false;

  s->slice_offset = base;
  uint32_t ncmds = le32(h + 16), sz = le32(h + 20);
  if (sz == 0 || sz > kMaxSigBytes) return false;
  uint8_t* cmds = static_cast<uint8_t*>(malloc(sz));
  if (!cmds) return false;
  if (pread_all(fd, cmds, sz, base + 32)) {
    for (uint32_t i = 0, off = 0; i < ncmds && off + 8 <= sz; ++i) {
      uint32_t cmd = le32(cmds + off), csz = le32(cmds + off + 4);
      if (csz < 8 || csz > sz - off) break;
      if (cmd == 0x1d && csz >= 16) {  // LC_CODE_SIGNATURE
        uint32_t dataoff = le32(cmds + off + 8), datasize = le32(cmds + off + 12);
        if (datasize >= 12 && datasize <= kMaxSigBytes) {
          uint8_t* blob = static_cast<uint8_t*>(malloc(datasize));
          if (blob && pread_all(fd, blob, datasize, base + dataoff) &&
              be32(blob) == 0xfade0cc0) {
            uint32_t slen = be32(blob + 4);
            if (slen >= 12 && slen <= datasize) {
              s->superblob_file_off = base + dataoff;
              s->superblob_len = slen;
              if (keep_superblob) replace_blob(&s->superblob, &s->superblob_len, blob, slen);
            }
            uint32_t count = be32(blob + 8);
            uint32_t max_count = (datasize - 12) / 8;
            if (count > max_count) count = max_count;
            bool best_sha256 = false;
            for (uint32_t k = 0; k < count; ++k) {
              uint32_t type = be32(blob + 12 + k * 8), boff = be32(blob + 16 + k * 8);
              if (boff > datasize || datasize - boff < 8) continue;
              const uint8_t* b = blob + boff;
              uint32_t magic = be32(b), blen = be32(b + 4);
              if (blen < 8 || blen > datasize - boff) continue;
              if (magic == 0xfade0c02 && (type == 0 || (type >= 0x1000 && type < 0x1005))) {
                uint8_t htype = blen > 37 ? b[37] : 0;
                if (type == 0) {
                  if (blen >= 24) {
                    uint32_t version = be32(b + 8), ioff = be32(b + 20);
                    s->cd_flags = be32(b + 12);
                    if (ioff < blen) copy_bounded_cstr(s->ident, sizeof s->ident, b + ioff, blen - ioff);
                    if (version >= 0x20200 && blen >= 52) {
                      uint32_t toff = be32(b + 48);
                      if (toff && toff < blen) copy_bounded_cstr(s->team, sizeof s->team, b + toff, blen - toff);
                    }
                  }
                  ok = true;
                }
                if (htype == 2 && !best_sha256) {
                  if (!eager_cdhash && boff <= s->superblob_len &&
                      blen <= s->superblob_len - boff) {
                    s->cd_off = boff;
                    s->cd_len = blen;
                    s->cd_file_off = base + dataoff + boff;
                    s->cd_pending = true;
                  } else {
                    uint8_t digest[32];
                    sha256(b, blen, digest);
                    memcpy(s->cdhash, digest, 20);
                    s->has_cdhash = true;
                    s->cd_pending = false;
                  }
                  best_sha256 = true;
                }
              } else if (magic == 0xfade7171) {
                replace_blob(&s->ents, &s->ents_len, b, blen);
              } else if (magic == 0xfade7172) {
                replace_blob(&s->der, &s->der_len, b, blen);
              }
            }
          }
          free(blob);
        }
      }
      off += csz;
    }
  }
  free(cmds);
  return ok;
}

inline const char* find_subseq(const char* hay, size_t hlen, const char* needle, size_t nlen) {
  if (!nlen) return hay;
  if (!hay || hlen < nlen) return nullptr;
  for (size_t i = 0; i <= hlen - nlen; ++i) {
    if (memcmp(hay + i, needle, nlen) == 0) return hay + i;
  }
  return nullptr;
}

// Extracts an entitlement value from an XML entitlement blob (including its 8-byte header).
// Writes "" and returns false when absent or <false/>; writes the first <string> value (or
// "true" for <true/> / non-string tags) and returns true otherwise.
inline bool extract_xml_entitlement(const uint8_t* ents, uint32_t ents_len, const char* key,
                                    char* out, size_t cap) {
  if (cap) out[0] = '\0';
  if (!ents || ents_len <= 8 || !key || !key[0]) return false;
  const size_t klen = strlen(key);
  if (klen > 240) return false;
  char want[256];
  memcpy(want, "<key>", 5);
  memcpy(want + 5, key, klen);
  memcpy(want + 5 + klen, "</key>", 6);
  const size_t wlen = 5 + klen + 6;
  const char* begin = reinterpret_cast<const char*>(ents + 8);
  const char* end = reinterpret_cast<const char*>(ents) + ents_len;
  const char* p = find_subseq(begin, static_cast<size_t>(end - begin), want, wlen);
  if (!p) return false;
  p += wlen;
  auto skip = [&](const char* tag) {
    while (p < end && (*p == ' ' || *p == '\n' || *p == '\t' || *p == '\r')) ++p;
    const size_t tlen = strlen(tag);
    if (static_cast<size_t>(end - p) < tlen || memcmp(p, tag, tlen) != 0) return false;
    p += tlen;
    return true;
  };
  if (skip("<false/>")) return false;
  skip("<array>");
  if (skip("<string>")) {
    const char* e = find_subseq(p, static_cast<size_t>(end - p), "</string>", 9);
    const size_t len = e ? static_cast<size_t>(e - p) : 0;
    if (cap) {
      const size_t n = len >= cap ? cap - 1 : len;
      if (n) memcpy(out, p, n);
      out[n] = '\0';
    }
  } else if (cap) {
    copy_bounded_cstr(out, cap, reinterpret_cast<const uint8_t*>("true"), 4);
  }
  return true;
}

inline bool is_app_bundle_exe(const char* guest_path) {
  if (!guest_path) return false;
  const char* slash = strrchr(guest_path, '/');
  if (!slash || !slash[1]) return false;
  const size_t dir_len = static_cast<size_t>(slash - guest_path);
  if (dir_len >= 4 && memcmp(slash - 4, ".app", 4) == 0) return true;
  if (dir_len >= 6 && memcmp(slash - 6, ".appex", 6) == 0) return true;
  return false;
}

// Recovers bundle identifier / team ID from XML entitlements when an app or appex binary
// was ad-hoc re-signed (e.g. ldid without -I) with a bare signing ID and empty team ID.
inline void normalize_app_identity(const char* guest_path, ParsedSig* s) {
  if (!s || !guest_path) return;
  if (!s->team[0]) {
    char team[64] = {};
    if (extract_xml_entitlement(s->ents, s->ents_len, "com.apple.developer.team-identifier", team,
                                sizeof team) &&
        team[0] && strcmp(team, "true") != 0) {
      copy_bounded_cstr(s->team, sizeof s->team, reinterpret_cast<const uint8_t*>(team),
                        sizeof team);
    }
  }
  if (is_app_bundle_exe(guest_path) && (!s->ident[0] || strchr(s->ident, '.') == nullptr)) {
    char app_id[256] = {};
    if (extract_xml_entitlement(s->ents, s->ents_len, "application-identifier", app_id,
                                sizeof app_id) &&
        app_id[0] && strcmp(app_id, "true") != 0) {
      const char* dot = strchr(app_id, '.');
      if (dot && dot[1] && strchr(dot + 1, '.') != nullptr) {
        copy_bounded_cstr(s->ident, sizeof s->ident, reinterpret_cast<const uint8_t*>(dot + 1),
                          sizeof app_id - static_cast<size_t>((dot + 1) - app_id));
        if (!s->team[0] && dot > app_id) {
          copy_bounded_cstr(s->team, sizeof s->team, reinterpret_cast<const uint8_t*>(app_id),
                            static_cast<size_t>(dot - app_id));
        }
      }
    }
  }
}

// CS_OPS_STATUS flag bits and CS_OPS_VALIDATION_CATEGORY values (XNU osfmk/kern/cs_blobs.h).
// CS_DYLD_PLATFORM (0x02000000, now CS_NO_UNTRUSTED_HELPERS) stays in kCsBaseFlags because
// iDroid maps the platform /usr/lib/dyld for third-party applications too.
inline constexpr uint32_t kCsBaseFlags =
    0x1u |        // CS_VALID
    0x100u |      // CS_HARD
    0x200u |      // CS_KILL
    0x800u |      // CS_RESTRICT
    0x1000u |     // CS_ENFORCEMENT
    0x2000u |     // CS_REQUIRE_LV
    0x4000u |     // CS_ENTITLEMENTS_VALIDATED
    0x2000000u |  // CS_DYLD_PLATFORM / CS_NO_UNTRUSTED_HELPERS
    0x20000000u;  // CS_SIGNED
inline constexpr uint32_t kCsPlatformBinary = 0x4000000u;  // CS_PLATFORM_BINARY
inline constexpr uint32_t kCsAdhocFlag = 0x2u;

// XNU osfmk/kern/cs_blobs.h CS_VALIDATION_CATEGORY_* ABI values:
//   1 = PLATFORM, 2 = TESTFLIGHT, 3 = DEVELOPMENT, 4 = APP_STORE, 5 = ENTERPRISE.
inline constexpr uint32_t kValidationCategoryPlatform = 1u;
inline constexpr uint32_t kValidationCategoryDevelopment = 3u;
inline constexpr uint32_t kValidationCategoryAppStore = 4u;

// True for immutable OS/firmware locations (excluding /System/Volumes/Data, where user
// apps and data live on macOS).
inline bool is_system_binary_path(const char* guest_path) {
  if (!guest_path || guest_path[0] != '/') return false;
  auto has_dir = [&](const char* dir, size_t len) {
    return strncmp(guest_path, dir, len) == 0 && (guest_path[len] == '/' || guest_path[len] == '\0');
  };
  if (has_dir("/System", 7)) return !has_dir("/System/Volumes/Data", 20);
  if (has_dir("/usr", 4)) return !has_dir("/usr/local", 10);
  return has_dir("/bin", 4) || has_dir("/sbin", 5);
}

// True for OS/firmware binaries and Apple's migrated system apps (which carry no developer
// Team ID). Third-party apps signed with a developer, App Store, or sideload Team ID
// outside immutable system directories are non-platform binaries.
inline bool is_platform_binary(const char* guest_path, const ParsedSig& sig) {
  if (is_system_binary_path(guest_path)) return true;
  return sig.team[0] == '\0';
}

inline uint32_t status_flags_for(const char* guest_path, const ParsedSig& sig) {
  return is_platform_binary(guest_path, sig) ? (kCsBaseFlags | kCsPlatformBinary) : kCsBaseFlags;
}

// Non-ad-hoc third-party binaries carrying a Team ID fall back to App Store (4) as an
// approximation: without CMS certificate verification, a Team ID alone cannot distinguish
// App Store, Developer ID, and Enterprise signatures.
inline uint32_t validation_category_for(const char* guest_path, const ParsedSig& sig) {
  if (is_platform_binary(guest_path, sig)) return kValidationCategoryPlatform;
  if (strcmp(sig.team, "IDROIDAPPS") == 0 || (sig.cd_flags & kCsAdhocFlag) != 0)
    return kValidationCategoryDevelopment;
  return kValidationCategoryAppStore;
}

}  // namespace idroid::trap::codesign_parse
