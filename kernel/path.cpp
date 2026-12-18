// SPDX-License-Identifier: GPL-3.0-or-later

#include "path.h"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <string>
#include <string_view>
#include <sys/file.h>
#include <sys/syscall.h>
#include <sys/xattr.h>
#include <cstdlib>

#include <cstring>
#include <sys/stat.h>
#include <unistd.h>

#include "darwin.h"
#include "log.h"

namespace idroid::path {
namespace {

char g_root[kMax];
char g_shm[kMax + 32];
size_t g_root_len;
char g_cwd[kMax] = "/";
// A thread's own working directory (__pthread_chdir, __pthread_fchdir), or empty: the
// process's. Relative paths the thread names are taken from it while it has one.
thread_local std::string t_cwd;

// Appends component c (length n) to the guest path buffer p (length *len).
bool append(char* p, size_t* len, const char* c, size_t n) {
  if (*len + 1 + n + 1 > kMax) return false;
  if (*len == 0 || p[*len - 1] != '/') p[(*len)++] = '/';
  memcpy(p + *len, c, n);
  *len += n;
  p[*len] = 0;
  return true;
}

void pop(char* p, size_t* len) {
  while (*len > 1 && p[*len - 1] != '/') --*len;
  if (*len > 1) --*len;
  p[*len] = 0;
}

bool to_host(const char* guest, char* host) {
  size_t n = strlen(guest);
  if (g_root_len + n + 1 > kMax) return false;
  memcpy(host, g_root, g_root_len);
  memcpy(host + g_root_len, guest, n + 1);
  return true;
}

constexpr size_t kSysCacheSlots = 1024;
struct alignas(64) SysCacheSlot {
  std::atomic_flag busy{};
  bool valid{false};
  uint8_t kind{0};  // 1 = dir, 2 = symlink
  uint16_t klen{0};
  uint16_t tlen{0};
  uint64_t hash{0};
  char key[256];
  char target[256];
};
SysCacheSlot g_sys_cache[kSysCacheSlots];

uint64_t fnv1a(const char* s, size_t n) {
  uint64_t h = 14695981039346656037ull;
  for (size_t i = 0; i < n; ++i) {
    h ^= static_cast<uint8_t>(s[i]);
    h *= 1099511628211ull;
  }
  return h;
}

bool has_prefix(const char* s, size_t len, const char* p, size_t plen) {
  return len >= plen && memcmp(s, p, plen) == 0 && (len == plen || s[plen] == '/');
}

bool is_cacheable_system_prefix(const char* guest, size_t len) {
  if (len < 4 || len >= 256 || guest[0] != '/') return false;
  if (has_prefix(guest, len, "/System", 7)) {
    // is_macos_sealed_guest_path already excludes the writable mounts.
    if (has_prefix(guest, len, "/System/Library/Caches", 22)) return false;
    return true;
  }
  if (has_prefix(guest, len, "/usr", 4)) {
    if (has_prefix(guest, len, "/usr/local", 10)) return false;
    return true;
  }
  return has_prefix(guest, len, "/bin", 4) || has_prefix(guest, len, "/sbin", 5);
}

bool sys_cache_lookup(const char* key, size_t klen, uint64_t h, uint8_t* kind_out,
                      char* target_out, size_t* tlen_out) {
  SysCacheSlot& slot = g_sys_cache[h & (kSysCacheSlots - 1)];
  if (slot.busy.test_and_set(std::memory_order_acquire)) return false;
  bool hit = false;
  if (slot.valid && slot.hash == h && slot.klen == klen && memcmp(slot.key, key, klen) == 0) {
    if (slot.kind == 1) {
      *kind_out = 1;
      hit = true;
    } else if (slot.kind == 2 && slot.tlen < 256) {
      *kind_out = 2;
      if (tlen_out) *tlen_out = slot.tlen;
      memcpy(target_out, slot.target, slot.tlen + 1);
      hit = true;
    }
  }
  slot.busy.clear(std::memory_order_release);
  return hit;
}

void sys_cache_insert(const char* key, size_t klen, uint64_t h, uint8_t kind,
                      const char* target, size_t tlen) {
  if (klen >= 256 || (kind == 2 && tlen >= 256)) return;
  SysCacheSlot& slot = g_sys_cache[h & (kSysCacheSlots - 1)];
  if (slot.busy.test_and_set(std::memory_order_acquire)) return;
  slot.valid = false;
  slot.hash = h;
  slot.klen = static_cast<uint16_t>(klen);
  slot.kind = kind;
  memcpy(slot.key, key, klen + 1);
  if (kind == 2) {
    slot.tlen = static_cast<uint16_t>(tlen);
    memcpy(slot.target, target, tlen + 1);
  } else {
    slot.tlen = 0;
  }
  slot.valid = true;
  slot.busy.clear(std::memory_order_release);
}

}  // namespace

void set_root(const char* r_in) {
  // Absolute: host paths read back from /proc/self/fd are matched against it.
  char abs[kMax];
  const char* r = realpath(r_in, abs) ? abs : r_in;
  g_root_len = strlen(r);
  while (g_root_len > 1 && r[g_root_len - 1] == '/') --g_root_len;
  memcpy(g_root, r, g_root_len);
  g_root[g_root_len] = 0;
  if (!g_shm[0]) snprintf(g_shm, sizeof g_shm, "%s/../.ikernel-shm", g_root);
  for (SysCacheSlot& slot : g_sys_cache) slot.valid = false;
}

const char* root() { return g_root; }
size_t root_len() { return g_root_len; }

void set_shm_parent(const char* dir) {
  char abs[kMax];
  snprintf(g_shm, sizeof g_shm, "%s/.ikernel-shm", realpath(dir, abs) ? abs : dir);
}

const char* shm_dir() { return g_shm; }
const char* cwd() { return t_cwd.empty() ? g_cwd : t_cwd.c_str(); }
const char* process_cwd() { return g_cwd; }

int chdir(const char* guest, bool thread) {
  char host[kMax], resolved[kMax];
  if (int e = resolve(guest, true, host, resolved)) return e;
  struct stat st;
  if (stat(host, &st) != 0) return darwin::err(errno);
  if (!S_ISDIR(st.st_mode)) return darwin::ENOTDIR_;
  if (thread) t_cwd = resolved;
  else strcpy(g_cwd, resolved);
  return 0;
}

void thread_cwd_clear() { t_cwd.clear(); }

void fork_child() {
  // XNU's fdcopy: a child forked by a thread with a directory of its own starts there.
  if (t_cwd.empty()) return;
  strcpy(g_cwd, t_cwd.c_str());
  t_cwd.clear();
}

static int resolve_impl(const char* guest, bool follow_last, char* host_out, char* guest_out,
                        const char* base, bool no_link_anywhere,
                        struct stat* st_out, bool* have_st) {
  if (have_st) *have_st = false;
  if (!guest) return darwin::EFAULT_;
  // pending: the rest of the path still to walk; out: the resolved guest prefix.
  char pending[kMax], out[kMax], link[kMax], tmp[kMax];
  size_t plen = strlen(guest);
  if (plen >= kMax) return darwin::ENAMETOOLONG_;
  if (plen == 0) return darwin::ENOENT_;
  memcpy(pending, guest, plen + 1);
  // "/.nofollow/" (XNU vfs_lookup.c lookup_check_for_resolve_prefix) strips the prefix
  // and sets CN_NOFOLLOW_ANY: any symlink encountered during traversal fails with ELOOP
  // (including the final component when follow_last is true), while calls that do not
  // follow the final component (lstat, unlink, rename, open(O_SYMLINK), ...) still
  // address a final symlink itself. Bare "/.nofollow/" resolves to "/".
  static constexpr char kNoFollow[] = "/.nofollow/";
  bool prefixed = false;
  if (plen >= sizeof kNoFollow - 1 && !memcmp(pending, kNoFollow, sizeof kNoFollow - 1)) {
    memmove(pending + 1, pending + sizeof kNoFollow - 1, plen - (sizeof kNoFollow - 1) + 1);
    pending[0] = '/';
    prefixed = true;
  }
  size_t olen;
  if (guest[0] == '/') {
    out[0] = '/'; out[1] = 0; olen = 1;
  } else {
    const char* b = base ? base : cwd();
    olen = strlen(b);
    memcpy(out, b, olen + 1);
  }
  int links = 0;
  size_t pos = 0;
  while (true) {
    while (pending[pos] == '/') ++pos;
    if (!pending[pos]) break;
    size_t end = pos;
    while (pending[end] && pending[end] != '/') ++end;
    size_t n = end - pos;
    bool last = true;
    for (size_t k = end; pending[k]; ++k)
      if (pending[k] != '/') { last = false; break; }
    // "." and ".." are entries of a directory: what they follow has to be one. A file
    // before them is ENOTDIR, as XNU's namei answers, and one that is not there ENOENT.
    if ((n == 1 && pending[pos] == '.') || (n == 2 && pending[pos] == '.' && pending[pos + 1] == '.')) {
      if (!to_host(out, tmp)) return darwin::ENAMETOOLONG_;
      struct stat st;
      if (lstat(tmp, &st) != 0) return darwin::err(errno);
      if (!S_ISDIR(st.st_mode)) return darwin::ENOTDIR_;
      if (n == 2) pop(out, &olen);
      pos = end;
      continue;
    }
    size_t saved = olen;
    if (!append(out, &olen, pending + pos, n)) return darwin::ENAMETOOLONG_;
    pos = end;
    if (last && !follow_last) break;
    // A lookup that may pass through no link is left to the walk below, which answers it.
    const bool cacheable = !prefixed && !no_link_anywhere && darwin::is_macos_sealed_guest_path(out) &&
                           is_cacheable_system_prefix(out, olen);
    uint64_t ch = 0;
    ssize_t ln = 0;
    if (cacheable) {
      ch = fnv1a(out, olen);
      uint8_t ckind = 0;
      size_t clen = 0;
      if (sys_cache_lookup(out, olen, ch, &ckind, link, &clen)) {
        if (ckind == 1 && !last) continue;
        if (ckind == 2) {
          ln = static_cast<ssize_t>(clen);
          goto follow_link;
        }
      }
    }
    if (!to_host(out, tmp)) return darwin::ENAMETOOLONG_;
    struct stat st;
    if (lstat(tmp, &st) != 0) continue;
    if (!S_ISLNK(st.st_mode)) {
      if (cacheable && !last && S_ISDIR(st.st_mode)) sys_cache_insert(out, olen, ch, 1, nullptr, 0);
      if (last && follow_last && st_out && have_st) {
        *st_out = st;
        *have_st = true;
      }
      continue;
    }
    // A lookup that may not pass through a link at all stops at the first one it meets in
    // the middle of the path, the way XNU's namei answers FSOPT_NOFOLLOW_ANY. A path
    // under "/.nofollow/" (that prefix taken off above) passes through none: that is
    // XNU's own rule (vfs_lookup.c), and the one main's resolver keeps as well.
    if (prefixed || no_link_anywhere || ++links > 32) return darwin::ELOOP_;
    ln = readlink(tmp, link, sizeof link - 1);
    if (ln <= 0) continue;
    link[ln] = 0;
    if (cacheable) sys_cache_insert(out, olen, ch, 2, link, static_cast<size_t>(ln));
    goto do_rewrite;
  follow_link:
    if (prefixed || no_link_anywhere || ++links > 32) return darwin::ELOOP_;
  do_rewrite:
    // New pending = link target + rest of the old pending.
    size_t rest = strlen(pending + pos);
    if (static_cast<size_t>(ln) + rest + 1 >= kMax) return darwin::ENAMETOOLONG_;
    memmove(pending + ln, pending + pos, rest + 1);
    memcpy(pending, link, ln);
    pos = 0;
    if (link[0] == '/') { out[0] = '/'; out[1] = 0; olen = 1; }
    else { olen = saved; out[olen] = 0; if (olen == 0) { out[0] = '/'; out[1] = 0; olen = 1; } }
  }
  if (guest_out) memcpy(guest_out, out, olen + 1);
  // Device nodes are the host's (null, zero, random, urandom, tty, ...).
  if (strncmp(out, "/dev/", 5) == 0 && olen < kMax) {
    if (have_st) *have_st = false;
    // Darwin names a PTY slave /dev/ttysNNN; the host's is /dev/pts/N.
    // (The master, /dev/ptmx, and a slave named /dev/pts/N already pass
    // through unchanged.) The guest name stays /dev/ttysNNN.
    if (strncmp(out, "/dev/ttys", 9) == 0 && out[9]) {
      unsigned ptn = 0;
      bool digits = true;
      for (const char* p = out + 9; *p; ++p) {
        if (*p < '0' || *p > '9' || ptn > 1000000u) { digits = false; break; }
        ptn = ptn * 10 + static_cast<unsigned>(*p - '0');
      }
      if (digits) {
        snprintf(host_out, kMax, "/dev/pts/%u", ptn);
        return 0;
      }
    }
    memcpy(host_out, out, olen + 1);
    return 0;
  }
  if (!to_host(out, host_out)) return darwin::ENAMETOOLONG_;
  ILOG(kPath, "path %s -> %s", guest, host_out);
  return 0;
}

int resolve(const char* guest, bool follow_last, char* host_out, char* guest_out,
            const char* base, bool no_link_anywhere) {
  return resolve_impl(guest, follow_last, host_out, guest_out, base, no_link_anywhere,
                      nullptr, nullptr);
}

int resolve_stat(const char* guest, bool follow_last, char* host_out, struct stat* st_out,
                 bool* have_st, const char* base) {
  return resolve_impl(guest, follow_last, host_out, nullptr, base, false, st_out, have_st);
}

namespace {

const char* webkit_cache_dir(const char* guest) {
  if (const char* c = strstr(guest, "/NetworkCache/")) return c;
  return strstr(guest, "/WebKitCache/");
}

bool network_cache_link(const char* src, const char* dst) {
  const char* cache = webkit_cache_dir(src + g_root_len);
  const char* blobs = cache ? strstr(cache, "/Blobs/") : nullptr;
  if (!blobs || strncmp(src, dst, blobs - src)) return false;
  std::string_view record(dst + (blobs - src));
  return record.starts_with("/Records/") && record.ends_with("-blob");
}

// WebKit counts each immutable body once via Blobs and deletes it when only
// that name remains. Android can deny hard links, so give the hash and records
// aliases to one file outside WebKit's non-recursive scan of Blobs.
int publish_blob(int fd, const char* src, const char* dst) {
  std::string body = src;
  uint32_t links = 1;
  if (body.find("/Blobs/.idroid/") != std::string::npos) {
    if (fgetxattr(fd, darwin::kBlobLinks, &links, sizeof links) != sizeof links) return EIO;
  } else {
    struct stat st;
    if (fstat(fd, &st)) return errno;
    if (!S_ISREG(st.st_mode) || st.st_nlink != 1) return EACCES;
    std::string parent = body.substr(0, body.rfind('/') + 1);
    std::string dir = parent + ".idroid";
    std::string target = ".idroid/" + std::to_string(st.st_ino);
    body = parent + target;
    if (mkdir(dir.c_str(), 0700) && errno != EEXIST) return errno;
    if (lstat(dir.c_str(), &st) || !S_ISDIR(st.st_mode)) return ENOTDIR;
    if (fsetxattr(fd, darwin::kBlobLinks, &links, sizeof links, 0)) return errno;
    // Exchange the file and its alias without a window where the hash is missing.
    if (symlink(target.c_str(), body.c_str())) return errno;
    if (syscall(SYS_renameat2, AT_FDCWD, src, AT_FDCWD, body.c_str(), 2 /*RENAME_EXCHANGE*/)) {
      int error = errno;
      unlink(body.c_str());
      return error;
    }
  }
  if (symlink(body.c_str() + g_root_len, dst)) return errno;
  ++links;
  if (!fsetxattr(fd, darwin::kBlobLinks, &links, sizeof links, 0)) return 0;
  int error = errno;
  unlink(dst);
  return error;
}

}  // namespace

bool jb_rootless_path(const char* p) {
  if (!g_root_len || strncmp(p, g_root, g_root_len) || p[g_root_len] != '/') return false;
  const char* rel = p + g_root_len;
  return strncmp(rel, "/private/var/jb", 15) == 0 && (rel[15] == 0 || rel[15] == '/');
}

// Android SELinux denies file:link on app_data_file (EACCES), which breaks dpkg's status-old and
// .dpkg-tmp backup hard links under /private/var/jb. Materialize an atomic sibling copy with
// preserved guest owner/mode and publish via RENAME_NOREPLACE so EEXIST semantics stay intact.
int copy_jb_link(const char* src, const char* dst) {
  struct stat dst_st;
  if (lstat(dst, &dst_st) == 0) return EEXIST;
  struct stat st;
  if (lstat(src, &st) != 0) return errno;
  if (!S_ISREG(st.st_mode) && !S_ISLNK(st.st_mode)) return EPERM;

  static std::atomic<uint64_t> seq{0};
  const char* slash = strrchr(dst, '/');
  std::string dir = slash ? std::string(dst, static_cast<size_t>(slash - dst + 1)) : std::string();
  char suffix[64];
  snprintf(suffix, sizeof suffix, ".idroid-link-%d-%llu",
           static_cast<int>(syscall(SYS_gettid)),
           static_cast<unsigned long long>(seq.fetch_add(1, std::memory_order_relaxed)));
  std::string tmp = dir + suffix;

  if (S_ISLNK(st.st_mode)) {
    char target[kMax];
    ssize_t len = readlink(src, target, sizeof target - 1);
    if (len < 0) return errno;
    target[len] = '\0';
    if (symlink(target, tmp.c_str()) != 0) return errno;
    if (syscall(SYS_renameat2, AT_FDCWD, tmp.c_str(), AT_FDCWD, dst, 1u /*RENAME_NOREPLACE*/) != 0) {
      int e = errno;
      unlink(tmp.c_str());
      return e;
    }
    return 0;
  }

  darwin::apply_guest_mode(st, src, -1, false);
  int in = open(src, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (in < 0) return errno;
  int out = open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  if (out < 0) {
    int e = errno;
    close(in);
    return e;
  }
  char buf[65536];
  int copy_err = 0;
  for (;;) {
    ssize_t n = read(in, buf, sizeof buf);
    if (n < 0) {
      if (errno == EINTR) continue;
      copy_err = errno;
      break;
    }
    if (n == 0) break;
    for (ssize_t w = 0; w < n;) {
      ssize_t k = write(out, buf + w, static_cast<size_t>(n - w));
      if (k < 0) {
        if (errno == EINTR) continue;
        copy_err = errno;
        break;
      }
      w += k;
    }
    if (copy_err) break;
  }
  close(in);
  if (!copy_err) {
    (void)darwin::set_owner(tmp.c_str(), out, st.st_uid, st.st_gid, false, true);
    (void)darwin::set_guest_mode(tmp.c_str(), out, st.st_mode & 07777, false);
  }
  if (close(out) != 0 && !copy_err) copy_err = errno;
  if (copy_err) {
    unlink(tmp.c_str());
    return copy_err;
  }
  if (syscall(SYS_renameat2, AT_FDCWD, tmp.c_str(), AT_FDCWD, dst, 1u /*RENAME_NOREPLACE*/) != 0) {
    int e = errno;
    unlink(tmp.c_str());
    return e;
  }
  return 0;
}

int link_fallback(const char* src, const char* dst, int error) {
  if (error != EACCES && error != EPERM) return error;
  if (strncmp(src, g_root, g_root_len) || src[g_root_len] != '/') return error;
  if (network_cache_link(src, dst)) {
    struct stat st;
    if (!lstat(dst, &st)) return EEXIST;
    int fd = open(src, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return errno;
    error = flock(fd, LOCK_EX) ? errno : publish_blob(fd, src, dst);
    close(fd);
    return error;
  }
  if (jb_rootless_path(src) && jb_rootless_path(dst)) {
    return copy_jb_link(src, dst);
  }
  return error;
}

int unlink_file(const char* name) {
  if (strncmp(name, g_root, g_root_len) || name[g_root_len] != '/' ||
      !webkit_cache_dir(name + g_root_len) ||
      (!strstr(name + g_root_len, "/Blobs/") && !std::string_view(name).ends_with("-blob")))
    return unlink(name);
  char body[kMax];
  if (resolve(name + g_root_len, true, body) || !strcmp(body, name)) return unlink(name);
  const char* backing = strstr(body, "/Blobs/.idroid/");
  if (!backing || strncmp(body, name, backing - body)) return unlink(name);
  int fd = open(body, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  if (fd < 0) return errno == ENOENT ? unlink(name) : -1;
  uint32_t links;
  int error = 0;
  if (flock(fd, LOCK_EX)) error = errno;
  else if (fgetxattr(fd, darwin::kBlobLinks, &links, sizeof links) != sizeof links || !links) {
    error = unlink(name) ? errno : 0;
  } else {
    --links;
    if (fsetxattr(fd, darwin::kBlobLinks, &links, sizeof links, 0)) error = errno;
    else if (unlink(name)) {
      error = errno;
      ++links;
      fsetxattr(fd, darwin::kBlobLinks, &links, sizeof links, 0);
    } else if (!links && unlink(body)) error = errno;
  }
  close(fd);
  if (!error) return 0;
  errno = error;
  return -1;
}

}  // namespace idroid::path
