// SPDX-License-Identifier: GPL-3.0-or-later

// Sandbox extension token authentication (per-boot HMAC-SHA256) and targeted cross-app
// Data container isolation. The pure crypto, token, path, and policy helpers live here so
// tests/host/sandboxtest.cpp can unit-test them directly without arm64 trap dependencies.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "codesign_parse.h"

namespace idroid::sandbox {

inline constexpr size_t kKeyLen = 32;
inline constexpr size_t kMaxTokenLen = 2048;
inline constexpr size_t kMaxClassLen = 128;
inline constexpr size_t kMaxSubjectLen = 1024;
inline constexpr size_t kMaxPathLen = 1024;
inline constexpr int kMaxExtensions = 256;

enum class Access : uint8_t {
  kNone = 0,
  kReadOnly = 1,
  kReadWrite = 2,
};

struct TokenFields {
  int32_t target_pid = 0;  // <= 0: generic/untargeted; > 0: bound to this guest PID
  uint32_t type = 0;       // Darwin SANDBOX_EXTENSION_TYPE_* (0 = file)
  uint64_t flags = 0;
  char ext_class[kMaxClassLen] = {};
  char subject[kMaxSubjectLen] = {};
};

namespace detail {

inline bool ct_memeq(const uint8_t* a, const uint8_t* b, size_t n) {
  volatile uint8_t diff = 0;
  for (size_t i = 0; i < n; ++i) diff |= static_cast<uint8_t>(a[i] ^ b[i]);
  return diff == 0;
}

inline void put_le32(uint8_t* p, uint32_t v) {
  p[0] = static_cast<uint8_t>(v);
  p[1] = static_cast<uint8_t>(v >> 8);
  p[2] = static_cast<uint8_t>(v >> 16);
  p[3] = static_cast<uint8_t>(v >> 24);
}

inline void put_le64(uint8_t* p, uint64_t v) {
  put_le32(p, static_cast<uint32_t>(v));
  put_le32(p + 4, static_cast<uint32_t>(v >> 32));
}

inline int hex_nibble(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
  return -1;
}

inline bool parse_hex_bytes(const char* s, uint8_t* out, size_t nbytes) {
  for (size_t i = 0; i < nbytes; ++i) {
    int hi = hex_nibble(s[i * 2]);
    int lo = hex_nibble(s[i * 2 + 1]);
    if (hi < 0 || lo < 0) return false;
    out[i] = static_cast<uint8_t>((hi << 4) | lo);
  }
  return true;
}

inline bool parse_hex_u32(const char* s, uint32_t* out) {
  uint32_t v = 0;
  for (int i = 0; i < 8; ++i) {
    int nib = hex_nibble(s[i]);
    if (nib < 0) return false;
    v = (v << 4) | static_cast<uint32_t>(nib);
  }
  *out = v;
  return true;
}

inline bool parse_hex_u64(const char* s, uint64_t* out) {
  uint64_t v = 0;
  for (int i = 0; i < 16; ++i) {
    int nib = hex_nibble(s[i]);
    if (nib < 0) return false;
    v = (v << 4) | static_cast<uint64_t>(nib);
  }
  *out = v;
  return true;
}

inline bool ends_with(const char* s, size_t len, const char* suf) {
  size_t slen = strlen(suf);
  return len >= slen && memcmp(s + (len - slen), suf, slen) == 0;
}

}  // namespace detail

// RFC 2104 HMAC-SHA256 built over codesign_parse::sha256.
inline void hmac_sha256(const uint8_t* key, size_t key_len, const uint8_t* msg, size_t msg_len,
                        uint8_t out[32]) {
  uint8_t kblock[64] = {};
  if (key_len > 64) {
    idroid::trap::codesign_parse::sha256(key, key_len, kblock);
  } else if (key_len > 0) {
    memcpy(kblock, key, key_len);
  }

  // Max message size for sandbox extension MAC is well under 1.5 KiB; allocate dynamically only
  // if a caller ever passes a larger buffer.
  uint8_t inner_stack[64 + 1536];
  uint8_t* inner = inner_stack;
  if (64 + msg_len > sizeof inner_stack) {
    inner = static_cast<uint8_t*>(malloc(64 + msg_len));
    if (!inner) {
      memset(out, 0, 32);
      return;
    }
  }
  for (int i = 0; i < 64; ++i) inner[i] = static_cast<uint8_t>(kblock[i] ^ 0x36u);
  if (msg_len > 0) memcpy(inner + 64, msg, msg_len);
  uint8_t inner_hash[32];
  idroid::trap::codesign_parse::sha256(inner, 64 + msg_len, inner_hash);
  if (inner != inner_stack) free(inner);

  uint8_t outer[64 + 32];
  for (int i = 0; i < 64; ++i) outer[i] = static_cast<uint8_t>(kblock[i] ^ 0x5cu);
  memcpy(outer + 64, inner_hash, 32);
  idroid::trap::codesign_parse::sha256(outer, sizeof outer, out);
}

inline void compute_token_mac(const uint8_t key[kKeyLen], const TokenFields& f, uint8_t mac[32]) {
  static constexpr char kDomain[] = "idroid-sbx-ext-v1";  // includes NUL (18 bytes)
  const size_t cls_len = strnlen(f.ext_class, sizeof f.ext_class);
  const size_t subj_len = strnlen(f.subject, sizeof f.subject);
  uint8_t msg[sizeof kDomain + 4 + 4 + 8 + 4 + kMaxClassLen + 4 + kMaxSubjectLen];
  size_t off = 0;
  memcpy(msg + off, kDomain, sizeof kDomain);
  off += sizeof kDomain;
  detail::put_le32(msg + off, static_cast<uint32_t>(f.target_pid));
  off += 4;
  detail::put_le32(msg + off, f.type);
  off += 4;
  detail::put_le64(msg + off, f.flags);
  off += 8;
  detail::put_le32(msg + off, static_cast<uint32_t>(cls_len));
  off += 4;
  memcpy(msg + off, f.ext_class, cls_len);
  off += cls_len;
  detail::put_le32(msg + off, static_cast<uint32_t>(subj_len));
  off += 4;
  memcpy(msg + off, f.subject, subj_len);
  off += subj_len;
  hmac_sha256(key, kKeyLen, msg, off, mac);
}

// Formats an HMAC-authenticated sandbox extension token in Darwin's semicolon-delimited form:
//   <64-hex-mac>;00;<8-hex-type>;00000000;<8-hex-target_pid>;<16-hex-flags>;<class>;01;0;<subject>
// Returns false if fields are invalid or the formatted token does not fit in `cap`.
inline bool issue_token(const uint8_t key[kKeyLen], const TokenFields& f, char* out, size_t cap) {
  if (!out || cap == 0) return false;
  const size_t cls_len = strnlen(f.ext_class, sizeof f.ext_class);
  const size_t subj_len = strnlen(f.subject, sizeof f.subject);
  if (cls_len == 0 || cls_len >= sizeof f.ext_class || subj_len >= sizeof f.subject) return false;
  if (memchr(f.ext_class, ';', cls_len) != nullptr) return false;

  uint8_t mac[32];
  compute_token_mac(key, f, mac);
  static constexpr char kHex[] = "0123456789abcdef";
  char mac_hex[65];
  for (int i = 0; i < 32; ++i) {
    mac_hex[i * 2] = kHex[mac[i] >> 4];
    mac_hex[i * 2 + 1] = kHex[mac[i] & 0xf];
  }
  mac_hex[64] = '\0';

  int n = snprintf(out, cap, "%s;00;%08x;00000000;%08x;%016llx;%s;01;0;%s", mac_hex, f.type,
                   static_cast<uint32_t>(f.target_pid), static_cast<unsigned long long>(f.flags),
                   f.ext_class, f.subject);
  return n > 0 && static_cast<size_t>(n) + 1 <= cap;
}

// Verifies a token's syntax, per-boot HMAC-SHA256, and target PID binding.
// `tok_len` may include a single trailing NUL (as libsystem_sandbox passes) or be exact;
// interior NULs are rejected.
inline bool verify_token(const uint8_t key[kKeyLen], const char* tok, size_t tok_len,
                         int32_t consumer_pid, TokenFields* out) {
  if (!tok || tok_len == 0 || tok_len > kMaxTokenLen) return false;
  size_t len = tok_len;
  if (tok[len - 1] == '\0') --len;
  // Minimum fixed header: 64 + 4(";00;") + 8 + 10(";00000000;") + 8 + 1(";") + 16 + 1(";") = 112
  // plus at least 1 byte of class + 6(";01;0;") = 119 bytes.
  constexpr size_t kHeaderLen = 112;
  if (len < kHeaderLen + 7) return false;
  if (memchr(tok, '\0', len) != nullptr) return false;

  uint8_t got_mac[32];
  if (!detail::parse_hex_bytes(tok, got_mac, 32)) return false;
  if (memcmp(tok + 64, ";00;", 4) != 0) return false;
  uint32_t type = 0;
  if (!detail::parse_hex_u32(tok + 68, &type)) return false;
  if (memcmp(tok + 76, ";00000000;", 10) != 0) return false;
  uint32_t raw_pid = 0;
  if (!detail::parse_hex_u32(tok + 86, &raw_pid)) return false;
  if (tok[94] != ';') return false;
  uint64_t flags = 0;
  if (!detail::parse_hex_u64(tok + 95, &flags)) return false;
  if (tok[111] != ';') return false;

  const char* cls_start = tok + kHeaderLen;
  const size_t rem = len - kHeaderLen;
  const char* cls_end = static_cast<const char*>(memchr(cls_start, ';', rem));
  if (!cls_end) return false;
  const size_t cls_len = static_cast<size_t>(cls_end - cls_start);
  if (cls_len == 0 || cls_len >= kMaxClassLen) return false;

  const size_t after_cls = static_cast<size_t>((tok + len) - cls_end);
  if (after_cls < 6 || memcmp(cls_end, ";01;0;", 6) != 0) return false;

  const char* subj_start = cls_end + 6;
  const size_t subj_len = after_cls - 6;
  if (subj_len >= kMaxSubjectLen) return false;

  TokenFields parsed{};
  parsed.target_pid = static_cast<int32_t>(raw_pid);
  parsed.type = type;
  parsed.flags = flags;
  memcpy(parsed.ext_class, cls_start, cls_len);
  parsed.ext_class[cls_len] = '\0';
  memcpy(parsed.subject, subj_start, subj_len);
  parsed.subject[subj_len] = '\0';

  uint8_t want_mac[32];
  compute_token_mac(key, parsed, want_mac);
  if (!detail::ct_memeq(got_mac, want_mac, 32)) return false;

  if (parsed.target_pid > 0 && parsed.target_pid != consumer_pid) return false;

  if (out) *out = parsed;
  return true;
}

// Syntactically normalizes an absolute guest path: collapses "//", resolves "." and "..",
// trims trailing slashes (except "/"), and canonicalizes Darwin's standard root symlinks
// (/var -> /private/var, /tmp -> /private/tmp, /etc -> /private/etc).
inline bool normalize_guest_path(const char* in, char* out, size_t cap) {
  if (!in || !out || cap < 2 || in[0] != '/') return false;
  char tmp[kMaxSubjectLen];
  size_t len = 1;
  tmp[0] = '/';
  tmp[1] = '\0';

  size_t pos = 0;
  while (in[pos]) {
    while (in[pos] == '/') ++pos;
    if (!in[pos]) break;
    size_t end = pos;
    while (in[end] && in[end] != '/') ++end;
    size_t n = end - pos;
    if (n == 1 && in[pos] == '.') {
      // stay
    } else if (n == 2 && in[pos] == '.' && in[pos + 1] == '.') {
      while (len > 1 && tmp[len - 1] != '/') --len;
      if (len > 1) --len;
      tmp[len] = '\0';
    } else {
      size_t need = (len > 1 ? 1 : 0) + n;
      if (len + need >= sizeof tmp) return false;
      if (len > 1) tmp[len++] = '/';
      memcpy(tmp + len, in + pos, n);
      len += n;
      tmp[len] = '\0';
    }
    pos = end;
  }

  auto map_root = [&](const char* from, size_t flen, const char* to) -> bool {
    if (len >= flen && memcmp(tmp, from, flen) == 0 && (len == flen || tmp[flen] == '/')) {
      int n = snprintf(out, cap, "%s%s", to, tmp + flen);
      return n > 0 && static_cast<size_t>(n) < cap;
    }
    return false;
  };
  if (map_root("/var", 4, "/private/var")) return true;
  if (map_root("/tmp", 4, "/private/tmp")) return true;
  if (map_root("/etc", 4, "/private/etc")) return true;
  if (len + 1 > cap) return false;
  memcpy(out, tmp, len + 1);
  return true;
}

// Component-boundary prefix check: "/a/b" matches "/a/b" and "/a/b/c", never "/a/b2".
inline bool path_within(const char* path, const char* prefix) {
  if (!path || !prefix || path[0] != '/' || prefix[0] != '/') return false;
  size_t plen = strlen(prefix);
  while (plen > 1 && prefix[plen - 1] == '/') --plen;
  if (plen == 1) return true;
  size_t len = strlen(path);
  while (len > 1 && path[len - 1] == '/') --len;
  return len >= plen && memcmp(path, prefix, plen) == 0 && (len == plen || path[plen] == '/');
}

// Extracts the canonical app Data container root if `guest_path` lies within one:
// - iOS:   /private/var/mobile/Containers/Data/Application/<ID>
//          /private/var/containers/Data/Application/<ID>
// - macOS: /Users/<USER>/Library/Containers/<ID>
// Returns false for the parent directory itself or any other path (AppGroup, SystemGroup,
// PluginKitPlugin, /System, /tmp, etc.).
inline bool extract_app_container_root(const char* guest_path, char* out, size_t cap) {
  if (!guest_path || !guest_path[0] || !out || cap < 2) return false;
  char norm[kMaxSubjectLen];
  if (!normalize_guest_path(guest_path, norm, sizeof norm)) return false;

  auto match_fixed_parent = [&](const char* parent, size_t plen) -> bool {
    if (strncmp(norm, parent, plen) != 0 || norm[plen] == '\0') return false;
    const char* id = norm + plen;
    const char* slash = strchr(id, '/');
    size_t id_len = slash ? static_cast<size_t>(slash - id) : strlen(id);
    if (id_len == 0) return false;
    size_t total = plen + id_len;
    if (total + 1 > cap) return false;
    memcpy(out, norm, total);
    out[total] = '\0';
    return true;
  };

  static constexpr char kIosMobile[] = "/private/var/mobile/Containers/Data/Application/";
  static constexpr char kIosVar[] = "/private/var/containers/Data/Application/";
  if (match_fixed_parent(kIosMobile, sizeof kIosMobile - 1)) return true;
  if (match_fixed_parent(kIosVar, sizeof kIosVar - 1)) return true;

  // macOS: /Users/<user>/Library/Containers/<id>(/...)
  static constexpr char kUsers[] = "/Users/";
  static constexpr char kMacMid[] = "/Library/Containers/";
  if (strncmp(norm, kUsers, sizeof kUsers - 1) == 0) {
    const char* user = norm + (sizeof kUsers - 1);
    const char* user_end = strchr(user, '/');
    if (user_end && user_end > user && strncmp(user_end, kMacMid, sizeof kMacMid - 1) == 0) {
      const char* id = user_end + (sizeof kMacMid - 1);
      if (*id != '\0') {
        const char* slash = strchr(id, '/');
        size_t id_len = slash ? static_cast<size_t>(slash - id) : strlen(id);
        if (id_len > 0) {
          size_t total = static_cast<size_t>((id - norm) + id_len);
          if (total + 1 > cap) return false;
          memcpy(out, norm, total);
          out[total] = '\0';
          return true;
        }
      }
    }
  }
  return false;
}

inline bool is_protected_keychain_path(const char* canonical_guest_path) {
  return path_within(canonical_guest_path, "/private/var/Keychains") ||
         path_within(canonical_guest_path, "/private/var/keybags");
}

// Lock-free pre-filter for the syscall hot path: returns false only when `guest_path`
// cannot normalize to any app Data container or /private/var/{Keychains,keybags}.
inline bool is_potentially_protected_path(const char* p) {
  if (!p || p[0] != '/') return false;
  if (p[1] == '/' || strstr(p, "/..") != nullptr) return true;
  if (strncmp(p, "/private/var/mobile/Containers/Data/Application/", 48) == 0) return true;
  if (strncmp(p, "/private/var/containers/Data/Application/", 41) == 0) return true;
  if (strncmp(p, "/Users/", 7) == 0) return true;
  if (strncmp(p, "/private/var/Keychains", 22) == 0) return true;
  if (strncmp(p, "/private/var/keybags", 20) == 0) return true;
  if (strncmp(p, "/var/", 5) == 0) return true;
  return false;
}

// Classifies a sandbox extension class into filesystem read/write scope.
inline Access classify_extension(const char* ext_class, uint32_t type, const char* subject) {
  if (!ext_class || !ext_class[0] || !subject || subject[0] != '/') return Access::kNone;
  const size_t len = strlen(ext_class);
  if (strcmp(ext_class, "com.apple.sandbox.container") == 0) return Access::kReadWrite;
  if (detail::ends_with(ext_class, len, ".read-write") ||
      detail::ends_with(ext_class, len, ".read-write-delete") ||
      strstr(ext_class, ".read-write.") != nullptr) {
    return Access::kReadWrite;
  }
  if (detail::ends_with(ext_class, len, ".read") ||
      detail::ends_with(ext_class, len, ".read-only") ||
      detail::ends_with(ext_class, len, ".read-metadata") ||
      detail::ends_with(ext_class, len, ".execute")) {
    return Access::kReadOnly;
  }
  if (type == 0) {  // SANDBOX_EXTENSION_TYPE_FILE
    if (strstr(ext_class, "write") != nullptr) return Access::kReadWrite;
    if (strstr(ext_class, "read") != nullptr || strstr(ext_class, "exec") != nullptr)
      return Access::kReadOnly;
  }
  return Access::kNone;
}

// Bounded per-process table of consumed sandbox extensions.
class ExtensionTable {
 public:
  struct Entry {
    bool active = false;
    int64_t handle = 0;
    Access access = Access::kNone;
    char path[kMaxPathLen] = {};
  };

  int64_t add(Access access, const char* canonical_path) {
    if (access != Access::kNone && (!canonical_path || canonical_path[0] != '/')) return -1;
    char norm[kMaxPathLen] = {};
    if (access != Access::kNone) {
      if (!normalize_guest_path(canonical_path, norm, sizeof norm)) return -1;
    }
    for (int i = 0; i < kMaxExtensions; ++i) {
      if (!entries_[i].active) {
        int64_t h = next_handle_++;
        if (next_handle_ <= 0) next_handle_ = 1;
        entries_[i].active = true;
        entries_[i].handle = h;
        entries_[i].access = access;
        if (access != Access::kNone) {
          snprintf(entries_[i].path, sizeof entries_[i].path, "%s", norm);
        } else {
          entries_[i].path[0] = '\0';
        }
        ++count_;
        return h;
      }
    }
    return -1;
  }

  bool release(int64_t handle) {
    if (handle <= 0) return false;
    for (int i = 0; i < kMaxExtensions; ++i) {
      if (entries_[i].active && entries_[i].handle == handle) {
        entries_[i] = {};
        if (count_ > 0) --count_;
        return true;
      }
    }
    return false;
  }

  bool allows(const char* canonical_path, bool need_write) const {
    if (count_ == 0 || !canonical_path || canonical_path[0] != '/') return false;
    for (int i = 0; i < kMaxExtensions; ++i) {
      const Entry& e = entries_[i];
      if (!e.active || e.access == Access::kNone) continue;
      if (need_write && e.access != Access::kReadWrite) continue;
      if (path_within(canonical_path, e.path)) return true;
    }
    return false;
  }

  void clear() {
    if (count_ == 0) return;
    for (int i = 0; i < kMaxExtensions; ++i) {
      if (entries_[i].active) entries_[i] = {};
    }
    count_ = 0;
  }

  size_t count() const { return count_; }

 private:
  Entry entries_[kMaxExtensions]{};
  int64_t next_handle_ = 1;
  size_t count_ = 0;
};

struct PolicyContext {
  uint32_t euid = 0;
  bool bypass_entitlement = false;
  const char* self_container = nullptr;
  const ExtensionTable* extensions = nullptr;
};

// Returns true when `guest_path` is a protected target (another app's Data container or
// /private/var/{Keychains,keybags}) relative to `self_container`, writing the normalized
// target path into `norm_out`. Returns false when the path is unrestricted (including
// own container, AppGroups, SystemGroups, and system paths).
inline bool target_requires_extension(const char* self_container, const char* guest_path,
                                      char* norm_out, size_t norm_cap) {
  char self_root[kMaxPathLen];
  if (!extract_app_container_root(self_container, self_root, sizeof self_root)) return false;
  if (!normalize_guest_path(guest_path, norm_out, norm_cap)) return false;

  char target_root[kMaxPathLen];
  if (extract_app_container_root(norm_out, target_root, sizeof target_root)) {
    return strcmp(target_root, self_root) != 0;
  }
  return is_protected_keychain_path(norm_out);
}

// Evaluates whether a containerized non-root process should be denied access to `guest_path`.
// Root, uncontainerized daemons/tools, and processes with container-bypass entitlements are
// never denied here. Containerized apps may freely access their own container, AppGroups,
// SystemGroups, and system paths, but are denied direct access to another app's Data container
// or /private/var/{Keychains,keybags} unless covered by a consumed sandbox extension.
inline bool should_deny_path(const PolicyContext& ctx, const char* guest_path, bool need_write) {
  if (ctx.euid == 0 || ctx.bypass_entitlement) return false;
  char norm[kMaxSubjectLen];
  if (!target_requires_extension(ctx.self_container, guest_path, norm, sizeof norm)) return false;
  if (ctx.extensions && ctx.extensions->allows(norm, need_write)) return false;
  return true;
}

// Whether a caller is authorized to assign container paths (call 0x42) or issue
// com.apple.sandbox.container tokens (call 5).
inline bool may_manage_containers(uint32_t euid, bool container_manager_entitlement,
                                  bool bypass_entitlement, const char* self_container,
                                  const char* exe_path) {
  if (euid == 0 || container_manager_entitlement || bypass_entitlement) return true;
  char self_root[kMaxPathLen];
  if (extract_app_container_root(self_container, self_root, sizeof self_root)) return false;
  if (exe_path && (strcmp(exe_path, "/usr/libexec/secinitd") == 0 ||
                   strcmp(exe_path, "/usr/libexec/containermanagerd") == 0 ||
                   strcmp(exe_path, "/usr/libexec/containermanagerd_system") == 0 ||
                   strcmp(exe_path, "/sbin/launchd") == 0)) {
    return true;
  }
  return false;
}

// Kernel runtime entry points (implemented in kernel/sandbox.cpp).
void init();
void before_fork();
void after_fork(bool is_child);
void on_exec(const char* canonical_exe_path);

enum class CheckResult {
  kAllow,
  kDeny,
  kUnsupported,    // cross-process check on a protected path where remote extensions are not visible
  kNoSuchProcess,  // target_pid does not exist
};

bool host_path_denied(const char* host_path, bool need_write);
bool guest_path_denied(const char* guest_path, bool need_write);
CheckResult check_path_for_pid(int32_t target_pid, const char* guest_path, bool need_write);
bool caller_may_manage_containers();

// Returns 0 on success or a Darwin errno (EPERM, EINVAL, ENOMEM).
int issue_extension(const char* ext_class, uint32_t type, const char* subject, uint64_t flags,
                    int32_t target_pid, char* out_tok, size_t out_cap);
int consume_extension(const char* tok, size_t tok_len, int64_t* handle_out,
                      char* container_out = nullptr, size_t container_cap = 0);
int release_extension(int64_t handle);

}  // namespace idroid::sandbox
