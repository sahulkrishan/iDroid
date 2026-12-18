// SPDX-License-Identifier: GPL-3.0-or-later

// Darwin ABI values the kernel speaks to the guest, and conversions from Linux's.
#pragma once
#include <cerrno>
#include <cstdint>
#include <time.h>

namespace idroid::darwin {

// errno (Darwin values; suffixed to avoid the host's macros).
enum : int {
  EPERM_ = 1, ENOENT_ = 2, ESRCH_ = 3, EINTR_ = 4, EIO_ = 5, EBADF_ = 9, ECHILD_ = 10,
  EDEADLK_ = 11, ENOMEM_ = 12, EACCES_ = 13, EFAULT_ = 14, EBUSY_ = 16, EEXIST_ = 17, EXDEV_ = 18,
  ENODEV_ = 19, ENXIO_ = 6, ENOTDIR_ = 20, EISDIR_ = 21, EINVAL_ = 22, EMFILE_ = 24, ENOTTY_ = 25, ENOSPC_ = 28,
  ESPIPE_ = 29, EROFS_ = 30, EPIPE_ = 32, ERANGE_ = 34, EAGAIN_ = 35, EINPROGRESS_ = 36,
  EALREADY_ = 37, ENOTSOCK_ = 38, ENOPROTOOPT_ = 42, EPROTONOSUPPORT_ = 43,
  ENOTSUP_ = 45, EAFNOSUPPORT_ = 47, EADDRNOTAVAIL_ = 49, ETIMEDOUT_ = 60,
  ECONNREFUSED_ = 61, ELOOP_ = 62, ENAMETOOLONG_ = 63, ENOTEMPTY_ = 66, ENOLCK_ = 77,
  ENOSYS_ = 78, EOVERFLOW_ = 84, ECANCELED_ = 89, ENOATTR_ = 93, EOPNOTSUPP_ = 102,
  EOWNERDEAD_ = 105,
};

// Linux errno -> Darwin errno.
int err(int linux_errno);

// open(2) flags.
enum : int {
  O_RDONLY_ = 0, O_WRONLY_ = 1, O_RDWR_ = 2, O_ACCMODE_ = 3, O_NONBLOCK_ = 0x4,
  O_APPEND_ = 0x8, O_SHLOCK_ = 0x10, O_EXLOCK_ = 0x20, O_ASYNC_ = 0x40, O_NOFOLLOW_ = 0x100,
  O_CREAT_ = 0x200, O_TRUNC_ = 0x400, O_EXCL_ = 0x800, O_EVTONLY_ = 0x8000,
  O_NOCTTY_ = 0x20000, O_DIRECTORY_ = 0x100000, O_SYMLINK_ = 0x200000, O_DSYNC_ = 0x400000,
  O_CLOEXEC_ = 0x1000000, O_CLOFORK_ = 0x8000000, O_NOFOLLOW_ANY_ = 0x20000000,
};
int open_flags_to_linux(int darwin_flags, const char* host_path = nullptr);

// mmap(2).
enum : int {
  MAP_SHARED_ = 0x1, MAP_PRIVATE_ = 0x2, MAP_FIXED_ = 0x10, MAP_NORESERVE_ = 0x40,
  MAP_JIT_ = 0x800, MAP_ANON_ = 0x1000, MAP_TPRO_ = 0x80000,
};

inline constexpr int AT_FDCWD_ = -2;
inline constexpr int AT_EACCESS_ = 0x10;
inline constexpr int AT_SYMLINK_NOFOLLOW_ = 0x20;
inline constexpr int AT_REMOVEDIR_ = 0x80;
// Apple's rm sends this private flag for directories it may remove without
// materialising their dataless contents (Darwin AT_REMOVEDIR_DATALESS).
inline constexpr int AT_REMOVEDIR_DATALESS_ = 0x100;

// kern.ipc.maxsockbuf: the most a socket buffer holds (XNU's SB_MAX, 8 MiB). A machine with
// a small mbuf pool lowers it (a 6 MiB Mac in CI); the socket options and the sysctl agree.
inline constexpr int kSbMax = 8 * 1024 * 1024;

// struct stat64 (Darwin, 144 bytes).
struct timespec_ { int64_t sec; int64_t nsec; };
struct stat64_ {
  int32_t dev;
  uint16_t mode;
  uint16_t nlink;
  uint64_t ino;
  uint32_t uid;
  uint32_t gid;
  int32_t rdev;
  int32_t pad0;
  timespec_ atime, mtime, ctime, birthtime;
  int64_t size;
  int64_t blocks;
  int32_t blksize;
  uint32_t flags;
  uint32_t gen;
  int32_t lspare;
  int64_t qspare[2];
};
static_assert(sizeof(stat64_) == 144);

}  // namespace idroid::darwin

struct stat;
struct rusage;
namespace idroid::darwin {
void stat_from_linux(const struct ::stat& in, stat64_* out);
// struct rusage as Darwin lays it out (144 bytes): the same fields in the same places as
// Linux's on arm64 (a timeval's microseconds are an int and padding there), but the maximum
// resident size is in bytes, not KiB.
void rusage_from_linux(const struct ::rusage& in, void* out);
inline constexpr char kModeAttr[] = "user.idroid.mode";
inline constexpr char kBlobLinks[] = "user.idroid.bloblinks";
// Darwin's dev_t from Linux's: the major in the top 8 bits, the minor in the low 24.
int32_t dev_from_linux(uint64_t dev);

// The guest runs as root, the host process as an ordinary user: permission bits that
// would lock the owner out (a 0555 directory, a 0444 file) are kept on the host with
// owner access added, and the guest's own mode lives in the xattr user.idroid.mode.
// Either a host path (lchmod semantics when !follow) or an fd.
int set_guest_mode(const char* host_path, int fd, uint32_t mode, bool follow = true);
// Puts the guest's mode into a host stat result (owner/mode lookups can be skipped when unneeded).
void apply_guest_mode(struct ::stat& st, const char* host_path, int fd, bool follow = true,
                      bool need_owner = true, bool need_mode = true);
// Guest file owner (kept in an xattr; the host's is the App's). A new file is its creator's.
// Returns 0 or a Darwin errno when the owner could not be recorded (a symbolic link's
// cannot: Linux gives a link no user xattrs, and answers EPERM).
uint32_t default_owner(const char* host_path, int fd = -1);
int set_owner(const char* host_path, int fd, uint32_t uid, uint32_t gid, bool follow = true, bool is_new = false);
// Whether mobile may not remove, rename or replace the entry at host_path, which is in an
// installed app's directory: EACCES_ where the guest's owner and mode of its parent forbid it,
// else 0 (also outside those directories, and, with `existing`, where there is no such entry).
int app_bundle_denies(const char* host_path, uint32_t euid, uint32_t egid, bool existing);
// The same for both ends of a rename, 0 where the source is missing (the rename says so).
int app_bundle_denies_rename(const char* from, const char* to, uint32_t euid, uint32_t egid);
// BSD file flags (chflags/fchflags, e.g. UF_DATAVAULT), persisted in user.idroid.flags.
// On macOS, tracking a document assigns it an ID unless a safe save supplies
// the existing one. UF_TRACKED and ATTR_CMN_DOCUMENT_ID: Darwin sys/stat.h, sys/attr.h.
inline constexpr uint32_t UF_TRACKED_ = 0x40;
int set_guest_flags(const char* host_path, int fd, uint32_t flags, bool follow = true);
// The caller holds the inode stripe for the whole comparison and update.
int compare_guest_flags(const char* file, uint32_t uid, uint32_t owner, uint32_t expected,
                        uint32_t desired, uint32_t* actual);
int stage_guest_flags(const char* proc, uint32_t flags, uint32_t id, uint32_t next);
int read_guest_flags(const char* host_path, int fd, bool follow, uint32_t* flags,
                     uint32_t* document, bool finish = false, bool* readable = nullptr);
uint32_t get_guest_flags(const char* host_path, int fd, bool follow = true, uint32_t* document = nullptr);
// The creation time (setattrlist ATTR_CMN_CRTIME), persisted in user.idroid.crtime: Linux
// keeps no settable birth time. Safari's SandboxBroker stamps a download bundle's creation
// date and refuses to move the finished file out without it reading back (inferred from its
// failures, -3005, which this ends; the buffer it reads was not logged). get reads through
// fd where one is given (host_path, or else fd's name, decides only whether to look), and
// returns false where none was recorded (callers fall back to the change time). follow
// applies to host_path; an fd is read as the file it refers to. Neither looks at iOS's
// immutable trees (set skips them) or the sealed macOS System volume (set: EROFS_). Only
// regular files and directories keep one: Linux has no user.* xattrs on a symbolic link,
// whose own XNU keeps (tests/abi/deviations.txt).
int set_guest_crtime(const char* host_path, int fd, int64_t sec, int64_t nsec, bool follow = true);
bool get_guest_crtime(const char* host_path, int fd, bool follow, int64_t* sec, int64_t* nsec);
// XNU (APFS) moves the creation time back to a modification time set before it, by utimes,
// futimes or setattrlist without ATTR_CMN_CRTIME (tests/abi/setattrlist.c); call after the
// times were set. old_ctime is the change time from before the call: a file with no
// creation time recorded reported that one, and keeps reporting it no later than its
// modification time. Best effort: what cannot be recorded is left as it is.
void lower_guest_crtime(const char* host_path, int fd, const struct ::timespec& old_ctime, bool follow = true);
// True when running a macOS guest whose immutable System trees carry SF_RESTRICTED.
extern bool g_macos_ssv;
// True when a guest path, host path, or open fd targets the read-only sealed macOS System
// volume (/System outside its writable Data and Hardware mounts, /usr, /bin, /sbin).
bool is_macos_sealed_guest_path(const char* guest_path);
bool is_macos_sealed_host_path(const char* host_path);
bool is_macos_sealed_fd(int fd);
// True when a write to the file must fail with EROFS: one on the sealed System volume, or on
// an attached disk image's volume (read-only: kernel/diskimage.h).
bool is_read_only_host_path(const char* host_path);
bool is_read_only_fd(int fd);
// The attached volumes' checks (trap::read_only_folders, trap::on_attached_volume), set by
// trap::init_ino_cache where the mount table is (bsd_fs.cpp); null in a program without it.
extern bool (*g_read_only_folders)();
extern bool (*g_on_attached_volume)(const char* host_path);

}
