// SPDX-License-Identifier: GPL-3.0-or-later

// Clean-room cryptographic primitives for AppleKeyStore (kernel/aks.h):
//   - SHA-256 (FIPS 180-4) and HMAC-SHA256 (RFC 2104)
//   - AES-256 (FIPS 197), AES-256 Key Wrap (RFC 3394), and AES-256 KWP (RFC 5649)
//   - ChaCha20-Poly1305 AEAD (RFC 8439)
// Header-only with zero external dependencies so kernel/iokit.cpp and tests/host/akstest.cpp
// compile identically without extra link targets.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace idroid::aks::crypto {

inline void secure_zero(void* p, size_t n) {
  volatile uint8_t* v = static_cast<volatile uint8_t*>(p);
  while (n--) *v++ = 0;
}

inline bool ct_memeq(const uint8_t* a, const uint8_t* b, size_t n) {
  uint8_t diff = 0;
  for (size_t i = 0; i < n; ++i) diff |= static_cast<uint8_t>(a[i] ^ b[i]);
  return diff == 0;
}

inline uint32_t load_be32(const uint8_t* p) {
  return (uint32_t{p[0]} << 24) | (uint32_t{p[1]} << 16) | (uint32_t{p[2]} << 8) | uint32_t{p[3]};
}

inline void store_be32(uint8_t* p, uint32_t v) {
  p[0] = static_cast<uint8_t>(v >> 24);
  p[1] = static_cast<uint8_t>(v >> 16);
  p[2] = static_cast<uint8_t>(v >> 8);
  p[3] = static_cast<uint8_t>(v);
}

inline uint32_t load_le32(const uint8_t* p) {
  return uint32_t{p[0]} | (uint32_t{p[1]} << 8) | (uint32_t{p[2]} << 16) | (uint32_t{p[3]} << 24);
}

inline void store_le32(uint8_t* p, uint32_t v) {
  p[0] = static_cast<uint8_t>(v);
  p[1] = static_cast<uint8_t>(v >> 8);
  p[2] = static_cast<uint8_t>(v >> 16);
  p[3] = static_cast<uint8_t>(v >> 24);
}

inline void store_le64(uint8_t* p, uint64_t v) {
  store_le32(p, static_cast<uint32_t>(v));
  store_le32(p + 4, static_cast<uint32_t>(v >> 32));
}

inline uint32_t rotl32(uint32_t x, unsigned n) { return (x << n) | (x >> (32 - n)); }
inline uint32_t rotr32(uint32_t x, unsigned n) { return (x >> n) | (x << (32 - n)); }

// ---- SHA-256 (FIPS 180-4) & HMAC-SHA256 (RFC 2104) -----------------------------------------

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
  uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                   0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  auto compress = [&](const uint8_t blk[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) w[i] = load_be32(blk + i * 4);
    for (int i = 16; i < 64; ++i) {
      uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
      uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 64; ++i) {
      uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
      uint32_t ch = (e & f) ^ ((~e) & g);
      uint32_t t1 = hh + S1 + ch + kK[i] + w[i];
      uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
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
  for (int i = 0; i < 8; ++i) store_be32(out + i * 4, h[i]);
}

inline void hmac_sha256(const uint8_t* key, size_t key_len, const uint8_t* msg, size_t msg_len,
                        uint8_t out[32]) {
  uint8_t k0[64] = {};
  if (key_len > 64) sha256(key, key_len, k0);
  else if (key_len) memcpy(k0, key, key_len);

  std::vector<uint8_t> inner(64 + msg_len);
  for (size_t i = 0; i < 64; ++i) inner[i] = static_cast<uint8_t>(k0[i] ^ 0x36u);
  if (msg_len) memcpy(inner.data() + 64, msg, msg_len);
  uint8_t ih[32];
  sha256(inner.data(), inner.size(), ih);

  uint8_t outer[64 + 32];
  for (size_t i = 0; i < 64; ++i) outer[i] = static_cast<uint8_t>(k0[i] ^ 0x5cu);
  memcpy(outer + 64, ih, 32);
  sha256(outer, sizeof outer, out);

  secure_zero(k0, sizeof k0);
  secure_zero(ih, sizeof ih);
  secure_zero(outer, sizeof outer);
  secure_zero(inner.data(), inner.size());
}

// ---- AES-256 (FIPS 197) + AES Key Wrap (RFC 3394) & KWP (RFC 5649) -------------------------

namespace detail {

inline constexpr uint8_t kAesSbox[256] = {
    0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76,
    0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59, 0x47, 0xf0, 0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0,
    0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f, 0xf7, 0xcc, 0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15,
    0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07, 0x12, 0x80, 0xe2, 0xeb, 0x27, 0xb2, 0x75,
    0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0, 0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84,
    0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b, 0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf,
    0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c, 0x9f, 0xa8,
    0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5, 0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2,
    0xcd, 0x0c, 0x13, 0xec, 0x5f, 0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73,
    0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88, 0x46, 0xee, 0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb,
    0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c, 0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79,
    0xe7, 0xc8, 0x37, 0x6d, 0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08,
    0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6, 0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a,
    0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e, 0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e,
    0xe1, 0xf8, 0x98, 0x11, 0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf,
    0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68, 0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16,
};

inline constexpr uint8_t kAesInvSbox[256] = {
    0x52, 0x09, 0x6a, 0xd5, 0x30, 0x36, 0xa5, 0x38, 0xbf, 0x40, 0xa3, 0x9e, 0x81, 0xf3, 0xd7, 0xfb,
    0x7c, 0xe3, 0x39, 0x82, 0x9b, 0x2f, 0xff, 0x87, 0x34, 0x8e, 0x43, 0x44, 0xc4, 0xde, 0xe9, 0xcb,
    0x54, 0x7b, 0x94, 0x32, 0xa6, 0xc2, 0x23, 0x3d, 0xee, 0x4c, 0x95, 0x0b, 0x42, 0xfa, 0xc3, 0x4e,
    0x08, 0x2e, 0xa1, 0x66, 0x28, 0xd9, 0x24, 0xb2, 0x76, 0x5b, 0xa2, 0x49, 0x6d, 0x8b, 0xd1, 0x25,
    0x72, 0xf8, 0xf6, 0x64, 0x86, 0x68, 0x98, 0x16, 0xd4, 0xa4, 0x5c, 0xcc, 0x5d, 0x65, 0xb6, 0x92,
    0x6c, 0x70, 0x48, 0x50, 0xfd, 0xed, 0xb9, 0xda, 0x5e, 0x15, 0x46, 0x57, 0xa7, 0x8d, 0x9d, 0x84,
    0x90, 0xd8, 0xab, 0x00, 0x8c, 0xbc, 0xd3, 0x0a, 0xf7, 0xe4, 0x58, 0x05, 0xb8, 0xb3, 0x45, 0x06,
    0xd0, 0x2c, 0x1e, 0x8f, 0xca, 0x3f, 0x0f, 0x02, 0xc1, 0xaf, 0xbd, 0x03, 0x01, 0x13, 0x8a, 0x6b,
    0x3a, 0x91, 0x11, 0x41, 0x4f, 0x67, 0xdc, 0xea, 0x97, 0xf2, 0xcf, 0xce, 0xf0, 0xb4, 0xe6, 0x73,
    0x96, 0xac, 0x74, 0x22, 0xe7, 0xad, 0x35, 0x85, 0xe2, 0xf9, 0x37, 0xe8, 0x1c, 0x75, 0xdf, 0x6e,
    0x47, 0xf1, 0x1a, 0x71, 0x1d, 0x29, 0xc5, 0x89, 0x6f, 0xb7, 0x62, 0x0e, 0xaa, 0x18, 0xbe, 0x1b,
    0xfc, 0x56, 0x3e, 0x4b, 0xc6, 0xd2, 0x79, 0x20, 0x9a, 0xdb, 0xc0, 0xfe, 0x78, 0xcd, 0x5a, 0xf4,
    0x1f, 0xdd, 0xa8, 0x33, 0x88, 0x07, 0xc7, 0x31, 0xb1, 0x12, 0x10, 0x59, 0x27, 0x80, 0xec, 0x5f,
    0x60, 0x51, 0x7f, 0xa9, 0x19, 0xb5, 0x4a, 0x0d, 0x2d, 0xe5, 0x7a, 0x9f, 0x93, 0xc9, 0x9c, 0xef,
    0xa0, 0xe0, 0x3b, 0x4d, 0xae, 0x2a, 0xf5, 0xb0, 0xc8, 0xeb, 0xbb, 0x3c, 0x83, 0x53, 0x99, 0x61,
    0x17, 0x2b, 0x04, 0x7e, 0xba, 0x77, 0xd6, 0x26, 0xe1, 0x69, 0x14, 0x63, 0x55, 0x21, 0x0c, 0x7d,
};

inline uint8_t gf_mul(uint8_t a, uint8_t b) {
  uint8_t p = 0;
  for (int i = 0; i < 8; ++i) {
    if (b & 1u) p ^= a;
    uint8_t hi = a & 0x80u;
    a = static_cast<uint8_t>(a << 1);
    if (hi) a ^= 0x1bu;
    b >>= 1;
  }
  return p;
}

inline void aes256_expand_key(const uint8_t key[32], uint8_t rk[240]) {
  static constexpr uint8_t kRcon[7] = {0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40};
  memcpy(rk, key, 32);
  for (int i = 8; i < 60; ++i) {
    uint8_t t[4];
    memcpy(t, rk + (i - 1) * 4, 4);
    if (i % 8 == 0) {
      uint8_t tmp = t[0];
      t[0] = static_cast<uint8_t>(kAesSbox[t[1]] ^ kRcon[i / 8 - 1]);
      t[1] = kAesSbox[t[2]];
      t[2] = kAesSbox[t[3]];
      t[3] = kAesSbox[tmp];
    } else if (i % 8 == 4) {
      for (int j = 0; j < 4; ++j) t[j] = kAesSbox[t[j]];
    }
    for (int j = 0; j < 4; ++j) rk[i * 4 + j] = static_cast<uint8_t>(rk[(i - 8) * 4 + j] ^ t[j]);
  }
}

inline void aes256_encrypt_block_rk(const uint8_t rk[240], const uint8_t in[16], uint8_t out[16]) {
  uint8_t s[16];
  for (int i = 0; i < 16; ++i) s[i] = static_cast<uint8_t>(in[i] ^ rk[i]);
  for (int r = 1; r <= 14; ++r) {
    // SubBytes + ShiftRows
    uint8_t t[16];
    t[0]  = kAesSbox[s[0]];  t[4]  = kAesSbox[s[4]];  t[8]  = kAesSbox[s[8]];  t[12] = kAesSbox[s[12]];
    t[1]  = kAesSbox[s[5]];  t[5]  = kAesSbox[s[9]];  t[9]  = kAesSbox[s[13]]; t[13] = kAesSbox[s[1]];
    t[2]  = kAesSbox[s[10]]; t[6]  = kAesSbox[s[14]]; t[10] = kAesSbox[s[2]];  t[14] = kAesSbox[s[6]];
    t[3]  = kAesSbox[s[15]]; t[7]  = kAesSbox[s[3]];  t[11] = kAesSbox[s[7]];  t[15] = kAesSbox[s[11]];
    if (r < 14) {
      for (int c = 0; c < 4; ++c) {
        const uint8_t* col = t + c * 4;
        uint8_t* dst = s + c * 4;
        dst[0] = static_cast<uint8_t>(gf_mul(col[0], 2) ^ gf_mul(col[1], 3) ^ col[2] ^ col[3]);
        dst[1] = static_cast<uint8_t>(col[0] ^ gf_mul(col[1], 2) ^ gf_mul(col[2], 3) ^ col[3]);
        dst[2] = static_cast<uint8_t>(col[0] ^ col[1] ^ gf_mul(col[2], 2) ^ gf_mul(col[3], 3));
        dst[3] = static_cast<uint8_t>(gf_mul(col[0], 3) ^ col[1] ^ col[2] ^ gf_mul(col[3], 2));
      }
    } else {
      memcpy(s, t, 16);
    }
    const uint8_t* kr = rk + r * 16;
    for (int i = 0; i < 16; ++i) s[i] ^= kr[i];
  }
  memcpy(out, s, 16);
  secure_zero(s, sizeof s);
}

inline void aes256_decrypt_block_rk(const uint8_t rk[240], const uint8_t in[16], uint8_t out[16]) {
  uint8_t s[16];
  for (int i = 0; i < 16; ++i) s[i] = static_cast<uint8_t>(in[i] ^ rk[14 * 16 + i]);
  for (int r = 13; r >= 0; --r) {
    // InvShiftRows + InvSubBytes
    uint8_t t[16];
    t[0]  = kAesInvSbox[s[0]];  t[4]  = kAesInvSbox[s[4]];  t[8]  = kAesInvSbox[s[8]];  t[12] = kAesInvSbox[s[12]];
    t[1]  = kAesInvSbox[s[13]]; t[5]  = kAesInvSbox[s[1]];  t[9]  = kAesInvSbox[s[5]];  t[13] = kAesInvSbox[s[9]];
    t[2]  = kAesInvSbox[s[10]]; t[6]  = kAesInvSbox[s[14]]; t[10] = kAesInvSbox[s[2]];  t[14] = kAesInvSbox[s[6]];
    t[3]  = kAesInvSbox[s[7]];  t[7]  = kAesInvSbox[s[11]]; t[11] = kAesInvSbox[s[15]]; t[15] = kAesInvSbox[s[3]];
    const uint8_t* kr = rk + r * 16;
    for (int i = 0; i < 16; ++i) t[i] ^= kr[i];
    if (r > 0) {
      for (int c = 0; c < 4; ++c) {
        const uint8_t* col = t + c * 4;
        uint8_t* dst = s + c * 4;
        dst[0] = static_cast<uint8_t>(gf_mul(col[0], 14) ^ gf_mul(col[1], 11) ^ gf_mul(col[2], 13) ^ gf_mul(col[3], 9));
        dst[1] = static_cast<uint8_t>(gf_mul(col[0], 9) ^ gf_mul(col[1], 14) ^ gf_mul(col[2], 11) ^ gf_mul(col[3], 13));
        dst[2] = static_cast<uint8_t>(gf_mul(col[0], 13) ^ gf_mul(col[1], 9) ^ gf_mul(col[2], 14) ^ gf_mul(col[3], 11));
        dst[3] = static_cast<uint8_t>(gf_mul(col[0], 11) ^ gf_mul(col[1], 13) ^ gf_mul(col[2], 9) ^ gf_mul(col[3], 14));
      }
    } else {
      memcpy(s, t, 16);
    }
  }
  memcpy(out, s, 16);
  secure_zero(s, sizeof s);
}

inline void aes256_kw_core_wrap(const uint8_t rk[240], const uint8_t iv[8],
                                const uint8_t* blocks, size_t n_blocks,
                                std::vector<uint8_t>& out) {
  out.resize((n_blocks + 1) * 8);
  memcpy(out.data(), iv, 8);
  memcpy(out.data() + 8, blocks, n_blocks * 8);
  uint8_t a[8];
  memcpy(a, iv, 8);
  uint8_t b[16];
  for (size_t j = 0; j < 6; ++j) {
    for (size_t i = 1; i <= n_blocks; ++i) {
      memcpy(b, a, 8);
      memcpy(b + 8, out.data() + i * 8, 8);
      aes256_encrypt_block_rk(rk, b, b);
      uint64_t t = static_cast<uint64_t>(n_blocks * j + i);
      for (int k = 0; k < 8; ++k) a[7 - k] = static_cast<uint8_t>(b[7 - k] ^ ((t >> (k * 8)) & 0xffu));
      memcpy(out.data() + i * 8, b + 8, 8);
    }
  }
  memcpy(out.data(), a, 8);
  secure_zero(a, sizeof a);
  secure_zero(b, sizeof b);
}

inline void aes256_kw_core_unwrap(const uint8_t rk[240], const uint8_t* wrapped, size_t n_blocks,
                                  uint8_t iv_out[8], std::vector<uint8_t>& plain_blocks) {
  plain_blocks.assign(wrapped + 8, wrapped + (n_blocks + 1) * 8);
  uint8_t a[8];
  memcpy(a, wrapped, 8);
  uint8_t b[16];
  for (int j = 5; j >= 0; --j) {
    for (size_t i = n_blocks; i >= 1; --i) {
      uint64_t t = static_cast<uint64_t>(n_blocks * static_cast<size_t>(j) + i);
      for (int k = 0; k < 8; ++k) b[7 - k] = static_cast<uint8_t>(a[7 - k] ^ ((t >> (k * 8)) & 0xffu));
      memcpy(b + 8, plain_blocks.data() + (i - 1) * 8, 8);
      aes256_decrypt_block_rk(rk, b, b);
      memcpy(a, b, 8);
      memcpy(plain_blocks.data() + (i - 1) * 8, b + 8, 8);
    }
  }
  memcpy(iv_out, a, 8);
  secure_zero(a, sizeof a);
  secure_zero(b, sizeof b);
}

}  // namespace detail

// RFC 3394 AES-256 Key Wrap: input must be a multiple of 8 bytes and >= 16 bytes; output is len + 8.
inline bool aes256_kw_wrap(const uint8_t kek[32], const uint8_t* in, size_t in_len,
                           std::vector<uint8_t>& out) {
  if (!in || in_len < 16 || (in_len % 8) != 0) return false;
  static constexpr uint8_t kIv[8] = {0xa6, 0xa6, 0xa6, 0xa6, 0xa6, 0xa6, 0xa6, 0xa6};
  uint8_t rk[240];
  detail::aes256_expand_key(kek, rk);
  detail::aes256_kw_core_wrap(rk, kIv, in, in_len / 8, out);
  secure_zero(rk, sizeof rk);
  return true;
}

inline bool aes256_kw_unwrap(const uint8_t kek[32], const uint8_t* in, size_t in_len,
                             std::vector<uint8_t>& out) {
  if (!in || in_len < 24 || (in_len % 8) != 0) return false;
  static constexpr uint8_t kIv[8] = {0xa6, 0xa6, 0xa6, 0xa6, 0xa6, 0xa6, 0xa6, 0xa6};
  uint8_t rk[240];
  detail::aes256_expand_key(kek, rk);
  uint8_t got_iv[8];
  std::vector<uint8_t> tmp;
  detail::aes256_kw_core_unwrap(rk, in, in_len / 8 - 1, got_iv, tmp);
  secure_zero(rk, sizeof rk);
  const bool ok = ct_memeq(got_iv, kIv, 8);
  secure_zero(got_iv, sizeof got_iv);
  if (!ok) {
    secure_zero(tmp.data(), tmp.size());
    return false;
  }
  out = std::move(tmp);
  return true;
}

// RFC 5649 AES-256 Key Wrap with Padding: supports arbitrary non-empty input length.
inline bool aes256_kwp_wrap(const uint8_t kek[32], const uint8_t* in, size_t in_len,
                            std::vector<uint8_t>& out) {
  if (!in || in_len == 0 || in_len > 0xffffffffu) return false;
  uint8_t aiv[8] = {0xa6, 0x59, 0x59, 0xa6, 0, 0, 0, 0};
  store_be32(aiv + 4, static_cast<uint32_t>(in_len));
  uint8_t rk[240];
  detail::aes256_expand_key(kek, rk);
  const size_t padded_len = (in_len + 7u) & ~size_t{7};
  std::vector<uint8_t> padded(padded_len, 0);
  memcpy(padded.data(), in, in_len);
  if (padded_len == 8) {
    uint8_t blk[16];
    memcpy(blk, aiv, 8);
    memcpy(blk + 8, padded.data(), 8);
    out.resize(16);
    detail::aes256_encrypt_block_rk(rk, blk, out.data());
    secure_zero(blk, sizeof blk);
  } else {
    detail::aes256_kw_core_wrap(rk, aiv, padded.data(), padded_len / 8, out);
  }
  secure_zero(padded.data(), padded.size());
  secure_zero(rk, sizeof rk);
  return true;
}

inline bool aes256_kwp_unwrap(const uint8_t kek[32], const uint8_t* in, size_t in_len,
                              std::vector<uint8_t>& out) {
  if (!in || in_len < 16 || (in_len % 8) != 0) return false;
  static constexpr uint8_t kAivPrefix[4] = {0xa6, 0x59, 0x59, 0xa6};
  uint8_t rk[240];
  detail::aes256_expand_key(kek, rk);
  uint8_t aiv[8];
  std::vector<uint8_t> tmp;
  if (in_len == 16) {
    uint8_t blk[16];
    detail::aes256_decrypt_block_rk(rk, in, blk);
    memcpy(aiv, blk, 8);
    tmp.assign(blk + 8, blk + 16);
    secure_zero(blk, sizeof blk);
  } else {
    detail::aes256_kw_core_unwrap(rk, in, in_len / 8 - 1, aiv, tmp);
  }
  secure_zero(rk, sizeof rk);
  const uint32_t mli = load_be32(aiv + 4);
  const size_t n = tmp.size() / 8;
  bool ok = ct_memeq(aiv, kAivPrefix, 4) && mli > 0 && mli <= tmp.size() &&
            (n == 1 ? mli <= 8 : (mli > 8 * (n - 1) && mli <= 8 * n));
  if (ok) {
    uint8_t pad_nz = 0;
    for (size_t i = mli; i < tmp.size(); ++i) pad_nz |= tmp[i];
    if (pad_nz != 0) ok = false;
  }
  secure_zero(aiv, sizeof aiv);
  if (!ok) {
    secure_zero(tmp.data(), tmp.size());
    return false;
  }
  tmp.resize(mli);
  out = std::move(tmp);
  return true;
}

// ---- ChaCha20-Poly1305 AEAD (RFC 8439) -----------------------------------------------------

namespace detail {

inline void chacha20_quarter_round(uint32_t& a, uint32_t& b, uint32_t& c, uint32_t& d) {
  a += b; d ^= a; d = rotl32(d, 16);
  c += d; b ^= c; b = rotl32(b, 12);
  a += b; d ^= a; d = rotl32(d, 8);
  c += d; b ^= c; b = rotl32(b, 7);
}

inline void chacha20_block(const uint8_t key[32], uint32_t counter, const uint8_t nonce[12],
                           uint8_t out[64]) {
  uint32_t st[16] = {
      0x61707865u, 0x3320646eu, 0x79622d32u, 0x6b206574u,
      load_le32(key + 0),  load_le32(key + 4),  load_le32(key + 8),  load_le32(key + 12),
      load_le32(key + 16), load_le32(key + 20), load_le32(key + 24), load_le32(key + 28),
      counter, load_le32(nonce + 0), load_le32(nonce + 4), load_le32(nonce + 8),
  };
  uint32_t w[16];
  memcpy(w, st, sizeof st);
  for (int i = 0; i < 10; ++i) {
    chacha20_quarter_round(w[0], w[4], w[8],  w[12]);
    chacha20_quarter_round(w[1], w[5], w[9],  w[13]);
    chacha20_quarter_round(w[2], w[6], w[10], w[14]);
    chacha20_quarter_round(w[3], w[7], w[11], w[15]);
    chacha20_quarter_round(w[0], w[5], w[10], w[15]);
    chacha20_quarter_round(w[1], w[6], w[11], w[12]);
    chacha20_quarter_round(w[2], w[7], w[8],  w[13]);
    chacha20_quarter_round(w[3], w[4], w[9],  w[14]);
  }
  for (int i = 0; i < 16; ++i) store_le32(out + i * 4, w[i] + st[i]);
  secure_zero(w, sizeof w);
  secure_zero(st, sizeof st);
}

inline void chacha20_xor(const uint8_t key[32], uint32_t counter, const uint8_t nonce[12],
                         const uint8_t* in, uint8_t* out, size_t len) {
  uint8_t ks[64];
  size_t off = 0;
  while (off < len) {
    chacha20_block(key, counter++, nonce, ks);
    size_t n = (len - off < 64) ? (len - off) : 64;
    for (size_t i = 0; i < n; ++i) out[off + i] = static_cast<uint8_t>(in[off + i] ^ ks[i]);
    off += n;
  }
  secure_zero(ks, sizeof ks);
}

// Poly1305 (RFC 8439 Section 2.5) using 26-bit limbs (portable, no 128-bit overflow).
struct Poly1305 {
  uint32_t r[5]{};
  uint32_t h[5]{};
  uint32_t pad[4]{};
  uint8_t buf[16]{};
  size_t leftover = 0;

  void init(const uint8_t key[32]) {
    uint32_t t0 = load_le32(key + 0);
    uint32_t t1 = load_le32(key + 4);
    uint32_t t2 = load_le32(key + 8);
    uint32_t t3 = load_le32(key + 12);
    r[0] = (t0) & 0x03ffffffu;
    r[1] = ((t0 >> 26) | (t1 << 6)) & 0x03ffff03u;
    r[2] = ((t1 >> 20) | (t2 << 12)) & 0x03ffc0ffu;
    r[3] = ((t2 >> 14) | (t3 << 18)) & 0x03f03fffu;
    r[4] = (t3 >> 8) & 0x000fffffu;
    for (int i = 0; i < 5; ++i) h[i] = 0;
    for (int i = 0; i < 4; ++i) pad[i] = load_le32(key + 16 + i * 4);
    leftover = 0;
  }

  void block(const uint8_t m[16], bool final_partial) {
    const uint32_t hibit = final_partial ? 0u : (1u << 24);
    uint32_t t0 = load_le32(m + 0);
    uint32_t t1 = load_le32(m + 4);
    uint32_t t2 = load_le32(m + 8);
    uint32_t t3 = load_le32(m + 12);

    uint32_t h0 = h[0] + (t0 & 0x03ffffffu);
    uint32_t h1 = h[1] + (((t0 >> 26) | (t1 << 6)) & 0x03ffffffu);
    uint32_t h2 = h[2] + (((t1 >> 20) | (t2 << 12)) & 0x03ffffffu);
    uint32_t h3 = h[3] + (((t2 >> 14) | (t3 << 18)) & 0x03ffffffu);
    uint32_t h4 = h[4] + ((t3 >> 8) | hibit);

    uint32_t r0 = r[0], r1 = r[1], r2 = r[2], r3 = r[3], r4 = r[4];
    uint32_t s1 = r1 * 5, s2 = r2 * 5, s3 = r3 * 5, s4 = r4 * 5;

    uint64_t d0 = uint64_t{h0} * r0 + uint64_t{h1} * s4 + uint64_t{h2} * s3 + uint64_t{h3} * s2 + uint64_t{h4} * s1;
    uint64_t d1 = uint64_t{h0} * r1 + uint64_t{h1} * r0 + uint64_t{h2} * s4 + uint64_t{h3} * s3 + uint64_t{h4} * s2;
    uint64_t d2 = uint64_t{h0} * r2 + uint64_t{h1} * r1 + uint64_t{h2} * r0 + uint64_t{h3} * s4 + uint64_t{h4} * s3;
    uint64_t d3 = uint64_t{h0} * r3 + uint64_t{h1} * r2 + uint64_t{h2} * r1 + uint64_t{h3} * r0 + uint64_t{h4} * s4;
    uint64_t d4 = uint64_t{h0} * r4 + uint64_t{h1} * r3 + uint64_t{h2} * r2 + uint64_t{h3} * r1 + uint64_t{h4} * r0;

    uint32_t c;
    c = static_cast<uint32_t>(d0 >> 26); h0 = static_cast<uint32_t>(d0) & 0x03ffffffu; d1 += c;
    c = static_cast<uint32_t>(d1 >> 26); h1 = static_cast<uint32_t>(d1) & 0x03ffffffu; d2 += c;
    c = static_cast<uint32_t>(d2 >> 26); h2 = static_cast<uint32_t>(d2) & 0x03ffffffu; d3 += c;
    c = static_cast<uint32_t>(d3 >> 26); h3 = static_cast<uint32_t>(d3) & 0x03ffffffu; d4 += c;
    c = static_cast<uint32_t>(d4 >> 26); h4 = static_cast<uint32_t>(d4) & 0x03ffffffu;
    h0 += c * 5;
    c = h0 >> 26; h0 &= 0x03ffffffu; h1 += c;

    h[0] = h0; h[1] = h1; h[2] = h2; h[3] = h3; h[4] = h4;
  }

  void update(const uint8_t* data, size_t len) {
    if (!len) return;
    if (leftover) {
      size_t want = 16 - leftover;
      if (want > len) want = len;
      memcpy(buf + leftover, data, want);
      leftover += want;
      data += want;
      len -= want;
      if (leftover == 16) {
        block(buf, false);
        leftover = 0;
      }
    }
    while (len >= 16) {
      block(data, false);
      data += 16;
      len -= 16;
    }
    if (len) {
      memcpy(buf, data, len);
      leftover = len;
    }
  }

  void pad16(size_t n) {
    static constexpr uint8_t kZeros[16] = {};
    size_t rem = n & 15u;
    if (rem) update(kZeros, 16 - rem);
  }

  void finish(uint8_t tag[16]) {
    if (leftover) {
      buf[leftover] = 1;
      for (size_t i = leftover + 1; i < 16; ++i) buf[i] = 0;
      block(buf, true);
      leftover = 0;
    }
    uint32_t h0 = h[0], h1 = h[1], h2 = h[2], h3 = h[3], h4 = h[4];
    uint32_t c;
    c = h1 >> 26; h1 &= 0x03ffffffu; h2 += c;
    c = h2 >> 26; h2 &= 0x03ffffffu; h3 += c;
    c = h3 >> 26; h3 &= 0x03ffffffu; h4 += c;
    c = h4 >> 26; h4 &= 0x03ffffffu; h0 += c * 5;
    c = h0 >> 26; h0 &= 0x03ffffffu; h1 += c;

    // Compute h - p = h + 5 - 2^130
    uint32_t g0 = h0 + 5; c = g0 >> 26; g0 &= 0x03ffffffu;
    uint32_t g1 = h1 + c; c = g1 >> 26; g1 &= 0x03ffffffu;
    uint32_t g2 = h2 + c; c = g2 >> 26; g2 &= 0x03ffffffu;
    uint32_t g3 = h3 + c; c = g3 >> 26; g3 &= 0x03ffffffu;
    uint32_t g4 = h4 + c - (1u << 26);

    uint32_t mask = (g4 >> 31) - 1u;  // 0xffffffff if h >= p else 0
    g0 &= mask; g1 &= mask; g2 &= mask; g3 &= mask; g4 &= mask;
    mask = ~mask;
    h0 = (h0 & mask) | g0;
    h1 = (h1 & mask) | g1;
    h2 = (h2 & mask) | g2;
    h3 = (h3 & mask) | g3;
    h4 = (h4 & mask) | g4;

    uint32_t f0 = (h0) | (h1 << 26);
    uint32_t f1 = (h1 >> 6) | (h2 << 20);
    uint32_t f2 = (h2 >> 12) | (h3 << 14);
    uint32_t f3 = (h3 >> 18) | (h4 << 8);

    uint64_t acc;
    acc = uint64_t{f0} + pad[0]; f0 = static_cast<uint32_t>(acc);
    acc = uint64_t{f1} + pad[1] + (acc >> 32); f1 = static_cast<uint32_t>(acc);
    acc = uint64_t{f2} + pad[2] + (acc >> 32); f2 = static_cast<uint32_t>(acc);
    acc = uint64_t{f3} + pad[3] + (acc >> 32); f3 = static_cast<uint32_t>(acc);

    store_le32(tag + 0, f0);
    store_le32(tag + 4, f1);
    store_le32(tag + 8, f2);
    store_le32(tag + 12, f3);
    secure_zero(this, sizeof(*this));
  }
};

inline void poly1305_aead_tag(const uint8_t key[32], const uint8_t nonce[12],
                              const uint8_t* aad, size_t aad_len,
                              const uint8_t* cipher, size_t cipher_len,
                              uint8_t tag[16]) {
  uint8_t otk[64];
  chacha20_block(key, 0, nonce, otk);
  Poly1305 p;
  p.init(otk);
  secure_zero(otk, sizeof otk);
  p.update(aad, aad_len);
  p.pad16(aad_len);
  p.update(cipher, cipher_len);
  p.pad16(cipher_len);
  uint8_t lens[16];
  store_le64(lens, aad_len);
  store_le64(lens + 8, cipher_len);
  p.update(lens, sizeof lens);
  p.finish(tag);
}

}  // namespace detail

inline void chacha20_poly1305_seal(const uint8_t key[32], const uint8_t nonce[12],
                                   const uint8_t* aad, size_t aad_len,
                                   const uint8_t* plain, size_t plain_len,
                                   uint8_t* cipher_out, uint8_t tag_out[16]) {
  if (plain_len) detail::chacha20_xor(key, 1, nonce, plain, cipher_out, plain_len);
  detail::poly1305_aead_tag(key, nonce, aad, aad_len, cipher_out, plain_len, tag_out);
}

inline bool chacha20_poly1305_open(const uint8_t key[32], const uint8_t nonce[12],
                                   const uint8_t* aad, size_t aad_len,
                                   const uint8_t* cipher, size_t cipher_len,
                                   const uint8_t tag[16], uint8_t* plain_out) {
  uint8_t expected[16];
  detail::poly1305_aead_tag(key, nonce, aad, aad_len, cipher, cipher_len, expected);
  const bool ok = ct_memeq(expected, tag, 16);
  secure_zero(expected, sizeof expected);
  if (!ok) return false;
  if (cipher_len) detail::chacha20_xor(key, 1, nonce, cipher, plain_out, cipher_len);
  return true;
}

}  // namespace idroid::aks::crypto
