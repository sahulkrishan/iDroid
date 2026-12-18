// SPDX-License-Identifier: GPL-3.0-or-later

// AppleKeyStore reference-key (selector 43 / 0x2b) stand-in for a device with no passcode
// set. Handles DER-encoded ref-key operations (create, encrypt, decrypt, wrap, unwrap,
// create-and-encrypt, create-and-wrap, delete) while refusing passcode/biometry/user-presence
// ACL constraints and passcode-only protection classes.
//
// Interface provenance: selector 43 ("o"/"bc"/"kt"/"kv"/"id"/"rk"/"ed"/"d" DER layout and
// 32 KiB OOL replies) follows observed iOS 27.2.1 (24B156) libaks / securityd IOKit calls;
// AKS error codes, key classes, ACL operation keys, and 0x01 boolean encoding follow Apple's
// open-source Security (SecKeybagSupport.c, SecDbKeychainItemV7.m, SecAccessControl.m,
// der_boolean.c).
//
// Separated from kernel/iokit.cpp so the DER codec and policy rules can be unit-tested
// standalone (tests/host/akstest.cpp).
#pragma once
#include <fcntl.h>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "aks_crypto.h"

namespace idroid::aks {

// AppleKeyStore / IOKit return codes (verified against securityd's error mapping).
constexpr int32_t kReturnSuccess = 0;
constexpr int32_t kReturnError = static_cast<int32_t>(0xe00002bc);
constexpr int32_t kReturnBadArgument = static_cast<int32_t>(0xe00002c2);
constexpr int32_t kReturnUnsupported = static_cast<int32_t>(0xe00002c7);
constexpr int32_t kReturnNotFound = static_cast<int32_t>(0xe00002f0);
constexpr int32_t kReturnPolicyError = static_cast<int32_t>(0xe007c008);
constexpr int32_t kReturnPolicyInvalid = static_cast<int32_t>(0xe007c009);
constexpr int32_t kReturnDecodeError = static_cast<int32_t>(0xe007c013);

// Protection class WhenPasscodeSetThisDeviceOnly (key_class_akpu): unavailable without a passcode.
constexpr uint32_t kKeyClassAkpu = 12;

// Only symmetric ref-keys (key_type_sym = 0) are modeled; asymmetric/EC/attestation key types
// require SEP hardware and public-key generation, so they return kReturnUnsupported.
constexpr int64_t kKeyTypeSym = 0;

// Internal envelope markers for software ref-keys and their ciphertexts (there is no SEP).
constexpr uint32_t kWrappedKeyMagicLegacy = 0x574b4449u;  // 'IDKW': legacy plaintext wrap (sel 10/11)
constexpr uint32_t kRefKeyMagic = 0x4b524449u;            // 'IDRK': ref-key id marker
constexpr uint32_t kRefCipherMagicLegacy = 0x43524449u;   // 'IDRC': legacy plaintext ref-key cipher
constexpr uint32_t kRefCipherMagic = 0x32524449u;         // 'IDR2': ChaCha20-Poly1305 AEAD ref-key cipher
constexpr size_t kMasterKeySize = 32;
constexpr size_t kRefKeyIdSize = 16;
constexpr size_t kRefKeyIdFieldSize = 4 + kRefKeyIdSize;
constexpr size_t kLegacyCipherHeaderSize = 4 + 4 + kRefKeyIdSize;
constexpr size_t kRefNonceSize = 12;
constexpr size_t kRefTagSize = 16;
constexpr size_t kCipherHeaderSize = 4 + 4 + kRefKeyIdSize + kRefNonceSize;
constexpr size_t kCipherOverhead = kCipherHeaderSize + kRefTagSize;

// Process-wide persistent per-installation AKS master key, loaded once before the first fork
// from <root_parent>/aks.key (mode 0600, outside the guest rootfs).
inline uint8_t g_master_key[kMasterKeySize]{};
inline bool g_master_key_ready = false;

using RandomFn = bool (*)(uint8_t* dst, size_t len);

inline bool default_random(uint8_t* dst, size_t len) {
  size_t done = 0;
  while (done < len) {
    const ssize_t n = getrandom(dst + done, len - done, 0);
    if (n < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (n == 0) return false;
    done += static_cast<size_t>(n);
  }
  return true;
}

inline bool is_nonzero_key(const uint8_t key[kMasterKeySize]) {
  uint8_t acc = 0;
  for (size_t i = 0; i < kMasterKeySize; ++i) acc |= key[i];
  return acc != 0;
}

inline bool master_key_ready() { return g_master_key_ready; }

inline void set_master_key_for_test(const uint8_t key[kMasterKeySize]) {
  memcpy(g_master_key, key, kMasterKeySize);
  g_master_key_ready = is_nonzero_key(g_master_key);
}

inline void reset_master_key_for_test() {
  crypto::secure_zero(g_master_key, sizeof g_master_key);
  g_master_key_ready = false;
}

namespace key_store {

enum class LoadResult { kOk, kNotFound, kMalformed, kIoError };

inline std::string parent_dir_of(const char* path) {
  if (!path || !*path) return {};
  char resolved[PATH_MAX];
  std::string d = (realpath(path, resolved) != nullptr) ? std::string(resolved) : std::string(path);
  while (d.size() > 1 && d.back() == '/') d.pop_back();
  const size_t slash = d.find_last_of('/');
  if (slash == std::string::npos) return ".";
  if (slash == 0) return "/";
  d.resize(slash);
  return d;
}

inline LoadResult read_key_file(const std::string& path, uint8_t out[kMasterKeySize]) {
  int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return errno == ENOENT ? LoadResult::kNotFound : LoadResult::kIoError;
  uint8_t buf[kMasterKeySize + 1];
  size_t total = 0;
  for (;;) {
    const ssize_t n = read(fd, buf + total, sizeof buf - total);
    if (n > 0) {
      total += static_cast<size_t>(n);
      if (total > kMasterKeySize) {
        close(fd);
        crypto::secure_zero(buf, sizeof buf);
        return LoadResult::kMalformed;
      }
      continue;
    }
    if (n == 0) break;
    if (errno == EINTR) continue;
    int err = errno;
    close(fd);
    crypto::secure_zero(buf, sizeof buf);
    errno = err;
    return LoadResult::kIoError;
  }
  close(fd);
  if (total != kMasterKeySize || !is_nonzero_key(buf)) {
    crypto::secure_zero(buf, sizeof buf);
    return LoadResult::kMalformed;
  }
  memcpy(out, buf, kMasterKeySize);
  crypto::secure_zero(buf, sizeof buf);
  return LoadResult::kOk;
}

using DirSyncFn = bool (*)(const std::string& dir);

inline bool fsync_dir(const std::string& dir) {
  int dfd = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (dfd < 0) return false;
  int rc = fsync(dfd);
  int err = rc == 0 ? 0 : errno;
  if (close(dfd) != 0 && rc == 0) {
    rc = -1;
    err = errno;
  }
  if (rc != 0) errno = err;
  return rc == 0;
}

inline bool write_key_atomic(const std::string& dst, const uint8_t key[kMasterKeySize],
                             DirSyncFn sync_dir = fsync_dir) {
  std::string tmpl = dst + ".tmp.XXXXXX";
  std::vector<char> tmp(tmpl.begin(), tmpl.end());
  tmp.push_back('\0');
  int fd = mkstemp(tmp.data());
  if (fd < 0) return false;
  (void)fchmod(fd, 0600);
  size_t off = 0;
  while (off < kMasterKeySize) {
    const ssize_t w = write(fd, key + off, kMasterKeySize - off);
    if (w < 0) {
      if (errno == EINTR) continue;
      int err = errno;
      close(fd);
      unlink(tmp.data());
      errno = err;
      return false;
    }
    off += static_cast<size_t>(w);
  }
  const bool synced = (fsync(fd) == 0);
  const int sync_err = synced ? 0 : errno;
  const bool closed = (close(fd) == 0);
  const int close_err = closed ? 0 : errno;
  if (!synced || !closed) {
    unlink(tmp.data());
    errno = !synced ? sync_err : close_err;
    return false;
  }
  if (rename(tmp.data(), dst.c_str()) != 0) {
    int err = errno;
    unlink(tmp.data());
    errno = err;
    return false;
  }
  // Sync the containing directory so the rename is durable before any Keychain entry is
  // sealed with this key.
  const std::string dir = parent_dir_of(dst.c_str());
  if (dir.empty() || !sync_dir(dir)) return false;
  return true;
}

inline int acquire_lock(const std::string& lock_path) {
  int fd = open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
  if (fd < 0) return -1;
  (void)fchmod(fd, 0600);
  while (flock(fd, LOCK_EX) != 0) {
    if (errno == EINTR) continue;
    int err = errno;
    close(fd);
    errno = err;
    return -1;
  }
  return fd;
}

inline void release_lock(int fd) {
  if (fd < 0) return;
  (void)flock(fd, LOCK_UN);
  close(fd);
}

inline bool ensure_key_in_dir(const std::string& dir, uint8_t out[kMasterKeySize], RandomFn rng,
                              bool* created, DirSyncFn sync_dir = fsync_dir) {
  if (created) *created = false;
  if (dir.empty() || dir == "/") return false;
  const std::string key_path = dir + "/aks.key";
  const std::string lock_path = dir + "/.aks.key.lock";

  LoadResult st = read_key_file(key_path, out);
  if (st == LoadResult::kOk) {
    // Establish directory-entry durability before enabling sealing so a concurrent or
    // subsequent initializer cannot reuse a newly renamed key whose directory sync failed.
    if (!sync_dir(dir)) {
      const int err = errno;
      crypto::secure_zero(out, kMasterKeySize);
      errno = err;
      return false;
    }
    return true;
  }
  if (st != LoadResult::kNotFound) {
    if (st == LoadResult::kMalformed) errno = EINVAL;
    return false;
  }

  int lock_fd = acquire_lock(lock_path);
  if (lock_fd < 0) return false;

  // Re-check under the lock so concurrent first initializers converge on one winning key.
  // Only generate a new key when the file is absent (kNotFound); preserve malformed or
  // unreadable key files untouched so a recoverable installation key is never destroyed.
  st = read_key_file(key_path, out);
  if (st == LoadResult::kOk) {
    if (!sync_dir(dir)) {
      const int err = errno;
      release_lock(lock_fd);
      crypto::secure_zero(out, kMasterKeySize);
      errno = err;
      return false;
    }
    release_lock(lock_fd);
    return true;
  }
  if (st != LoadResult::kNotFound) {
    const int err = (st == LoadResult::kMalformed) ? EINVAL : errno;
    release_lock(lock_fd);
    errno = err;
    return false;
  }

  uint8_t fresh[kMasterKeySize];
  for (int tries = 0; tries < 4; ++tries) {
    if (!rng(fresh, sizeof fresh)) {
      const int err = errno;
      release_lock(lock_fd);
      crypto::secure_zero(fresh, sizeof fresh);
      errno = err;
      return false;
    }
    if (is_nonzero_key(fresh)) break;
  }
  if (!is_nonzero_key(fresh) || !write_key_atomic(key_path, fresh, sync_dir)) {
    const int err = errno;
    release_lock(lock_fd);
    crypto::secure_zero(fresh, sizeof fresh);
    errno = err;
    return false;
  }
  release_lock(lock_fd);
  memcpy(out, fresh, sizeof fresh);
  crypto::secure_zero(fresh, sizeof fresh);
  if (created) *created = true;
  return true;
}

}  // namespace key_store

// Loads or creates the 256-bit installation AKS master key outside the guest rootfs at
// <root_parent>/aks.key (mode 0600). In --scratch mode, reuses an existing <root_parent>/aks.key
// read-only if present and otherwise persists inside <scratch>/aks.key so standalone runs never
// mutate a live installation's home directory. On read/write errors, preserves any existing file
// and leaves master_key_ready() == false rather than sealing with an unpersisted ephemeral key.
inline bool init_master_key(const char* root, const char* scratch = nullptr,
                            RandomFn rng = default_random, bool* created = nullptr,
                            key_store::DirSyncFn sync_dir = key_store::fsync_dir) {
  if (created) *created = false;
  reset_master_key_for_test();
  const std::string home = key_store::parent_dir_of(root);
  if (scratch && *scratch) {
    if (!home.empty() && home != "/") {
      uint8_t existing[kMasterKeySize];
      const auto st = key_store::read_key_file(home + "/aks.key", existing);
      if (st == key_store::LoadResult::kOk) {
        if (!sync_dir(home)) {
          const int err = errno;
          crypto::secure_zero(existing, sizeof existing);
          errno = err;
          return false;
        }
        memcpy(g_master_key, existing, kMasterKeySize);
        crypto::secure_zero(existing, sizeof existing);
        g_master_key_ready = true;
        return true;
      }
      if (st != key_store::LoadResult::kNotFound) {
        if (st == key_store::LoadResult::kMalformed) errno = EINVAL;
        return false;
      }
    }
    uint8_t scratch_key[kMasterKeySize];
    if (key_store::ensure_key_in_dir(scratch, scratch_key, rng, created, sync_dir)) {
      memcpy(g_master_key, scratch_key, kMasterKeySize);
      crypto::secure_zero(scratch_key, sizeof scratch_key);
      g_master_key_ready = true;
      return true;
    }
    return false;
  }
  uint8_t key[kMasterKeySize];
  if (!key_store::ensure_key_in_dir(home, key, rng, created, sync_dir)) return false;
  memcpy(g_master_key, key, kMasterKeySize);
  crypto::secure_zero(key, sizeof key);
  g_master_key_ready = true;
  return true;
}

inline const uint8_t* active_master_key(const uint8_t* explicit_key) {
  if (explicit_key) return is_nonzero_key(explicit_key) ? explicit_key : nullptr;
  return g_master_key_ready ? g_master_key : nullptr;
}

// ---- minimal canonical ASN.1 DER reader & writer -------------------------------------------

struct DerView {
  const uint8_t* data = nullptr;
  size_t len = 0;
};

constexpr uint8_t kTagBool = 0x01;
constexpr uint8_t kTagInt = 0x02;
constexpr uint8_t kTagOctet = 0x04;
constexpr uint8_t kTagUtf8 = 0x0c;
constexpr uint8_t kTagSeq = 0x30;
constexpr uint8_t kTagSet = 0x31;

inline bool read_tlv(DerView in, uint8_t& tag, DerView& val, size_t& elem_len) {
  if (!in.data || in.len < 2) return false;
  tag = in.data[0];
  size_t off = 2;
  size_t body = in.data[1];
  if (body & 0x80) {
    const size_t n = body & 0x7f;
    if (n == 0 || n > 4 || in.len < 2 + n) return false;
    if (in.data[2] == 0) return false;  // reject non-minimal length
    body = 0;
    for (size_t i = 0; i < n; ++i) body = (body << 8) | in.data[2 + i];
    if (body < 0x80) return false;  // must use short form
    off = 2 + n;
  }
  if (body > in.len - off) return false;
  val = {in.data + off, body};
  elem_len = off + body;
  return true;
}

inline bool read_exact_tlv(DerView in, uint8_t expected_tag, DerView& val) {
  uint8_t tag = 0;
  size_t elem_len = 0;
  return read_tlv(in, tag, val, elem_len) && tag == expected_tag && elem_len == in.len;
}

inline bool read_bool(DerView in, bool& out) {
  DerView val;
  if (!read_exact_tlv(in, kTagBool, val) || val.len != 1) return false;
  if (val.data[0] == 0x00) { out = false; return true; }
  // Security's der_encode_boolean writes 0x01 for true; canonical DER writes 0xff.
  if (val.data[0] == 0xff || val.data[0] == 0x01) { out = true; return true; }
  return false;
}

inline bool read_int(DerView in, int64_t& out) {
  DerView val;
  if (!read_exact_tlv(in, kTagInt, val) || val.len == 0 || val.len > 8) return false;
  if (val.len > 1) {
    const bool redundant_zero = val.data[0] == 0x00 && (val.data[1] & 0x80) == 0;
    const bool redundant_ones = val.data[0] == 0xff && (val.data[1] & 0x80) != 0;
    if (redundant_zero || redundant_ones) return false;
  }
  uint64_t acc = (val.data[0] & 0x80) ? ~uint64_t{0} : 0;
  for (size_t i = 0; i < val.len; ++i) acc = (acc << 8) | val.data[i];
  out = static_cast<int64_t>(acc);
  return true;
}

inline bool str_eq(DerView s, const char* lit) {
  const size_t n = strlen(lit);
  return s.len == n && (n == 0 || memcmp(s.data, lit, n) == 0);
}

inline bool view_eq(DerView a, DerView b) {
  return a.len == b.len && (a.len == 0 || memcmp(a.data, b.data, a.len) == 0);
}

constexpr size_t kMaxDictEntries = 64;

// Walks a DER dictionary (SET of (UTF8String, value) SEQUENCE pairs). Validates framing of
// every entry and rejects duplicate keys or oversized dictionaries; returns false if malformed
// or if `fn` returns false.
template <typename Fn>
inline bool dict_walk(DerView dict, Fn&& fn) {
  DerView body;
  if (!read_exact_tlv(dict, kTagSet, body)) return false;
  DerView seen_keys[kMaxDictEntries];
  size_t seen_count = 0;
  size_t at = 0;
  while (at < body.len) {
    uint8_t entry_tag = 0;
    DerView entry_body;
    size_t entry_len = 0;
    if (!read_tlv({body.data + at, body.len - at}, entry_tag, entry_body, entry_len) ||
        entry_tag != kTagSeq)
      return false;
    uint8_t key_tag = 0, val_tag = 0;
    DerView key_str, val_body;
    size_t key_len = 0, val_len = 0;
    if (!read_tlv(entry_body, key_tag, key_str, key_len) || key_tag != kTagUtf8) return false;
    if (seen_count >= kMaxDictEntries) return false;
    for (size_t i = 0; i < seen_count; ++i)
      if (view_eq(seen_keys[i], key_str)) return false;
    seen_keys[seen_count++] = key_str;
    DerView val_slice{entry_body.data + key_len, entry_body.len - key_len};
    if (!read_tlv(val_slice, val_tag, val_body, val_len) || key_len + val_len != entry_body.len)
      return false;
    if (!fn(key_str, DerView{val_slice.data, val_len})) return false;
    at += entry_len;
  }
  return true;
}

inline bool dict_validate(DerView dict) {
  return dict_walk(dict, [](DerView, DerView) { return true; });
}

inline bool dict_find(DerView dict, const char* key, DerView& out_val) {
  bool found = false;
  out_val = {};
  const bool valid = dict_walk(dict, [&](DerView k, DerView v) {
    if (!found && str_eq(k, key)) {
      found = true;
      out_val = v;
    }
    return true;
  });
  return valid && found;
}

inline void write_tlv(std::vector<uint8_t>& out, uint8_t tag, const uint8_t* data, size_t len) {
  out.push_back(tag);
  if (len < 0x80) {
    out.push_back(static_cast<uint8_t>(len));
  } else {
    uint8_t buf[sizeof(size_t)];
    size_t n = 0;
    for (size_t tmp = len; tmp; tmp >>= 8) buf[n++] = static_cast<uint8_t>(tmp & 0xff);
    out.push_back(static_cast<uint8_t>(0x80 | n));
    while (n--) out.push_back(buf[n]);
  }
  if (len) out.insert(out.end(), data, data + len);
}

inline void write_int(std::vector<uint8_t>& out, int64_t v) {
  uint8_t buf[8];
  for (int i = 7; i >= 0; --i) {
    buf[i] = static_cast<uint8_t>(v & 0xff);
    v >>= 8;
  }
  size_t start = 0;
  while (start < 7) {
    const bool drop_zero = buf[start] == 0x00 && (buf[start + 1] & 0x80) == 0;
    const bool drop_ones = buf[start] == 0xff && (buf[start + 1] & 0x80) != 0;
    if (!drop_zero && !drop_ones) break;
    ++start;
  }
  write_tlv(out, kTagInt, buf + start, 8 - start);
}

inline void write_utf8(std::vector<uint8_t>& out, const char* s) {
  write_tlv(out, kTagUtf8, reinterpret_cast<const uint8_t*>(s), strlen(s));
}

inline void write_octet(std::vector<uint8_t>& out, const uint8_t* data, size_t len) {
  write_tlv(out, kTagOctet, data, len);
}

inline std::vector<uint8_t> make_dict_entry(const char* key, const uint8_t* val_der, size_t val_len) {
  std::vector<uint8_t> pair;
  write_utf8(pair, key);
  pair.insert(pair.end(), val_der, val_der + val_len);
  std::vector<uint8_t> seq;
  write_tlv(seq, kTagSeq, pair.data(), pair.size());
  return seq;
}

inline void write_dict(std::vector<uint8_t>& out, std::vector<std::vector<uint8_t>> entries) {
  // Canonical DER SET ordering: sort encoded SEQUENCE elements lexicographically.
  std::sort(entries.begin(), entries.end());
  std::vector<uint8_t> body;
  for (const auto& e : entries) body.insert(body.end(), e.begin(), e.end());
  write_tlv(out, kTagSet, body.data(), body.size());
}

// ---- ACL policy enforcement (no passcode, no biometry) -------------------------------------

inline bool is_supported_acl_op(DerView k) {
  return str_eq(k, "dacl") || str_eq(k, "oe") || str_eq(k, "od") || str_eq(k, "odel");
}

// Validates a keybag protection class before use. Rejects values outside 32-bit unsigned range
// and refuses key_class_akpu (WhenPasscodeSetThisDeviceOnly, with or without generation bits)
// on a device without a passcode.
inline int32_t check_key_class(int64_t key_class, int32_t range_err) {
  if (key_class < 0 || key_class > 0xffffffffll) return range_err;
  if ((static_cast<uint32_t>(key_class) & 0x1fu) == kKeyClassAkpu) return kReturnNotFound;
  return kReturnSuccess;
}

// Extracts external data from a DER dict, rejecting conflicting "ed" and "ad" aliases.
inline bool find_external_data(DerView dict, DerView& out_ed) {
  DerView ed{}, ad{};
  const bool has_ed = dict_find(dict, "ed", ed);
  const bool has_ad = dict_find(dict, "ad", ad);
  if (has_ed && has_ad) return false;
  out_ed = has_ed ? ed : ad;
  return true;
}

// Checks whether `ed` (the external_data DER dictionary attached to a ref-key) permits `op`.
// Absent or empty `acl` is unconstrained (matching SecAccessControl's empty-ACL default).
// A non-empty `acl` must grant at least one supported operation ("dacl", "oe", "od", "odel")
// with BOOLEAN true; metadata alone (e.g. only "prp": false), unsupported operation keys, or
// non-true constraints are refused with kReturnPolicyError.
inline int32_t check_acl(DerView ed, const char* op) {
  if (!ed.data) return kReturnSuccess;
  // aks_params_set_data wraps external_data as an OCTET STRING containing the DER plist dict.
  DerView dict = ed;
  if (ed.len >= 2 && ed.data[0] == kTagOctet) {
    if (!read_exact_tlv(ed, kTagOctet, dict)) return kReturnPolicyInvalid;
    if (dict.len == 0) return kReturnSuccess;
  }
  if (!dict_validate(dict)) return kReturnPolicyInvalid;

  DerView acl;
  if (!dict_find(dict, "acl", acl)) return kReturnSuccess;
  if (!dict_validate(acl)) return kReturnPolicyInvalid;

  bool has_prp = false;
  bool has_prp_true = false;
  bool bad_prp = false;
  bool has_unsupported_or_false = false;
  size_t op_entries = 0;
  DerView op_constraint{};
  DerView dacl_constraint{};

  dict_walk(acl, [&](DerView k, DerView v) {
    if (str_eq(k, "prp")) {
      has_prp = true;
      bool req = false;
      if (!read_bool(v, req)) bad_prp = true;
      else if (req) has_prp_true = true;
      return true;
    }
    ++op_entries;
    if (!is_supported_acl_op(k)) {
      has_unsupported_or_false = true;
      return true;
    }
    bool b = false;
    if (!read_bool(v, b) || !b) has_unsupported_or_false = true;
    if (op && str_eq(k, op)) op_constraint = v;
    if (str_eq(k, "dacl")) dacl_constraint = v;
    return true;
  });

  if (bad_prp) return kReturnPolicyInvalid;
  if (has_prp_true || has_unsupported_or_false) return kReturnPolicyError;
  // Empty acl ({}) is unconstrained; a non-empty acl with only metadata (e.g. prp: false)
  // and no operation grants permits nothing.
  if (op_entries == 0) return has_prp ? kReturnPolicyError : kReturnSuccess;
  if (!op) return kReturnSuccess;

  DerView chosen = op_constraint.data ? op_constraint : dacl_constraint;
  bool allowed = false;
  if (!chosen.data || !read_bool(chosen, allowed) || !allowed) return kReturnPolicyError;
  return kReturnSuccess;
}

// ---- ref-key blob and cipher envelope helpers ----------------------------------------------

struct ParsedRefKey {
  int64_t key_class = 0;
  int64_t key_type = 0;
  uint8_t key_id[kRefKeyIdSize]{};
  DerView ed{};
};

inline int32_t parse_ref_key_blob(DerView blob, ParsedRefKey& parsed) {
  if (!dict_validate(blob)) return kReturnDecodeError;
  DerView inner_rk;
  if (!dict_find(blob, "rk", inner_rk) || !dict_validate(inner_rk)) return kReturnDecodeError;

  DerView bc_der, kt_der, kv_der, id_der, id_bytes;
  int64_t kv = 0;
  if (!dict_find(inner_rk, "bc", bc_der) || !read_int(bc_der, parsed.key_class))
    return kReturnDecodeError;
  if (!dict_find(inner_rk, "kt", kt_der) || !read_int(kt_der, parsed.key_type))
    return kReturnDecodeError;
  if (!dict_find(inner_rk, "kv", kv_der) || !read_int(kv_der, kv) || kv != 1)
    return kReturnDecodeError;
  if (!dict_find(inner_rk, "id", id_der) || !read_exact_tlv(id_der, kTagOctet, id_bytes) ||
      id_bytes.len != kRefKeyIdFieldSize)
    return kReturnDecodeError;

  uint32_t magic = 0;
  memcpy(&magic, id_bytes.data, 4);
  if (magic != kRefKeyMagic) return kReturnDecodeError;
  memcpy(parsed.key_id, id_bytes.data + 4, kRefKeyIdSize);

  DerView ed;
  if (!find_external_data(blob, ed)) return kReturnDecodeError;
  parsed.ed = ed;
  if (parsed.key_type != kKeyTypeSym) return kReturnUnsupported;
  return check_key_class(parsed.key_class, kReturnDecodeError);
}

inline int32_t build_ref_key_blob(int64_t key_class, int64_t key_type, DerView ed,
                                  uint8_t key_id_out[kRefKeyIdSize], std::vector<uint8_t>& blob_out,
                                  RandomFn rng) {
  if (key_type != kKeyTypeSym) return kReturnUnsupported;
  if (int32_t r = check_key_class(key_class, kReturnBadArgument)) return r;
  if (int32_t r = check_acl(ed, nullptr)) return r;
  if (!rng(key_id_out, kRefKeyIdSize)) return kReturnError;

  uint8_t id_buf[kRefKeyIdFieldSize];
  memcpy(id_buf, &kRefKeyMagic, 4);
  memcpy(id_buf + 4, key_id_out, kRefKeyIdSize);

  std::vector<uint8_t> bc_der, kt_der, kv_der, id_der;
  write_int(bc_der, key_class);
  write_int(kt_der, key_type);
  write_int(kv_der, 1);  // version 1: aks_ref_key_decrypt sends ciphertext directly under "d"
  write_octet(id_der, id_buf, sizeof id_buf);

  std::vector<uint8_t> inner_rk;
  write_dict(inner_rk, {
                           make_dict_entry("bc", bc_der.data(), bc_der.size()),
                           make_dict_entry("kt", kt_der.data(), kt_der.size()),
                           make_dict_entry("kv", kv_der.data(), kv_der.size()),
                           make_dict_entry("id", id_der.data(), id_der.size()),
                       });

  std::vector<std::vector<uint8_t>> outer_entries;
  outer_entries.push_back(make_dict_entry("rk", inner_rk.data(), inner_rk.size()));
  if (ed.data) outer_entries.push_back(make_dict_entry("ed", ed.data, ed.len));

  blob_out.clear();
  write_dict(blob_out, std::move(outer_entries));
  return kReturnSuccess;
}

// ---- selectors 10 & 11 (aks_wrap_key / aks_unwrap_key) -------------------------------------

inline void derive_wrap_kek(const uint8_t master_key[kMasterKeySize], int32_t keybag_handle,
                            uint32_t key_class, uint8_t kek_out[32]) {
  static constexpr char kLabel[] = "idroid-aks-wrap-v1";
  uint8_t msg[sizeof(kLabel) - 1 + 8];
  memcpy(msg, kLabel, sizeof(kLabel) - 1);
  crypto::store_le32(msg + sizeof(kLabel) - 1, static_cast<uint32_t>(keybag_handle));
  crypto::store_le32(msg + sizeof(kLabel) - 1 + 4, key_class);
  crypto::hmac_sha256(master_key, kMasterKeySize, msg, sizeof msg, kek_out);
}

// Selector 10 (aks_wrap_key): refuses passcode-only class_akpu, binds keybag_handle and
// key_class into a per-installation AES-256 KEK, and wraps via RFC 3394 (exact +8 bytes for
// 8-byte-aligned keys >= 16 bytes, matching SEP AES Key Wrap) or RFC 5649 KWP otherwise.
inline int32_t wrap_key(int32_t keybag_handle, uint32_t key_class, const uint8_t* key,
                        size_t key_len, std::vector<uint8_t>& out,
                        const uint8_t* master_key = nullptr) {
  out.clear();
  if (!key || key_len == 0 || key_len > 64) return kReturnBadArgument;
  if (int32_t r = check_key_class(static_cast<int64_t>(key_class), kReturnBadArgument)) return r;
  const uint8_t* mk = active_master_key(master_key);
  if (!mk) return kReturnError;

  uint8_t kek[32];
  derive_wrap_kek(mk, keybag_handle, key_class, kek);
  const bool ok = (key_len >= 16 && (key_len % 8) == 0)
                      ? crypto::aes256_kw_wrap(kek, key, key_len, out)
                      : crypto::aes256_kwp_wrap(kek, key, key_len, out);
  crypto::secure_zero(kek, sizeof kek);
  return ok ? kReturnSuccess : kReturnError;
}

// Selector 11 (aks_unwrap_key): refuses class_akpu, verifies and unwraps RFC 3394 / RFC 5649
// ciphertexts under the derived (handle, class) KEK, and falls back to legacy 'IDKW' envelopes
// created before AEAD/KW encryption so existing Data volumes remain readable.
inline int32_t unwrap_key(int32_t keybag_handle, uint32_t key_class, const uint8_t* wrapped,
                          size_t wrapped_len, std::vector<uint8_t>& out,
                          const uint8_t* master_key = nullptr) {
  out.clear();
  // Selector 10 accepts at most 64 plaintext bytes, so every supported wrapped format
  // (RFC 3394 KW, RFC 5649 KWP, and legacy 'IDKW') is at most 72 bytes.
  if (!wrapped || wrapped_len == 0 || wrapped_len > 72) return kReturnBadArgument;
  if (int32_t r = check_key_class(static_cast<int64_t>(key_class), kReturnBadArgument)) return r;

  if (const uint8_t* mk = active_master_key(master_key)) {
    uint8_t kek[32];
    derive_wrap_kek(mk, keybag_handle, key_class, kek);
    bool ok = false;
    if (wrapped_len >= 24 && (wrapped_len % 8) == 0) {
      ok = crypto::aes256_kw_unwrap(kek, wrapped, wrapped_len, out);
    }
    if (!ok && wrapped_len >= 16 && (wrapped_len % 8) == 0) {
      ok = crypto::aes256_kwp_unwrap(kek, wrapped, wrapped_len, out);
    }
    crypto::secure_zero(kek, sizeof kek);
    if (ok && out.size() <= 64) return kReturnSuccess;
    out.clear();
  }

  // Backward compatibility with legacy plaintext 'IDKW' envelopes.
  if (wrapped_len > 8 && wrapped_len - 8 <= 64) {
    uint32_t env[2] = {};
    memcpy(env, wrapped, 8);
    if (env[0] == kWrappedKeyMagicLegacy && env[1] == key_class) {
      out.assign(wrapped + 8, wrapped + wrapped_len);
      return kReturnSuccess;
    }
  }
  return kReturnBadArgument;
}

// ---- selector 43 authenticated payload sealing (ChaCha20-Poly1305 AEAD) --------------------

inline void derive_ref_key(const uint8_t master_key[kMasterKeySize], int32_t keybag_handle,
                           uint32_t key_class, const uint8_t key_id[kRefKeyIdSize],
                           uint8_t subkey_out[32]) {
  static constexpr char kLabel[] = "idroid-aks-refkey-v1";
  uint8_t msg[sizeof(kLabel) - 1 + 8 + kRefKeyIdSize];
  memcpy(msg, kLabel, sizeof(kLabel) - 1);
  crypto::store_le32(msg + sizeof(kLabel) - 1, static_cast<uint32_t>(keybag_handle));
  crypto::store_le32(msg + sizeof(kLabel) - 1 + 4, key_class);
  memcpy(msg + sizeof(kLabel) - 1 + 8, key_id, kRefKeyIdSize);
  crypto::hmac_sha256(master_key, kMasterKeySize, msg, sizeof msg, subkey_out);
}

inline std::vector<uint8_t> build_ref_aad(int32_t keybag_handle, uint32_t key_class,
                                          const uint8_t key_id[kRefKeyIdSize], DerView ed) {
  std::vector<uint8_t> aad(4 + 4 + 4 + kRefKeyIdSize + 4 + ed.len);
  crypto::store_le32(aad.data() + 0, kRefCipherMagic);
  crypto::store_le32(aad.data() + 4, static_cast<uint32_t>(keybag_handle));
  crypto::store_le32(aad.data() + 8, key_class);
  memcpy(aad.data() + 12, key_id, kRefKeyIdSize);
  crypto::store_le32(aad.data() + 12 + kRefKeyIdSize, static_cast<uint32_t>(ed.len));
  if (ed.len) memcpy(aad.data() + 16 + kRefKeyIdSize, ed.data, ed.len);
  return aad;
}

// Encrypts and authenticates selector-43 payloads under a subkey derived from the host-side
// persistent master key, binding (keybag_handle, key_class, key_id, external_data/ACL) as AAD
// so tampering with ciphertext, class, keybag handle, or stored ACL metadata fails unsealing.
inline int32_t seal_payload(int32_t keybag_handle, int64_t key_class,
                            const uint8_t key_id[kRefKeyIdSize], DerView ed, DerView plain,
                            std::vector<uint8_t>& cipher_der, RandomFn rng,
                            const uint8_t* master_key = nullptr) {
  const uint8_t* mk = active_master_key(master_key);
  if (!mk) return kReturnError;

  uint8_t nonce[kRefNonceSize];
  if (!rng(nonce, sizeof nonce)) return kReturnError;

  const uint32_t cls32 = static_cast<uint32_t>(key_class);
  uint8_t subkey[32];
  derive_ref_key(mk, keybag_handle, cls32, key_id, subkey);
  const std::vector<uint8_t> aad = build_ref_aad(keybag_handle, cls32, key_id, ed);

  std::vector<uint8_t> env(kCipherOverhead + plain.len);
  crypto::store_le32(env.data() + 0, kRefCipherMagic);
  crypto::store_le32(env.data() + 4, cls32);
  memcpy(env.data() + 8, key_id, kRefKeyIdSize);
  memcpy(env.data() + 8 + kRefKeyIdSize, nonce, kRefNonceSize);

  uint8_t* ct_dst = env.data() + kCipherHeaderSize;
  uint8_t* tag_dst = env.data() + kCipherHeaderSize + plain.len;
  crypto::chacha20_poly1305_seal(subkey, nonce, aad.data(), aad.size(), plain.data, plain.len,
                                 ct_dst, tag_dst);
  crypto::secure_zero(subkey, sizeof subkey);

  cipher_der.clear();
  write_octet(cipher_der, env.data(), env.size());
  return kReturnSuccess;
}

inline int32_t unseal_payload(int32_t keybag_handle, const ParsedRefKey& rk, DerView cipher_der,
                              std::vector<uint8_t>& plain_der,
                              const uint8_t* master_key = nullptr) {
  DerView env;
  if (!read_exact_tlv(cipher_der, kTagOctet, env) || env.len < kLegacyCipherHeaderSize)
    return kReturnDecodeError;

  const uint32_t magic = crypto::load_le32(env.data);
  const uint32_t cls32 = crypto::load_le32(env.data + 4);
  if (cls32 != static_cast<uint32_t>(rk.key_class) ||
      memcmp(env.data + 8, rk.key_id, kRefKeyIdSize) != 0)
    return kReturnDecodeError;

  if (magic == kRefCipherMagic) {
    if (env.len < kCipherOverhead) return kReturnDecodeError;
    const uint8_t* mk = active_master_key(master_key);
    if (!mk) return kReturnError;

    const uint8_t* nonce = env.data + 8 + kRefKeyIdSize;
    const size_t plain_len = env.len - kCipherOverhead;
    const uint8_t* ct = env.data + kCipherHeaderSize;
    const uint8_t* tag = ct + plain_len;

    uint8_t subkey[32];
    derive_ref_key(mk, keybag_handle, cls32, rk.key_id, subkey);
    const std::vector<uint8_t> aad = build_ref_aad(keybag_handle, cls32, rk.key_id, rk.ed);
    std::vector<uint8_t> plain(plain_len);
    const bool ok = crypto::chacha20_poly1305_open(subkey, nonce, aad.data(), aad.size(), ct,
                                                   plain_len, tag, plain.data());
    crypto::secure_zero(subkey, sizeof subkey);
    if (!ok) {
      crypto::secure_zero(plain.data(), plain.size());
      return kReturnDecodeError;
    }
    plain_der.clear();
    write_octet(plain_der, plain.data(), plain.size());
    crypto::secure_zero(plain.data(), plain.size());
    return kReturnSuccess;
  }

  // Backward compatibility with legacy plaintext 'IDRC' envelopes written before AEAD.
  if (magic == kRefCipherMagicLegacy) {
    plain_der.clear();
    write_octet(plain_der, env.data + kLegacyCipherHeaderSize, env.len - kLegacyCipherHeaderSize);
    return kReturnSuccess;
  }

  return kReturnDecodeError;
}

// Handles AppleKeyStore selector 43 (0x2b): input is a DER dictionary carrying operation "o"
// and operation parameters; output is written to `out`.
inline int32_t ref_key_method(int32_t keybag_handle, const uint8_t* in, size_t in_len,
                              std::vector<uint8_t>& out, RandomFn rng = default_random,
                              const uint8_t* master_key = nullptr) {
  out.clear();
  const DerView req{in, in_len};
  if (!dict_validate(req)) return kReturnBadArgument;

  DerView op_der, op_str;
  if (!dict_find(req, "o", op_der) || !read_exact_tlv(op_der, kTagUtf8, op_str))
    return kReturnBadArgument;

  if (str_eq(op_str, "oc")) {
    DerView bc_der, kt_der, ed_der;
    int64_t key_class = 0, key_type = 0;
    if (!dict_find(req, "bc", bc_der) || !read_int(bc_der, key_class)) return kReturnBadArgument;
    if (!dict_find(req, "kt", kt_der) || !read_int(kt_der, key_type)) return kReturnBadArgument;
    if (!find_external_data(req, ed_der)) return kReturnBadArgument;
    uint8_t key_id[kRefKeyIdSize];
    return build_ref_key_blob(key_class, key_type, ed_der, key_id, out, rng);
  }

  // SecAccessControl names encrypt/wrap with kAKSKeyOpEncrypt ("oe") and decrypt/unwrap with
  // kAKSKeyOpDecrypt ("od"), so wrap/unwrap check the corresponding "oe"/"od" ACL entry.
  if (str_eq(op_str, "oe") || str_eq(op_str, "ow")) {
    DerView rk_der, data_der, plain;
    if (!dict_find(req, "rk", rk_der) || !dict_find(req, "d", data_der) ||
        !read_exact_tlv(data_der, kTagOctet, plain))
      return kReturnBadArgument;
    ParsedRefKey rk;
    if (int32_t r = parse_ref_key_blob(rk_der, rk)) return r;
    if (int32_t r = check_acl(rk.ed, "oe")) return r;
    return seal_payload(keybag_handle, rk.key_class, rk.key_id, rk.ed, plain, out, rng, master_key);
  }

  if (str_eq(op_str, "od") || str_eq(op_str, "ouw")) {
    DerView rk_der, data_der;
    if (!dict_find(req, "rk", rk_der) || !dict_find(req, "d", data_der)) return kReturnBadArgument;
    ParsedRefKey rk;
    if (int32_t r = parse_ref_key_blob(rk_der, rk)) return r;
    if (int32_t r = check_acl(rk.ed, "od")) return r;
    return unseal_payload(keybag_handle, rk, data_der, out, master_key);
  }

  if (str_eq(op_str, "ocwe") || str_eq(op_str, "ocww")) {
    DerView bc_der, kt_der, data_der, plain, ed_der;
    int64_t key_class = 0, key_type = 0;
    if (!dict_find(req, "bc", bc_der) || !read_int(bc_der, key_class)) return kReturnBadArgument;
    if (!dict_find(req, "kt", kt_der) || !read_int(kt_der, key_type)) return kReturnBadArgument;
    if (!dict_find(req, "d", data_der) || !read_exact_tlv(data_der, kTagOctet, plain))
      return kReturnBadArgument;
    if (!find_external_data(req, ed_der)) return kReturnBadArgument;
    // Reject unsupported key types before ACL/RNG checks so kReturnUnsupported wins consistently.
    if (key_type != kKeyTypeSym) return kReturnUnsupported;
    if (int32_t r = check_acl(ed_der, "oe")) return r;

    uint8_t key_id[kRefKeyIdSize];
    std::vector<uint8_t> blob_der, cipher_der;
    if (int32_t r = build_ref_key_blob(key_class, key_type, ed_der, key_id, blob_der, rng)) return r;
    if (int32_t r =
            seal_payload(keybag_handle, key_class, key_id, ed_der, plain, cipher_der, rng, master_key))
      return r;

    // aks_ref_key_create_and_{encrypt,wrap} expects a SEQUENCE of two OCTET STRINGs:
    // [0] ciphertext DER, [1] ref-key blob DER.
    std::vector<uint8_t> body;
    write_octet(body, cipher_der.data(), cipher_der.size());
    write_octet(body, blob_der.data(), blob_der.size());
    write_tlv(out, kTagSeq, body.data(), body.size());
    return kReturnSuccess;
  }

  // Stateless software model: validates the blob, protection class, and delete ACL, but keeps
  // no server-side revocation table (callers already drop the ref-key blob on delete).
  if (str_eq(op_str, "odel")) {
    DerView rk_der;
    if (!dict_find(req, "rk", rk_der)) return kReturnBadArgument;
    ParsedRefKey rk;
    if (int32_t r = parse_ref_key_blob(rk_der, rk)) return r;
    if (int32_t r = check_acl(rk.ed, "odel")) return r;
    return kReturnSuccess;
  }

  return kReturnUnsupported;
}

}  // namespace idroid::aks
