// SPDX-License-Identifier: GPL-3.0-or-later

// Code signatures of guest executables: the identifier, team ID and entitlements from the
// Mach-O's embedded signature (LC_CODE_SIGNATURE superblob), for csops. Nothing is
// verified; the firmware's binaries are all platform binaries.
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

#include "codesign_parse.h"
#include "darwin.h"
#include "lock.h"
#include "log.h"
#include "path.h"
#include "pidfd.h"
#include "proc.h"
#include "trap.h"
#include "vm.h"

#ifndef MADV_WIPEONFORK
#define MADV_WIPEONFORK 18
#endif

namespace idroid::trap {
namespace {

namespace d = idroid::darwin;

// Which file a signature was read from. A binary replaced at its path (an app reinstalled
// into its container) is another file, with a signature of its own; as on XNU, a process
// still running the old one keeps the old one's (proc::ExecImage).
struct FileId {
  uint64_t dev, ino, size;
  int64_t mtime_ns;
  bool operator==(const FileId& o) const {
    return dev == o.dev && ino == o.ino && size == o.size && mtime_ns == o.mtime_ns;
  }
};

FileId file_id(const struct stat& st) {
  return {static_cast<uint64_t>(st.st_dev), static_cast<uint64_t>(st.st_ino),
          static_cast<uint64_t>(st.st_size),
          static_cast<int64_t>(st.st_mtim.tv_sec) * 1000000000 + st.st_mtim.tv_nsec};
}

// Cached signature entry. All variable-sized payloads (guest path, XML entitlements, DER
// entitlements) live in CacheState::pool on the same MADV_WIPEONFORK mapping so fork()
// drops slots and payloads atomically with zero leaked scudo heap allocations.
struct Sig {
  codesign_parse::ParsedSig parsed;  // superblob/ents/der pointers are always null inside CacheState
  uint32_t hash;
  uint32_t path_off;  // 0 = absent; else offset into CacheState::pool
  uint32_t ents_off;  // 0 = absent; else offset into CacheState::pool
  uint32_t der_off;   // 0 = absent; else offset into CacheState::pool
  FileId file;        // zero: nothing at the path
};

constexpr int kCache = 512;
constexpr size_t kCacheMapBytes = 4u << 20;

struct CacheState {
  int next;
  int count;
  uint32_t pool_used;  // 0 when freshly zeroed; bumped to >= 8 before first allocation
  Sig slots[kCache];
  uint8_t pool[1];     // extends through end of kCacheMapBytes
};

constexpr size_t kPoolCap = kCacheMapBytes - offsetof(CacheState, pool);
static_assert(kPoolCap >= (3u << 20), "codesign pool too small");

Lock g_sig_mu;
CacheState* g_state;
bool g_cache_mmap;
bool g_cache_wipe_on_fork;

CacheState* ensure_cache() {
  if (g_state) return g_state;
  void* p = mmap(nullptr, kCacheMapBytes, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (p != MAP_FAILED) {
    g_cache_mmap = true;
    g_cache_wipe_on_fork = (madvise(p, kCacheMapBytes, MADV_WIPEONFORK) == 0);
    g_state = static_cast<CacheState*>(p);
    return g_state;
  }
  g_cache_mmap = false;
  g_cache_wipe_on_fork = false;
  g_state = static_cast<CacheState*>(calloc(1, kCacheMapBytes));
  return g_state;
}

void reset_cache_locked(CacheState* st) {
  if (!st) return;
  if (g_cache_mmap && madvise(st, kCacheMapBytes, MADV_DONTNEED) == 0) return;
  st->next = 0;
  st->count = 0;
  st->pool_used = 0;
}

size_t align8(size_t n) { return (n + 7u) & ~size_t{7}; }

uint32_t alloc_in_pool(CacheState* st, const void* src, size_t len) {
  if (!src || len == 0) return 0;
  const size_t base = st->pool_used ? align8(st->pool_used) : 8u;
  if (len > kPoolCap || base > kPoolCap - len) return 0;
  memcpy(st->pool + base, src, len);
  st->pool_used = static_cast<uint32_t>(base + len);
  return static_cast<uint32_t>(base);
}

const char* sig_path(const CacheState* st, const Sig& s) {
  return s.path_off ? reinterpret_cast<const char*>(st->pool + s.path_off) : nullptr;
}

const uint8_t* sig_ents(const CacheState* st, const Sig& s) {
  return s.ents_off ? (st->pool + s.ents_off) : nullptr;
}

const uint8_t* sig_der(const CacheState* st, const Sig& s) {
  return s.der_off ? (st->pool + s.der_off) : nullptr;
}

void put_be32(uint8_t* p, uint32_t v) {
  uint32_t b = __builtin_bswap32(v);
  memcpy(p, &b, 4);
}

void compute_pseudo_hash(const void* data, size_t len, uint8_t out[20]) {
  const auto* bytes = static_cast<const uint8_t*>(data);
  for (int lane = 0; lane < 5; ++lane) {
    uint32_t h = 2166136261u ^ static_cast<uint32_t>(lane * 0x9e3779b9u);
    for (size_t i = 0; i < len; ++i) {
      h ^= static_cast<uint32_t>(bytes[i] + lane);
      h *= 16777619u;
    }
    if (!h) h = 0xa5a55a5au ^ static_cast<uint32_t>(lane + 1);
    memcpy(out + lane * 4, &h, 4);
  }
}

void fallback_ident(const char* guest_path, char* out, size_t cap) {
  out[0] = 0;
  char host[path::kMax];
  if (path::resolve(guest_path, true, host) == 0) {
    const char* slash = strrchr(host, '/');
    if (slash) {
      char plist[path::kMax];
      size_t dir_len = static_cast<size_t>(slash - host);
      if (dir_len + 12 < sizeof plist) {
        memcpy(plist, host, dir_len);
        memcpy(plist + dir_len, "/Info.plist", 12);
        int pfd = open(plist, O_RDONLY | O_CLOEXEC);
        if (pfd >= 0) {
          char buf[8192];
          ssize_t n = read(pfd, buf, sizeof buf - 1);
          close(pfd);
          if (n > 0) {
            buf[n] = 0;
            const char* k = strstr(buf, "<key>CFBundleIdentifier</key>");
            if (k) {
              const char* s = strstr(k, "<string>");
              const char* e = s ? strstr(s + 8, "</string>") : nullptr;
              if (s && e && e > s + 8) {
                size_t len = static_cast<size_t>(e - (s + 8));
                if (len >= cap) len = cap - 1;
                memcpy(out, s + 8, len);
                out[len] = 0;
                return;
              }
            }
          }
        }
      }
    }
  }
  const char* base = strrchr(guest_path, '/');
  snprintf(out, cap, "%s", base ? base + 1 : guest_path);
}

uint8_t* synthesize_superblob(const char* ident, const uint8_t cdhash[20], uint32_t* out_len) {
  uint32_t idlen = static_cast<uint32_t>(strlen(ident)) + 1;
  uint32_t cd_len = 44 + idlen + 20;
  uint32_t total = 20 + cd_len;
  uint8_t* sb = static_cast<uint8_t*>(calloc(1, total));
  if (!sb) { *out_len = 0; return nullptr; }
  put_be32(sb + 0, 0xfade0cc0u);  // CSMAGIC_EMBEDDED_SIGNATURE
  put_be32(sb + 4, total);
  put_be32(sb + 8, 1);            // count
  put_be32(sb + 12, 0);           // CSSLOT_CODEDIRECTORY
  put_be32(sb + 16, 20);          // offset
  uint8_t* cd = sb + 20;
  put_be32(cd + 0, 0xfade0c02u);  // CSMAGIC_CODEDIRECTORY
  put_be32(cd + 4, cd_len);
  put_be32(cd + 8, 0x00020100u);  // version
  put_be32(cd + 12, 0x3u);        // CS_VALID | CS_ADHOC
  put_be32(cd + 16, 44 + idlen);  // hashOffset
  put_be32(cd + 20, 44);          // identOffset
  put_be32(cd + 24, 0);           // nSpecialSlots
  put_be32(cd + 28, 1);           // nCodeSlots
  put_be32(cd + 32, 0x4000u);     // codeLimit
  cd[36] = 20;                    // hashSize
  cd[37] = 1;                     // hashType (SHA1)
  cd[38] = 0;                     // platform
  cd[39] = 14;                    // pageSize (2^14)
  memcpy(cd + 44, ident, idlen);
  memcpy(cd + 44 + idlen, cdhash, 20);
  *out_len = total;
  return sb;
}

uint32_t path_hash(const char* s) {
  uint32_t h = 2166136261u;
  for (const auto* p = reinterpret_cast<const unsigned char*>(s); *p; ++p)
    h = (h ^ *p) * 16777619u;
  return h;
}

// Descriptor handle for reading a binary's signature: either a borrowed self executable
// descriptor (consumes zero fd slots even under EMFILE) or an owned fd closed on scope exit.
struct SigFd {
  int fd = -1;
  bool owned = false;
  int err = 0;
  ~SigFd() {
    if (owned && fd >= 0) close(fd);
  }
  SigFd(int f, bool own, int e) : fd(f), owned(own), err(e) {}
  SigFd(SigFd&& o) noexcept : fd(o.fd), owned(o.owned), err(o.err) {
    o.fd = -1;
    o.owned = false;
  }
  SigFd& operator=(SigFd&& o) noexcept {
    if (this != &o) {
      if (owned && fd >= 0) close(fd);
      fd = o.fd;
      owned = o.owned;
      err = o.err;
      o.fd = -1;
      o.owned = false;
    }
    return *this;
  }
  SigFd(const SigFd&) = delete;
  SigFd& operator=(const SigFd&) = delete;
};

// A descriptor on the file a process runs (img), now that its path names another: for self
// queries borrows img.fd directly (no F_DUPFD, immune to EMFILE); for remote processes uses
// pidfd_getfd or /proc/<pid>/fd/<n>.
SigFd open_image(const proc::ExecImage& img, const FileId& want) {
  if (img.fd < 0 || img.host_pid <= 0) return {-1, false, EBADF};
  if (img.host_pid == getpid()) {
    struct stat st;
    if (fstat(img.fd, &st) != 0) return {-1, false, errno ? errno : EIO};
    if (want.ino != 0 && !(file_id(st) == want)) return {-1, false, ENOENT};
    return {img.fd, false, 0};
  }
  int fd = pidfd::duplicate(img.host_pid, img.fd);
  int open_err = errno;
  if (fd < 0) {
    char p[64];
    path::format_proc_pid_fd(p, sizeof p, img.host_pid, img.fd);
    fd = open(p, O_RDONLY | O_CLOEXEC);
    open_err = errno;
  }
  if (fd < 0) return {-1, false, open_err ? open_err : EIO};
  struct stat st;
  if (fstat(fd, &st) != 0) {
    const int e = errno ? errno : EIO;
    close(fd);
    return {-1, false, e};
  }
  if (want.ino != 0 && !(file_id(st) == want)) {
    close(fd);
    return {-1, false, ENOENT};
  }
  return {fd, true, 0};
}

Sig* find(CacheState* st, uint32_t h, const char* guest_path, const FileId& file) {
  for (int i = 0; i < st->count; ++i) {
    Sig& c = st->slots[i];
    const char* p = sig_path(st, c);
    if (c.hash == h && c.file == file && p && strcmp(p, guest_path) == 0) return &c;
  }
  return nullptr;
}

// Acquires a validated fd for reading `want`. For self queries, borrows img->fd directly
// first so deferred CDHash/BLOB reads still succeed even when the guest fd table is full.
SigFd acquire_sig_fd(const char* guest_path, const proc::ExecImage* img, const FileId& want) {
  if (img && img->fd >= 0 && img->host_pid == getpid()) {
    SigFd self_fd = open_image(*img, want);
    if (self_fd.fd >= 0) return self_fd;
  }
  int open_err = 0;
  char hp[path::kMax];
  if (path::resolve(guest_path, true, hp) == 0) {
    int fd = open(hp, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
      struct stat st;
      if (want.ino == 0 || (fstat(fd, &st) == 0 && file_id(st) == want)) return {fd, true, 0};
      close(fd);
    } else {
      open_err = errno;
    }
  }
  if (img && want.ino) {
    SigFd img_fd = open_image(*img, want);
    if (img_fd.fd >= 0) return img_fd;
    if (!open_err) open_err = img_fd.err;
  }
  return {-1, false, open_err ? open_err : EIO};
}

// The signature of the executable at guest_path, or, given img, of the file a process
// started from it runs (which may since have been replaced at that path). Returns nullptr
// (and sets *err_out to a Linux errno) when the executable cannot be opened, without caching
// the failure so transient errors like EMFILE do not poison subsequent lookups.
Sig* sig_of(const char* guest_path, const proc::ExecImage* img = nullptr, int* err_out = nullptr) {
  if (err_out) *err_out = 0;
  CacheState* cache = ensure_cache();
  const uint32_t h = path_hash(guest_path);
  const FileId ran = img ? FileId{img->dev, img->ino, img->size, img->mtime_ns} : FileId{};
  if (ran.ino)
    if (Sig* c = find(cache, h, guest_path, ran)) return c;
  char hp[path::kMax];
  const bool resolved = path::resolve(guest_path, true, hp) == 0;
  struct stat st;
  FileId now = {};
  if (resolved && stat(hp, &st) == 0) now = file_id(st);
  SigFd sfd(-1, false, 0);
  if (ran.ino && !(ran == now)) {
    sfd = open_image(*img, ran);
    if (sfd.fd >= 0) now = ran;
    else  // answered from the file now at the path, as before images were tracked
      ILOG(kMissing, "csops: %s was replaced, and the old file host pid %d runs cannot be read",
           guest_path, img->host_pid);
  }
  if (sfd.fd < 0) {
    if (now.ino) {
      if (Sig* c = find(cache, h, guest_path, now)) return c;
    }
    if (img && img->fd >= 0 && img->host_pid == getpid() && now.ino) {
      sfd = open_image(*img, now);
    }
    if (sfd.fd < 0 && resolved) {
      int fd = open(hp, O_RDONLY | O_CLOEXEC);
      if (fd >= 0) {
        sfd = SigFd(fd, true, 0);
        if (fstat(fd, &st) == 0) now = file_id(st);
      } else {
        sfd.err = errno;
      }
    }
  }
  if (sfd.fd < 0) {
    if (err_out) *err_out = sfd.err ? sfd.err : (resolved ? EIO : ENOENT);
    return nullptr;
  }
  codesign_parse::ParsedSig tmp{};
  codesign_parse::parse_macho_signature(sfd.fd, &tmp, /*eager_cdhash=*/false,
                                        /*keep_superblob=*/false);
  codesign_parse::normalize_app_identity(guest_path, &tmp);
  const size_t path_len = strlen(guest_path) + 1;
  const size_t need = align8(path_len) + align8(tmp.ents_len) + align8(tmp.der_len);
  const size_t used = cache->pool_used ? align8(cache->pool_used) : 8u;
  if (need <= kPoolCap && used > kPoolCap - need) {
    reset_cache_locked(cache);
  }
  const int idx = cache->next++ % kCache;
  if (cache->count < kCache) ++cache->count;
  Sig& s = cache->slots[idx];
  s = {};
  s.parsed = tmp;
  s.parsed.superblob = nullptr;
  s.parsed.ents = nullptr;
  s.parsed.der = nullptr;
  s.hash = h;
  s.file = now;
  s.path_off = alloc_in_pool(cache, guest_path, path_len);
  if (tmp.ents && tmp.ents_len) {
    s.ents_off = alloc_in_pool(cache, tmp.ents, tmp.ents_len);
    if (!s.ents_off) s.parsed.ents_len = 0;
  }
  if (tmp.der && tmp.der_len) {
    s.der_off = alloc_in_pool(cache, tmp.der, tmp.der_len);
    if (!s.der_off) s.parsed.der_len = 0;
  }
  codesign_parse::free_parsed_sig(&tmp);
  return &s;
}

int copy_token(const void* start, uint32_t length, uint64_t usize, uint64_t uaddr) {
  uint8_t fake[8] = {};
  if (usize < 8) return d::ERANGE_;
  if (!start) return copy_out(uaddr, fake, 8) ? 0 : d::EFAULT_;
  if (usize < length) {
    uint32_t l = __builtin_bswap32(length);
    memcpy(fake + 4, &l, 4);
    if (!copy_out(uaddr, fake, 8)) return d::EFAULT_;
    return d::ERANGE_;
  }
  return copy_out(uaddr, start, length) ? 0 : d::EFAULT_;
}

}  // namespace

void codesign_before_fork() { g_sig_mu.lock(); }

void codesign_after_fork(bool child) {
  if (!child) {
    g_sig_mu.unlock();
    return;
  }
  new (&g_sig_mu) Lock();
  if (g_state && !g_cache_wipe_on_fork) reset_cache_locked(g_state);
}

// The value of an entitlement in a program's signature, read from the XML form
// (<key>NAME</key> followed by the value): "" when the entitlement is absent or false, the
// text of its first string when it is a string or a list of strings, "true" otherwise.
bool entitlement(const char* guest_path, const char* key, char* out, size_t cap) {
  out[0] = 0;
  // Asked of this process's own executable (its exec, its MIG calls): the file it runs.
  proc::ExecImage img;
  char own[path::kMax];
  const bool self = proc::image_of(proc::self_pid(), own, sizeof own, &img) && strcmp(own, guest_path) == 0;
  Hold lock(g_sig_mu);
  const Sig* s = sig_of(guest_path, self ? &img : nullptr);
  if (!s) return false;
  const uint8_t* ents = sig_ents(g_state, *s);
  return codesign_parse::extract_xml_entitlement(ents, s->parsed.ents_len, key, out, cap);
}

// csops(pid, ops, useraddr, usersize) / csops_audittoken(pid, ops, useraddr, usersize, token)
Sys csops(Ctx&, const uint64_t* a, bool with_audit_token) {
  int32_t pid = static_cast<int32_t>(a[0]);
  if (with_audit_token && !pid && a[4] && vm::range_in_guest(a[4], 32)) {
    int32_t tok[8];
    memcpy(tok, reinterpret_cast<const void*>(a[4]), 32);
    pid = tok[5];
  }
  uint32_t ops = static_cast<uint32_t>(a[1]);
  uint64_t uaddr = a[2], usize = a[3];
  int32_t target_pid = pid ? pid : proc::self_pid();

  if (with_audit_token && a[4] != 0) {
    int32_t tok[8] = {};
    if (!copy_in(tok, a[4], sizeof tok)) return Sys::fail(d::EFAULT_);
    if (tok[5] != target_pid || tok[7] != 1) return Sys::fail(d::ESRCH_);
  }

  char gpath[path::kMax];
  proc::ExecImage img;
  if (!proc::image_of(target_pid, gpath, sizeof gpath, &img)) return Sys::fail(d::ESRCH_);
  switch (ops) {
    case 0: {  // STATUS: platform binaries report CS_PLATFORM_BINARY; third-party apps
               // (non-empty developer/App Store/sideload Team ID outside immutable system
               // paths) keep CS_VALID | CS_ENTITLEMENTS_VALIDATED | CS_DYLD_PLATFORM |
               // CS_SIGNED so securityd/tccd still honor their signed entitlements without
               // granting Apple platform-binary privileges.
      uint32_t flags = codesign_parse::kCsBaseFlags | codesign_parse::kCsPlatformBinary;
      if (!codesign_parse::is_system_binary_path(gpath)) {
        Hold lock(g_sig_mu);
        int open_err = 0;
        const Sig* s = sig_of(gpath, &img, &open_err);
        if (!s) return Sys::fail(d::err(open_err ? open_err : EIO));
        flags = codesign_parse::status_flags_for(gpath, s->parsed);
      }
      if (uaddr == 0 && usize == 0) return Sys::ok();
      if (usize < 4) return Sys::fail(d::ERANGE_);
      if (!copy_out(uaddr, &flags, 4)) return Sys::fail(d::EFAULT_);
      return Sys::ok();
    }
    case 5: {  // CDHASH
      if (usize < 20) return Sys::fail(d::ERANGE_);
      uint8_t cdhash[20] = {};
      {
        Hold lock(g_sig_mu);
        int open_err = 0;
        Sig* s = sig_of(gpath, &img, &open_err);
        if (!s && open_err && open_err != ENOENT) return Sys::fail(d::err(open_err));
        if (s && !s->parsed.has_cdhash && s->parsed.cd_pending) {
          SigFd sfd = acquire_sig_fd(gpath, &img, s->file);
          auto res = codesign_parse::ensure_cdhash_status(&s->parsed, sfd.fd);
          if (res == codesign_parse::CdhashResult::kIoError) {
            int e = sfd.fd < 0 ? sfd.err : (errno ? errno : EIO);
            return Sys::fail(d::err(e));
          }
        }
        if (s && s->parsed.has_cdhash) memcpy(cdhash, s->parsed.cdhash, 20);
      }
      if (!copy_out(uaddr, cdhash, 20)) return Sys::fail(d::EFAULT_);
      return Sys::ok();
    }
    case 6: {  // PIDOFFSET: Mach-O slice offset inside a fat binary (off_t)
      if (usize < 8) return Sys::fail(d::ERANGE_);
      uint64_t off = 0;
      {
        Hold lock(g_sig_mu);
        int open_err = 0;
        const Sig* s = sig_of(gpath, &img, &open_err);
        if (!s && open_err && open_err != ENOENT) return Sys::fail(d::err(open_err));
        if (s) off = s->parsed.slice_offset;
      }
      if (!copy_out(uaddr, &off, 8)) return Sys::fail(d::EFAULT_);
      return Sys::ok();
    }
    case 10: {  // BLOB: embedded CS_SuperBlob (0xfade0cc0)
      Hold lock(g_sig_mu);
      int open_err = 0;
      const Sig* s = sig_of(gpath, &img, &open_err);
      if (!s) return Sys::fail(d::err(open_err ? open_err : ENOENT));
      if (s->parsed.superblob_len == 0) return Sys::fail(d::ENOENT_);
      if (usize < 8) return Sys::fail(d::ERANGE_);
      if (usize < s->parsed.superblob_len) {
        uint8_t fake[8] = {};
        uint32_t l = __builtin_bswap32(s->parsed.superblob_len);
        memcpy(fake + 4, &l, 4);
        if (!copy_out(uaddr, fake, 8)) return Sys::fail(d::EFAULT_);
        return Sys::fail(d::ERANGE_);
      }
      SigFd sfd = acquire_sig_fd(gpath, &img, s->file);
      uint8_t* blob = nullptr;
      int io_err = 0;
      bool ok = codesign_parse::read_superblob(sfd.fd, s->parsed, &blob, &io_err);
      if (!ok) {
        int e = sfd.fd < 0 ? sfd.err : (io_err ? io_err : EIO);
        return Sys::fail(d::err(e));
      }
      int e = copy_token(blob, s->parsed.superblob_len, usize, uaddr);
      free(blob);
      return e ? Sys::fail(e) : Sys::ok();
    }
    case 7: case 16: {  // ENTITLEMENTS_BLOB, DER_ENTITLEMENTS_BLOB
      Hold lock(g_sig_mu);
      int open_err = 0;
      const Sig* s = sig_of(gpath, &img, &open_err);
      if (!s) {
        if (open_err && open_err != ENOENT) return Sys::fail(d::err(open_err));
        int e = copy_token(nullptr, 0, usize, uaddr);
        return e ? Sys::fail(e) : Sys::ok();
      }
      int e = ops == 7 ? copy_token(sig_ents(g_state, *s), s->parsed.ents_len, usize, uaddr)
                       : copy_token(sig_der(g_state, *s), s->parsed.der_len, usize, uaddr);
      return e ? Sys::fail(e) : Sys::ok();
    }
    case 11: case 14: {  // IDENTITY, TEAMID
      Hold lock(g_sig_mu);
      int open_err = 0;
      const Sig* s = sig_of(gpath, &img, &open_err);
      if (!s) return Sys::fail(d::err(open_err ? open_err : ENOENT));
      const char* id = ops == 11 ? s->parsed.ident : s->parsed.team;
      if (!id[0]) return Sys::fail(d::ENOENT_);
      if (usize < 8) return Sys::fail(d::ERANGE_);
      uint32_t idlen = static_cast<uint32_t>(strlen(id)) + 1, len = idlen + 8;
      uint8_t fake[8] = {};
      uint32_t l = __builtin_bswap32(len);
      memcpy(fake + 4, &l, 4);
      if (!copy_out(uaddr, fake, 8)) return Sys::fail(d::EFAULT_);
      if (usize < len) return Sys::fail(d::ERANGE_);
      if (!copy_out(uaddr + 8, id, idlen)) return Sys::fail(d::EFAULT_);
      return Sys::ok();
    }
    case 17: {  // VALIDATION_CATEGORY: platform (1) for OS/Apple binaries, development (3)
                // or App Store (4) for third-party binaries carrying a Team ID outside
                // immutable system paths.
      uint32_t cat = codesign_parse::kValidationCategoryPlatform;
      if (!codesign_parse::is_system_binary_path(gpath)) {
        Hold lock(g_sig_mu);
        int open_err = 0;
        const Sig* s = sig_of(gpath, &img, &open_err);
        if (!s) return Sys::fail(d::err(open_err ? open_err : EIO));
        cat = codesign_parse::validation_category_for(gpath, s->parsed);
      }
      if (uaddr == 0 && usize == 0) return Sys::ok();
      if (usize < 4) return Sys::fail(d::ERANGE_);
      if (!copy_out(uaddr, &cat, 4)) return Sys::fail(d::EFAULT_);
      return Sys::ok();
    }
    case 1: case 2: case 3: case 8: case 9: case 12: case 13: case 15:
      return Sys::ok();  // mark/clear operations
    default:
      ILOG(kMissing, "csops op %u", ops);
      return Sys::fail(d::EINVAL_);
  }
}

}  // namespace idroid::trap
