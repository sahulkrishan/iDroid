// SPDX-License-Identifier: GPL-3.0-or-later

#include "darwin.h"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <unistd.h>

#include "path.h"

namespace idroid::darwin {

int err(int e) {
  if (e >= 1 && e <= 34 && e != 11) return e;
  switch (e) {
    case EAGAIN: return EAGAIN_;
    case EDEADLK: return EDEADLK_;
    case ENAMETOOLONG: return ENAMETOOLONG_;
    case ENOLCK: return ENOLCK_;
    case ENOSYS: return ENOSYS_;
    case ENOTEMPTY: return ENOTEMPTY_;
    case ELOOP: return ELOOP_;
    case ENOMSG: return 91;
    case EIDRM: return 90;
    case ENODATA: return ENOATTR_;
    case ETIME: return 101;
    case EPROTO: return 100;
    case EBADMSG: return 94;
    case EOVERFLOW: return EOVERFLOW_;
    case EILSEQ: return 92;
    case ENOTSOCK: return ENOTSOCK_;
    case EDESTADDRREQ: return 39;
    case EMSGSIZE: return 40;
    case EPROTOTYPE: return 41;
    case ENOPROTOOPT: return ENOPROTOOPT_;
    case EPROTONOSUPPORT: return EPROTONOSUPPORT_;
    case ESOCKTNOSUPPORT: return 44;
    case EOPNOTSUPP: return ENOTSUP_;
    case EPFNOSUPPORT: return 46;
    case EAFNOSUPPORT: return EAFNOSUPPORT_;
    case EADDRINUSE: return 48;
    case EADDRNOTAVAIL: return 49;
    case ENETDOWN: return 50;
    case ENETUNREACH: return 51;
    case ENETRESET: return 52;
    case ECONNABORTED: return 53;
    case ECONNRESET: return 54;
    case ENOBUFS: return 55;
    case EISCONN: return 56;
    case ENOTCONN: return 57;
    case ESHUTDOWN: return 58;
    case ETOOMANYREFS: return 59;
    case ETIMEDOUT: return ETIMEDOUT_;
    case ECONNREFUSED: return ECONNREFUSED_;
    case EHOSTDOWN: return 64;
    case EHOSTUNREACH: return 65;
    case EALREADY: return EALREADY_;
    case EINPROGRESS: return EINPROGRESS_;
    case ESTALE: return 70;
    case EDQUOT: return 69;
    case ECANCELED: return ECANCELED_;
    case EOWNERDEAD: return EOWNERDEAD_;
    case ENOTRECOVERABLE: return 104;
    default: return EIO_;
  }
}

int open_flags_to_linux(int d, const char* host_path) {
  int l = d & O_ACCMODE_;
  if (d & O_NONBLOCK_) l |= O_NONBLOCK;
  if (d & O_APPEND_) l |= O_APPEND;
  if (d & O_NOFOLLOW_) l |= O_NOFOLLOW;
  if (d & O_CREAT_) l |= O_CREAT;
  if (d & O_TRUNC_) l |= O_TRUNC;
  if (d & O_EXCL_) l |= O_EXCL;
  if (d & O_NOCTTY_) l |= O_NOCTTY;
  if (d & O_DIRECTORY_) l |= O_DIRECTORY;
  if (d & O_DSYNC_) l |= O_DSYNC;
  if (d & O_CLOEXEC_) l |= O_CLOEXEC;
  if (d & O_SYMLINK_) {
    // O_SYMLINK opens regular files normally. O_PATH would make fremovexattr
    // fail with EBADF when BrowserEngineKit marks a completed download syncable.
    // Keep O_NOFOLLOW even if a link replaces the file between lstat and open.
    l |= O_NOFOLLOW;
    struct stat st;
    if (!host_path || lstat(host_path, &st) != 0 || !S_ISREG(st.st_mode)) l |= O_PATH;
  }
  return l;
}

int32_t dev_from_linux(uint64_t dev) {
  // Linux: the major in bits 8..19, the minor in bits 0..7 and 20..31.
  uint32_t major = static_cast<uint32_t>((dev >> 8) & 0xfff);
  uint32_t minor = static_cast<uint32_t>((dev & 0xff) | ((dev >> 12) & 0xfff00));
  // Darwin keeps 8 bits of major and 24 of minor; no device here has a major over 255.
  return static_cast<int32_t>(((major & 0xff) << 24) | (minor & 0xffffff));
}

void rusage_from_linux(const struct ::rusage& in, void* out) {
  struct ::rusage r = in;
  r.ru_maxrss *= 1024;
  static_assert(sizeof r == 144, "Darwin's struct rusage is 144 bytes");
  memcpy(out, &r, sizeof r);
}

void stat_from_linux(const struct ::stat& s, stat64_* o) {
  *o = {};
  o->dev = static_cast<int32_t>(s.st_dev);
  o->mode = static_cast<uint16_t>(s.st_mode);
  o->nlink = static_cast<uint16_t>(s.st_nlink);
  o->ino = s.st_ino;
  // The guest owner (apply_guest_mode), not the host's.
  o->uid = s.st_uid;
  o->gid = s.st_gid;
  o->rdev = dev_from_linux(s.st_rdev);
  o->atime = {s.st_atim.tv_sec, s.st_atim.tv_nsec};
  o->mtime = {s.st_mtim.tv_sec, s.st_mtim.tv_nsec};
  o->ctime = {s.st_ctim.tv_sec, s.st_ctim.tv_nsec};
  o->birthtime = o->ctime;
  o->size = s.st_size;
  o->blocks = s.st_blocks;
  o->blksize = static_cast<int32_t>(s.st_blksize);
}


int set_guest_mode(const char* host_path, int fd, uint32_t mode, bool follow) {
  if (host_path ? is_read_only_host_path(host_path) : is_read_only_fd(fd)) return EROFS_;
  struct ::stat st;
  int r = fd >= 0 ? fstat(fd, &st) : (follow ? stat(host_path, &st) : lstat(host_path, &st));
  if (r != 0) return err(errno);
  if (S_ISLNK(st.st_mode)) return 0;  // symlink modes do not matter on Linux
  uint32_t perms = mode & 07777;
  uint32_t host_perms = (perms & 0777) | (S_ISDIR(st.st_mode) ? 0700 : 0600);
  r = fd >= 0 ? fchmod(fd, host_perms) : chmod(host_path, host_perms);
  if (r != 0) return err(errno);
  uint16_t v = static_cast<uint16_t>(perms);
  if (host_perms != perms) {
    if (fd >= 0) fsetxattr(fd, kModeAttr, &v, 2, 0);
    else setxattr(host_path, kModeAttr, &v, 2, 0);
  } else {
    if (fd >= 0) fremovexattr(fd, kModeAttr);
    else removexattr(host_path, kModeAttr);
  }
  return 0;
}

constexpr const char* kOwnerAttr = "user.idroid.owner";
constexpr const char* kFlagsAttr = "user.idroid.flags";
constexpr const char* kDocumentAttr = "user.idroid.docid";

// Files on the immutable System volume or /dev default to root:wheel and normally carry no
// user.idroid.* xattrs. Set-ID firmware files are the exception: extraction records their
// APFS owner/group so exec does not collapse a nonzero setgid group to wheel. Skipping the
// owner query for ordinary immutable paths avoids xattr syscalls during scans.
bool is_immutable_system_path(const char* host_path) {
  if (!host_path) return false;
  if (strncmp(host_path, "/dev/", 5) == 0 || strcmp(host_path, "/dev") == 0) return true;
  const char* root = path::root();
  size_t rl = path::root_len();
  if (!rl || strncmp(host_path, root, rl) != 0) return false;
  const char* rel = host_path + rl;
  if (rel[0] != '/') return false;
  auto match = [&](const char* prefix, size_t n) {
    return strncmp(rel, prefix, n) == 0 && (rel[n] == 0 || rel[n] == '/');
  };
  // /usr/local holds guest-installed programs and tests. Their recorded ownership,
  // modes and flags must remain visible even though the rest of /usr is firmware.
  if (match("/usr/local", 10)) return false;
  // /Applications is a writable user tree on the Mac, as are the Data and
  // Hardware volumes mounted below /System. Keep their recorded metadata.
  if (g_macos_ssv) return is_macos_sealed_guest_path(rel);
  return match("/System", 7) || match("/Applications", 13) || match("/usr", 4) ||
         match("/bin", 4) || match("/sbin", 5);
}

// An inode can be reused immediately after unlink. A new document must
// never inherit the old one's revision history. Allocate IDs only when
// tracking starts, under a lock shared even between independent boots of
// the same tree. A gap after an interrupted allocation is harmless.
static int new_document_id(uint32_t* document) {
  constexpr const char* last = "user.idroid.lastdocid";
  int root = open(path::root(), O_RDONLY | O_CLOEXEC | O_DIRECTORY);
  if (root < 0) return err(errno);
  int e = 0;
  // Avoid waiting indefinitely for a guest that has itself locked "/".
  for (int tries = 0; flock(root, LOCK_EX | LOCK_NB); ++tries) {
    if (errno != EWOULDBLOCK || tries == 16) { e = err(errno); break; }
    usleep(1000);
  }
  if (!e) {
    uint32_t id = 0;
    ssize_t n = fgetxattr(root, last, &id, sizeof id);
    if (n < 0 && errno != ENODATA) e = err(errno);
    else if (n >= 0 && n != sizeof id) e = EIO_;
    else if (id == UINT32_MAX) e = ENOSPC_;
    else {
      ++id;
      if (fsetxattr(root, last, &id, sizeof id, 0)) e = err(errno);
      else *document = id;
    }
  }
  close(root);
  return e;
}

// A four-byte value is the original flags format. Keep a tracked ID in
// the same xattr as its flag so a failed write cannot publish half a pair.
struct FileFlags {
  uint32_t flags, id;
};

// During replacement either process can die at any instruction, including
// after renameat2 returned but before the first cleanup write. The host
// rename is the commit point. Only singly linked files are staged.
struct SaveFlags {
  FileFlags before, after;
  uint64_t dev, parent;
  char name[256];
};

static int save_name(const char* proc, SaveFlags& record) {
  char file[4096];
  ssize_t n = readlink(proc, file, sizeof file);
  if (n < 0) return err(errno);
  if (n == sizeof file) return ENAMETOOLONG_;
  file[n] = 0;
  char* slash = strrchr(file, '/');
  if (!slash || strlen(slash + 1) >= sizeof record.name) return EIO_;
  strcpy(record.name, slash + 1);
  slash[1] = 0;
  struct ::stat parent;
  if (stat(file, &parent)) return err(errno);
  record.dev = parent.st_dev;
  record.parent = parent.st_ino;
  return 0;
}

int stage_guest_flags(const char* proc, uint32_t flags, uint32_t id, uint32_t next) {
  SaveFlags record{};
  record.before = {flags, id};
  record.after = {next ? flags | UF_TRACKED_ : flags & ~UF_TRACKED_, next};
  if (int e = save_name(proc, record)) return e;
  return setxattr(proc, kFlagsAttr, &record, sizeof record, 0) ? err(errno) : 0;
}

static int write_flags(const char* host_path, int fd, bool follow, FileFlags value) {
  size_t size = value.id ? sizeof value : sizeof value.flags;
  int r = fd >= 0 ? fsetxattr(fd, kFlagsAttr, &value, size, 0)
                  : follow ? setxattr(host_path, kFlagsAttr, &value, size, 0)
                           : lsetxattr(host_path, kFlagsAttr, &value, size, 0);
  if (r != 0 && (g_macos_ssv || (errno != ENOTSUP && errno != EOPNOTSUPP))) return err(errno);
  return 0;
}

int compare_guest_flags(const char* file, uint32_t uid, uint32_t owner, uint32_t expected,
                        uint32_t desired, uint32_t* actual) {
  if (int e = read_guest_flags(file, -1, true, actual, nullptr)) return e;
  if (uid && (uid != owner || ((desired ^ *actual) & 0xffff0000u))) return EPERM_;
  if (*actual != expected) return 0;
  if (*actual == desired && !(g_macos_ssv && (desired & UF_TRACKED_))) return 0;
  return set_guest_flags(file, -1, desired);
}

int set_guest_flags(const char* host_path, int fd, uint32_t flags, bool follow) {
  if (host_path ? is_read_only_host_path(host_path) : is_read_only_fd(fd)) return EROFS_;
  struct ::stat st;
  int r = fd >= 0 ? fstat(fd, &st) : (follow ? stat(host_path, &st) : lstat(host_path, &st));
  if (r != 0) return err(errno);
  if (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)) return 0;
  uint32_t document = 0;
  if (g_macos_ssv && (flags & UF_TRACKED_)) {
    uint32_t before;
    if (int e = read_guest_flags(host_path, fd, follow, &before, &document)) return e;
    if (!document) {
      if (int e = new_document_id(&document)) return e;
    } else if (flags == before) return 0;
  }
  if (flags == 0 && !g_macos_ssv) {
    if (fd >= 0) fremovexattr(fd, kFlagsAttr);
    else if (follow) removexattr(host_path, kFlagsAttr);
    else lremovexattr(host_path, kFlagsAttr);
    return 0;
  }
  return write_flags(host_path, fd, follow, {flags, document});
}

namespace {
constexpr const char* kCrtimeAttr = "user.idroid.crtime";
}

// Where no creation time is kept: on a macOS guest the sealed System volume only (its
// /Applications, Data and Hardware are writable), on iOS the immutable trees.
static bool crtime_never_kept(const char* host_path) {
  return g_macos_ssv ? is_macos_sealed_host_path(host_path) : is_immutable_system_path(host_path);
}

// The name the policy goes by: host_path, or the file's own name where that is a
// /proc/self/fd/N name (setattrlist's) or where only the descriptor is given.
static const char* crtime_policy_path(const char* host_path, int fd, char* buf, size_t len) {
  char proc[32];
  const char* link = nullptr;
  if (host_path && strncmp(host_path, "/proc/self/fd/", 14) == 0) {
    link = host_path;
  } else if (!host_path && fd >= 0) {
    path::format_proc_self_fd(proc, sizeof proc, fd);
    link = proc;
  }
  if (!link) return host_path;
  ssize_t n = readlink(link, buf, len - 1);
  if (n <= 0) return host_path;
  buf[n] = 0;
  return buf;
}

int set_guest_crtime(const char* host_path, int fd, int64_t sec, int64_t nsec, bool follow) {
  if (host_path ? is_macos_sealed_host_path(host_path) : is_macos_sealed_fd(fd)) return EROFS_;
  // Not written where get_guest_crtime never looks (iOS's immutable trees).
  char name[4096];
  if (const char* p = crtime_policy_path(host_path, fd, name, sizeof name); p && crtime_never_kept(p)) return 0;
  struct ::stat st;
  int r = fd >= 0 ? fstat(fd, &st) : (follow ? stat(host_path, &st) : lstat(host_path, &st));
  if (r != 0) return err(errno);
  // user.* xattrs only on regular files and directories (set_guest_flags).
  if (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)) return 0;
  int64_t v[2] = {sec, nsec};
  r = fd >= 0 ? fsetxattr(fd, kCrtimeAttr, v, sizeof v, 0)
              : (follow ? setxattr(host_path, kCrtimeAttr, v, sizeof v, 0)
                        : lsetxattr(host_path, kCrtimeAttr, v, sizeof v, 0));
  if (r != 0 && errno != ENOTSUP && errno != EOPNOTSUPP) return err(errno);
  return 0;
}

bool get_guest_crtime(const char* host_path, int fd, bool follow, int64_t* sec, int64_t* nsec) {
  // The policy goes by the name (the descriptor's, where only it is given); the value is read
  // from the descriptor where there is one, so that a file unlinked or renamed since keeps its.
  char name[4096];
  const char* p = crtime_policy_path(host_path, fd, name, sizeof name);
  if (!p && fd < 0) return false;
  if (p && crtime_never_kept(p)) return false;  // no xattr lookups there
  int64_t v[2];
  ssize_t n;
  if (fd >= 0) {
    n = fgetxattr(fd, kCrtimeAttr, v, sizeof v);
    // An O_PATH descriptor has no xattrs of its own (EBADF): its /proc/self/fd/N name leads
    // to the same open file. The descriptor's own type decides, not follow: O_SYMLINK opens a
    // directory as O_PATH too, and only a link (which carries no user.* xattr) is skipped.
    struct ::stat st;
    if (n < 0 && errno == EBADF && fstat(fd, &st) == 0 && !S_ISLNK(st.st_mode)) {
      char proc[32];
      path::format_proc_self_fd(proc, sizeof proc, fd);
      n = getxattr(proc, kCrtimeAttr, v, sizeof v);
    }
  } else {
    n = follow ? getxattr(host_path, kCrtimeAttr, v, sizeof v) : lgetxattr(host_path, kCrtimeAttr, v, sizeof v);
  }
  if (n != static_cast<ssize_t>(sizeof v)) return false;
  *sec = v[0];
  *nsec = v[1];
  return true;
}

void lower_guest_crtime(const char* host_path, int fd, const struct ::timespec& old_ctime, bool follow) {
  struct ::stat st;
  int r = fd >= 0 ? fstat(fd, &st) : (follow ? stat(host_path, &st) : lstat(host_path, &st));
  if (r != 0 || (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode))) return;
  int64_t sec, nsec;
  if (!get_guest_crtime(host_path, fd, follow, &sec, &nsec)) {
    sec = old_ctime.tv_sec;  // what was reported until now (the change time)
    nsec = old_ctime.tv_nsec;
  }
  if (st.st_mtim.tv_sec < sec || (st.st_mtim.tv_sec == sec && st.st_mtim.tv_nsec < nsec))
    set_guest_crtime(host_path, fd, st.st_mtim.tv_sec, st.st_mtim.tv_nsec, follow);
}

bool g_macos_ssv = false;

bool is_macos_sealed_guest_path(const char* guest_path) {
  if (!g_macos_ssv || !guest_path) return false;
  auto pfx = [&](const char* s, size_t len) {
    return strncmp(guest_path, s, len) == 0 && (guest_path[len] == 0 || guest_path[len] == '/');
  };
  return (pfx("/System", 7) && !pfx("/System/Volumes/Data", 20) &&
          !pfx("/System/Volumes/Hardware", 24)) ||
         pfx("/usr", 4) || pfx("/bin", 4) || pfx("/sbin", 5);
}

bool is_macos_sealed_host_path(const char* host_path) {
  if (!g_macos_ssv || !host_path) return false;
  const char* root = path::root();
  size_t rl = path::root_len();
  if (!rl || strncmp(host_path, root, rl) != 0) return false;
  const char* rel = host_path + rl;
  return rel[0] == '/' && is_macos_sealed_guest_path(rel);
}

bool is_macos_sealed_fd(int fd) {
  if (!g_macos_ssv || fd < 0) return false;
  char proc[32], buf[4096];
  path::format_proc_self_fd(proc, sizeof proc, fd);
  ssize_t n = readlink(proc, buf, sizeof buf - 1);
  if (n <= 0) return false;
  buf[n] = 0;
  return is_macos_sealed_host_path(buf);
}

bool (*g_read_only_folders)() = nullptr;
bool (*g_on_attached_volume)(const char* host_path) = nullptr;

bool is_read_only_host_path(const char* host_path) {
  return host_path && (is_macos_sealed_host_path(host_path) ||
                       (g_on_attached_volume && g_on_attached_volume(host_path)));
}

namespace {
// Whether fd's file is on an attached volume. Out of line: its path buffer would otherwise
// be in the frame of every caller of is_read_only_fd (set_guest_mode, under clonefile's deep
// recursion on the signal stack, among them).
[[gnu::noinline]] bool fd_on_attached_volume(int fd) {
  char proc[32], buf[4096];
  snprintf(proc, sizeof proc, "/proc/self/fd/%d", fd);
  ssize_t n = readlink(proc, buf, sizeof buf - 1);
  if (n <= 0) return false;
  buf[n] = 0;
  return g_on_attached_volume(buf);
}
}  // namespace

bool is_read_only_fd(int fd) {
  if (fd < 0) return false;
  if (is_macos_sealed_fd(fd)) return true;
  // Only while a volume is attached or an attach's or eject's hidden folder may be there.
  if (!g_read_only_folders || !g_on_attached_volume || !g_read_only_folders()) return false;
  return fd_on_attached_volume(fd);
}

int read_guest_flags(const char* host_path, int fd, bool follow, uint32_t* flags,
                     uint32_t* document, bool finish, bool* readable) {
  if (readable) *readable = true;
  *flags = 0;
  if (document) *document = 0;
  char fd_buf[4096], proc[32];
  const char* p = host_path;
  if (fd >= 0) {
    path::format_proc_self_fd(proc, sizeof proc, fd);
    if (!p) {
      ssize_t n = readlink(proc, fd_buf, sizeof fd_buf - 1);
      if (n > 0) {
        fd_buf[n] = 0;
        p = fd_buf;
      }
    }
  }
  if (p && is_macos_sealed_host_path(p)) {
    *flags = 0x00080000u;  // SF_RESTRICTED
    return 0;
  }
  if (p && is_immutable_system_path(p)) return 0;
  auto read = [&](const char* key, void* data, size_t size) -> ssize_t {
    if (fd < 0) return follow ? getxattr(host_path, key, data, size) : lgetxattr(host_path, key, data, size);
    ssize_t n = fgetxattr(fd, key, data, size);
    if (n >= 0 || errno != EBADF) return n;
    // O_PATH pins the inode but cannot read xattrs directly.
    struct ::stat st;
    if (fstat(fd, &st)) return -1;
    if (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode)) return getxattr(proc, key, data, size);
    errno = ENODATA;
    return -1;
  };
  SaveFlags record;
  ssize_t n = read(kFlagsAttr, &record, sizeof record);
  if (n < 0 && errno == EACCES && finish && fd >= 0) {
    // The parent can permit unlink or rename even when umask left the
    // file write-only. Linux can list the keys without reading values.
    // Never treat a failed listing or an unreadable save as untracked.
    char names[4096];
    ssize_t bytes = listxattr(proc, names, sizeof names);
    if (bytes < 0) return err(errno);
    for (const char* key = names; key < names + bytes; key += strlen(key) + 1)
      if (!strcmp(key, kFlagsAttr)) return EACCES_;
    // Absence permits a move or unlink, but a new record would be unreadable.
    if (readable) *readable = false;
    return 0;
  }
  if (n < 0) return errno == ENODATA ? 0 : err(errno);
  if (n == sizeof(uint32_t)) {
    *flags = record.before.flags;
    // Legacy Data trees can have a separate ID, or only UF_TRACKED.
    if (!document || !g_macos_ssv || !(*flags & UF_TRACKED_)) return 0;
    uint32_t old;
    n = read(kDocumentAttr, &old, sizeof old);
    if (n < 0) return errno == ENODATA ? 0 : err(errno);
    if (n != sizeof old || !old) return EIO_;
    *document = old;
    return 0;
  }
  bool staged = n == sizeof record;
  if (!staged && n != sizeof(FileFlags)) return EIO_;
  FileFlags value = record.before;
  if (staged) {
    // Resolve by the actual pinned name, even for an already open file.
    if (fd < 0) {
      int pin = open(host_path, O_PATH | O_CLOEXEC | (follow ? 0 : O_NOFOLLOW));
      if (pin < 0) return err(errno);
      int e = read_guest_flags(nullptr, pin, true, flags, document, finish, readable);
      close(pin);
      return e;
    }
    struct ::stat st;
    if (fstat(fd, &st)) return err(errno);
    SaveFlags now{};
    if (st.st_nlink) {
      if (int e = save_name(proc, now)) return e;
    }
    if (!st.st_nlink || now.dev != record.dev || now.parent != record.parent ||
        strncmp(now.name, record.name, sizeof now.name)) value = record.after;
  }
  if (!!(value.flags & UF_TRACKED_) != !!value.id) return EIO_;
  // A later move must not change the interpretation of an interrupted save.
  if (staged && finish) {
    if (int e = write_flags(proc, -1, true, value)) return e;
  }
  *flags = value.flags;
  if (document) *document = value.id;
  return 0;
}

uint32_t get_guest_flags(const char* host_path, int fd, bool follow, uint32_t* document) {
  uint32_t flags;
  read_guest_flags(host_path, fd, follow, &flags, document);
  return flags;
}

// Without a recorded owner: the mobile user's home is mobile's (501), the rest root's.
uint32_t default_owner(const char* host_path, int fd) {
  char buf[4096];
  // A descriptor, or a file named through one (/proc/self/fd/N): where it is says whose.
  const bool through_fd = host_path && strncmp(host_path, "/proc/self/fd/", 14) == 0;
  if (!host_path || through_fd) {
    char link[64];
    if (!through_fd) path::format_proc_self_fd(link, sizeof link, fd);
    ssize_t n = readlink(through_fd ? host_path : link, buf, sizeof buf - 1);
    if (n <= 0) return 0;
    buf[n] = 0;
    host_path = buf;
  }
  const size_t rl = path::root_len();
  const char* p = (rl > 1 && strncmp(host_path, path::root(), rl) == 0) ? host_path + rl : host_path;
  for (const char* s = strchr(p, '/'); s; s = strchr(s + 1, '/')) {
    if (s[1] == 'p' && strncmp(s, "/private/var/", 13) == 0) {
      if (strncmp(s + 13, "mobile", 6) == 0 && (s[19] == 0 || s[19] == '/')) return 501;
      if (strncmp(s + 13, "jb/var/mobile", 13) == 0 && (s[26] == 0 || s[26] == '/')) return 501;
    } else if (s[1] == 'U' && strncmp(s, "/Users/", 7) == 0 && s[7] != 0 &&
               strncmp(s + 7, "Shared", 6) != 0) {
      return 501;
    }
  }
  return 0;
}

// Whether host_path is under the installed apps' directory: at the start of the guest's path,
// so a tree of the same names deeper down is no installed app's.
static bool in_app_bundles(const char* host_path) {
  static constexpr char kApps[] = "/private/var/containers/Bundle/Application/";
  const size_t root = path::root_len() > 1 ? path::root_len() : 0;
  return !strncmp(host_path, path::root(), root) && !strncmp(host_path + root, kApps, sizeof kApps - 1);
}

// An app runs as mobile and does not own its bundle, so iOS refuses it changes there. Only
// mobile and only the apps' directory are asked: elsewhere a file recorded as root's here is
// often a service's own on a device, and the full check would refuse that service.
int app_bundle_denies(const char* host_path, uint32_t euid, uint32_t egid, bool existing) {
  constexpr uint32_t kMobile = 501;
  if (euid != kMobile || !in_app_bundles(host_path)) return 0;
  struct ::stat st;
  if (existing && lstat(host_path, &st) != 0) return 0;  // the call itself says what is missing
  char parent[path::kMax];
  const size_t length = static_cast<size_t>(strrchr(host_path, '/') - host_path);
  if (length >= sizeof parent) return 0;
  memcpy(parent, host_path, length);
  parent[length] = 0;
  if (stat(parent, &st) != 0) return 0;
  apply_guest_mode(st, parent, -1);
  const int shift = st.st_uid == euid ? 6 : st.st_gid == egid ? 3 : 0;
  return ((st.st_mode >> shift) & 3) == 3 ? 0 : EACCES_;  // write and search
}

int app_bundle_denies_rename(const char* from, const char* to, uint32_t euid, uint32_t egid) {
  if (!in_app_bundles(from) && !in_app_bundles(to)) return 0;  // no lookup for other renames
  struct ::stat st;
  // A missing source is the rename's ENOENT, whatever the destination's directory allows.
  if (lstat(from, &st) != 0) return 0;
  if (int e = app_bundle_denies(from, euid, egid, true)) return e;
  return app_bundle_denies(to, euid, egid, false);
}

int set_owner(const char* host_path, int fd, uint32_t uid, uint32_t gid, bool follow, bool is_new) {
  if (host_path ? is_read_only_host_path(host_path) : is_read_only_fd(fd)) return EROFS_;
  uint32_t v[2] = {uid, gid};
  uint32_t def = default_owner(host_path, fd);
  int r;
  if (uid == def && gid == def) {
    if (is_new) return 0;
    r = fd >= 0 ? fremovexattr(fd, kOwnerAttr)
                : (follow ? removexattr(host_path, kOwnerAttr) : lremovexattr(host_path, kOwnerAttr));
    if (r != 0 && errno == ENODATA) return 0;  // none was recorded: it is the default already
  } else {
    r = fd >= 0 ? fsetxattr(fd, kOwnerAttr, v, 8, 0)
                : (follow ? setxattr(host_path, kOwnerAttr, v, 8, 0) : lsetxattr(host_path, kOwnerAttr, v, 8, 0));
  }
  // Linux forbids user.* xattrs (EPERM) on anything other than regular files and directories
  // (sockets, FIFOs, symlinks, device nodes). Callers already check guest credentials;
  // propagating EPERM from setxattr breaks callers that forward set_owner()
  // errors (such as setattrlist() with ATTR_CMN_OWNERID/ATTR_CMN_GRPID).
  if (r != 0 && errno == EPERM) {
    struct ::stat st;
    int sr = fd >= 0 ? fstat(fd, &st) : (follow ? stat(host_path, &st) : lstat(host_path, &st));
    if (sr == 0 && !S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)) return 0;
    errno = EPERM;
  }
  // A file system without extended attributes keeps no owner, as it keeps no flags.
  if (r != 0 && errno != ENOTSUP && errno != EOPNOTSUPP) return err(errno);
  return 0;
}

void apply_guest_mode(struct ::stat& st, const char* host_path, int fd, bool follow,
                      bool need_owner, bool need_mode) {
  const bool immutable = host_path && is_immutable_system_path(host_path);
  // WebKit counts a body once while its Blobs entry has at least one record link.
  if (!immutable && host_path && st.st_nlink && S_ISREG(st.st_mode)) {
    const size_t rl = path::root_len();
    const char* rel = (rl > 1 && strncmp(host_path, path::root(), rl) == 0) ? host_path + rl : host_path;
    for (const char* b = strchr(rel, 'B'); b; b = strchr(b + 1, 'B')) {
      if (b > host_path && b[-1] == '/' && strncmp(b, "Blobs/.idroid/", 14) == 0) {
        uint32_t links;
        ssize_t n = fd >= 0 ? fgetxattr(fd, kBlobLinks, &links, sizeof links)
                            : lgetxattr(host_path, kBlobLinks, &links, sizeof links);
        if (n == sizeof links) st.st_nlink = links;
        break;
      }
    }
  }
  if (!need_owner && !need_mode) return;
  if (immutable) {
    if (need_owner) {
      st.st_uid = st.st_gid = 0;
      if (st.st_mode & (S_ISUID | S_ISGID)) {
        uint32_t own[2];
        ssize_t on = getxattr(host_path, kOwnerAttr, own, sizeof own);
        if (on == sizeof own) {
          st.st_uid = own[0];
          st.st_gid = own[1];
        }
      }
    }
    return;
  }
  if (need_owner) {
    uint32_t own[2];
    ssize_t on = fd >= 0 ? fgetxattr(fd, kOwnerAttr, own, 8)
                         : (follow ? getxattr(host_path, kOwnerAttr, own, 8) : lgetxattr(host_path, kOwnerAttr, own, 8));
    if (on == 8) {
      st.st_uid = own[0];
      st.st_gid = own[1];
    } else {
      st.st_uid = st.st_gid = default_owner(host_path, fd);
    }
  }
  if (!need_mode || S_ISLNK(st.st_mode)) return;
  uint16_t v;
  ssize_t n = fd >= 0 ? fgetxattr(fd, kModeAttr, &v, 2)
                      : (follow ? getxattr(host_path, kModeAttr, &v, 2) : lgetxattr(host_path, kModeAttr, &v, 2));
  if (n == 2) st.st_mode = (st.st_mode & S_IFMT) | (v & 07777);
}
}  // namespace idroid::darwin
