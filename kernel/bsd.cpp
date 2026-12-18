// SPDX-License-Identifier: GPL-3.0-or-later

// BSD system calls.
#include <dirent.h>
#include <fcntl.h>
#include <optional>
#include <linux/futex.h>
#include <linux/magic.h>
#include <netinet/in.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <string>
#include <string_view>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/xattr.h>
#include <termios.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <new>
#include <utility>
#include <vector>

#include "avc.h"
#include "bluetooth.h"
#include "video_surface.h"
#include "bsd_aio.h"
#include "bsd_lock.h"
#include "bsd_fd.h"
#include "commpage.h"
#include "cpu_topo.h"
#include "diskimage.h"
#include "fileport.h"
#include "gpu.h"
#include "iosurface.h"
#include "lock.h"
#include "hostlink.h"
#include "identity.h"
#include "iokit.h"
#include "torch.h"
#include "wifi.h"
#include "darwin.h"
#include "download.h"
#include "loader.h"
#include "lock.h"
#include "log.h"
#include "lock.h"
#include "memobj.h"
#include "path.h"
#include "sandbox.h"
#include "shm.h"
#include "signals.h"
#include "threads.h"
#include "ipc.h"
#include "isa_compat.h"
#include "kevent.h"
#include "proc.h"
#include "trap.h"
#include "vm.h"
#include "gen/trap_names.inc"

namespace idroid { extern char g_exe_path[1024]; }
namespace idroid::trap {

Sys sysctl(Ctx& c, const uint64_t* a);
Sys sysctlbyname(Ctx& c, const uint64_t* a);
Sys proc_info(Ctx& c, const uint64_t* a);
Sys proc_info_extended_id(Ctx& c, const uint64_t* a);
bool net_call(int n, const uint64_t* a, Sys* out);
int net_lo_closing(int fd);
void net_lo_closed(int port);
bool local_dgram(int fd);
Sys net_dgram_write(int fd, iovec* iov, int count);
bool net_route_fd(int fd);
Sys net_route_write(int fd, uint64_t buf, size_t len);
bool net_ctl_fd(int fd);
Sys net_ctl_write(int fd, const void* buf, size_t len);
bool net_ioctl(int fd, uint32_t cmd, uint64_t arg, Sys* out);
bool fs_call(Ctx& c, int n, const uint64_t* a, Sys* out);
const char* mount_point(int32_t fsid);
bool misc_call(Ctx& c, int n, const uint64_t* a, Sys* out);
Sys csops(Ctx& c, const uint64_t* a, bool with_audit_token);

namespace {

using namespace idroid::gen;
namespace d = idroid::darwin;

template <typename T>
T* gp(uint64_t addr) { return reinterpret_cast<T*>(addr); }
const char* gstr(uint64_t addr) { return reinterpret_cast<const char*>(addr); }

Sys host(long r) { return r < 0 ? Sys::fail(d::err(errno)) : Sys::ok(static_cast<uint64_t>(r)); }


// Guest path of an open directory fd (for *at calls): the host path minus the root.
bool fd_guest_path(int fd, char* out) {
  char proc[64], host[path::kMax];
  path::format_proc_self_fd(proc, sizeof proc, fd);
  ssize_t n = readlink(proc, host, sizeof host - 1);
  if (n <= 0) return false;
  host[n] = 0;
  if (path::strip_root(host, out)) return true;
  // A host device the guest opened through /dev (ptmx, a PTY slave, tty,
  // null, ...): its guest name is the same, except a slave is ttysNNN.
  if (strncmp(host, "/dev/pts/", 9) == 0 && host[9]) {
    unsigned ptn = 0;
    for (const char* p = host + 9; *p; ++p) {
      if (*p < '0' || *p > '9') return false;
      ptn = ptn * 10 + static_cast<unsigned>(*p - '0');
    }
    snprintf(out, path::kMax, "/dev/ttys%03u", ptn);
    return true;
  }
  if (strncmp(host, "/dev/", 5) == 0 || !strcmp(host, "/dev")) {
    strcpy(out, host);
    return true;
  }
  return false;
}

// devfs disk nodes. A disk IOKit publishes has a block node (/dev/disk0s1) and a raw one
// (/dev/rdisk0s1); path::resolve leaves /dev names as they are. What the disk holds is an
// image file beside the guest root (disks/disk0s1), if there is one: a disk without an
// image exists but cannot be opened.
bool disk_node(const char* host_path, bool* raw, uint32_t* rdev, char* image) {
  if (strncmp(host_path, "/dev/", 5) != 0 || !iokit::disk_node(host_path + 5, raw, rdev)) return false;
  if (image) snprintf(image, path::kMax, "%s/../disks/%s", path::root(), host_path + 5 + (*raw ? 1 : 0));
  return true;
}

// Is host_path an open disk image? Gives the disk's device number.
bool host_path_is_disk(const char* host, uint32_t* rdev = nullptr) {
  if (!host) return false;
  // path::root() is absolute and has no trailing slash; its parent holds disks/.
  const char* root = path::root();
  size_t rl = path::root_len();
  while (rl > 0 && root[rl - 1] != '/') --rl;
  if (!rl) return false;
  const size_t plen = rl - 1;
  if (strncmp(host, root, plen) != 0 || strncmp(host + plen, "/disks/", 7) != 0) return false;
  bool raw;
  uint32_t dev = 0;
  iokit::disk_node(host + plen + 7, &raw, &dev);
  if (rdev) *rdev = dev;
  return true;
}

// Is fd an open disk (its image)? Gives the image's stat and the disk's device number.
bool fd_is_disk(int fd, struct stat* st, uint32_t* rdev = nullptr) {
  char proc[64], host[path::kMax];
  path::format_proc_self_fd(proc, sizeof proc, fd);
  ssize_t n = readlink(proc, host, sizeof host - 1);
  if (n <= 0) return false;
  host[n] = 0;
  return host_path_is_disk(host, rdev) && fstat(fd, st) == 0;
}

void disk_stat(struct stat* st, bool raw, uint32_t rdev) {
  *st = {};
  st->st_mode = (raw ? S_IFCHR : S_IFBLK) | 0640;
  st->st_nlink = 1;
  st->st_gid = 5;  // operator
  st->st_ino = 0x300 + (rdev & 0xff) * 2 + raw;
  st->st_blksize = 4096;
}

// Resolves (dirfd, path) to a host path. st_out and have_st, when given, take the final
// component's metadata where the resolver had it (path::resolve_stat).
int at_path(int64_t dirfd, uint64_t p, bool follow, char* host_out,
            struct stat* st_out = nullptr, bool* have_st = nullptr) {
  if (have_st) *have_st = false;
  const char* gpth = gstr(p);
  if (!gpth) return d::EFAULT_;
  char base[path::kMax];
  const char* b = nullptr;
  if (gpth[0] != '/' && static_cast<int32_t>(dirfd) != d::AT_FDCWD_) {
    if (!fd_guest_path(static_cast<int>(dirfd), base)) return d::EBADF_;
    b = base;
  }
  if (st_out && have_st) return path::resolve_stat(gpth, follow, host_out, st_out, have_st, b);
  return path::resolve(gpth, follow, host_out, nullptr, b);
}

// The app container UUID changes on install. A bundle with the same name must
// not suffice: compare the held exec image with the APK copy outside the guest.
bool folder_provider() {
  constexpr char suffix[] = "/Install.app/PlugIns/Folder.appex/Folder";
  if (!std::string_view(g_exe_path).ends_with(suffix)) return false;
  proc::ExecImage image;
  if (!proc::image_of(proc::self_pid(), nullptr, 0, &image) || image.fd < 0) return false;
  std::string path = std::string(path::root()) + "/../folder-provider/Folder";
  int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  struct stat st;
  bool match = !fstat(fd, &st) && st.st_size > 0 && static_cast<uint64_t>(st.st_size) == image.size;
  char a[4096], b[4096];
  for (off_t pos = 0; match && pos < st.st_size; pos += sizeof a) {
    ssize_t n = std::min<off_t>(sizeof a, st.st_size - pos);
    match = pread(fd, a, n, pos) == n && pread(image.fd, b, n, pos) == n && !memcmp(a, b, n);
  }
  close(fd);
  return match;
}

// A decoder can fill a locked IOSurface in place. Only send the device
// RAM to the app's authenticated video socket, never an arbitrary fd.
Sys send_video_surface(int fd, uint64_t arg) {
  if (!avc::active.mac || !avc::registered.load() || !arg) return Sys::fail(d::EINVAL_);
  sockaddr_un peer{};
  socklen_t len = sizeof(peer);
  ucred owner{};
  socklen_t size = sizeof(owner);
  char expected[path::kMax];
  struct stat a{}, b{};
  if (getpeername(fd, reinterpret_cast<sockaddr*>(&peer), &len) || peer.sun_family != AF_UNIX ||
      peer.sun_path[0] != '/' || !memchr(peer.sun_path, 0, sizeof(peer.sun_path)) ||
      getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &owner, &size) || owner.uid != getuid() ||
      snprintf(expected, sizeof(expected), "%s/../avc.sock", path::root()) >= static_cast<int>(sizeof(expected)) ||
      lstat(expected, &a) || !S_ISSOCK(a.st_mode) || lstat(peer.sun_path, &b) ||
      a.st_dev != b.st_dev || a.st_ino != b.st_ino)
    return Sys::fail(d::EACCES_);
  avc::VideoSurface frame;
  memcpy(&frame, gp<void>(arg), sizeof frame);
  uint64_t at, capacity;
  int ram;
  if (!frame.luma || frame.luma > 4096 * 2304 * 2 || frame.uv <= frame.y ||
      frame.uv - frame.y < frame.luma || frame.uv - frame.y > frame.luma + 65536)
    return Sys::fail(d::EINVAL_);
  uint64_t bytes = frame.uv - frame.y + frame.luma / 2;
  if (!iosurface::ram_pixels(frame.id, frame.y, bytes, &at) ||
      !gpu::surface_ram(&ram, &capacity) || at > capacity || bytes > capacity - at || at > INT32_MAX)
    return Sys::fail(d::EINVAL_);
  auto result = avc::write_surface(fd, ram, static_cast<uint32_t>(at), static_cast<uint32_t>(frame.uv - frame.y));
  if (result == avc::Transfer::Fallback) return Sys::fail(d::EIO_);
  return Sys::ok(result == avc::Transfer::Complete ? 0 : 1);
}

Sys open_bridge(int flags, const char* name, uint8_t stream, unsigned decoder = 0) {
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  if (snprintf(address.sun_path, sizeof(address.sun_path), "%s/../%s", path::root(), name) >=
      static_cast<int>(sizeof(address.sun_path))) return Sys::fail(d::ENAMETOOLONG_);
  int fd = socket(AF_UNIX, SOCK_STREAM | ((flags & O_CLOEXEC) ? SOCK_CLOEXEC : 0), 0);
  if (fd < 0) return host(fd);
  if (connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
    const int err = errno;
    close(fd);
    return Sys::fail(d::err(err));
  }
  ucred peer{};
  socklen_t peer_len = sizeof(peer);
  if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &peer_len) != 0 || peer.uid != getuid()) {
    close(fd);
    return Sys::fail(d::EACCES_);
  }
  if (stream) {
    const ssize_t sent = send(fd, &stream, sizeof(stream), MSG_NOSIGNAL);
    if (sent != sizeof(stream)) {
      const int err = sent < 0 ? errno : EIO;
      close(fd);
      return Sys::fail(d::err(err));
    }
  } else if (decoder) {
    // A missing decoder reply must not stall the guest's media daemon.
    timeval timeout{4, 0};
    if (setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) ||
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout))) {
      const int err = errno;
      close(fd);
      return Sys::fail(d::err(err));
    }
    int rcvbuf = 4 * 1024 * 1024;
    int sndbuf = 512 * 1024;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
    uint8_t admitted;
    if (recv(fd, &admitted, 1, 0) != 1 || !avc::admitted(admitted, decoder)) {
      close(fd);
      return Sys::fail(d::EBUSY_);
    }
    // Only the wallpaper factory asks the listener to inspect its open movie
    // and reserve a decoder. Decline here while the guest can still fall back.
    if (decoder & avc::kAerial) {
      constexpr char request[] = "IHA0";
      uint8_t ready;
      if (send(fd, request, 4, MSG_NOSIGNAL) != 4 || recv(fd, &ready, 1, 0) != 1 || ready != 1) {
        close(fd);
        return Sys::fail(d::EBUSY_);
      }
    }
  }
  if ((flags & O_NONBLOCK) && fcntl(fd, F_SETFL, O_NONBLOCK) != 0) {
    const int err = errno;
    close(fd);
    return Sys::fail(d::err(err));
  }
  return host(fd);
}

Sys open_camera(int flags, uint8_t stream) {
  if (strcmp(g_exe_path, "/usr/libexec/cameracaptured") || (flags & O_ACCMODE) != O_RDWR)
    return Sys::fail(d::EACCES_);
  return open_bridge(flags, "camera.sock", stream);
}

// The actuator (guest/audio): the waveform of iOS's haptics, to the app that has a motor to
// play it on. The app listens while it is on the screen, and the driver opens this each time
// iOS starts the actuator: with no app there the haptics go nowhere. Each write is one IO
// cycle of 16-bit samples, 48000 a second in one channel, taken whole or not at all.
Sys open_haptic(int flags) {
  if (strcmp(g_exe_path, "/usr/libexec/audiomxd") || (flags & O_ACCMODE) != O_WRONLY)
    return Sys::fail(d::EACCES_);
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  if (snprintf(address.sun_path, sizeof address.sun_path, "%s/../haptic.sock", path::root()) >=
      static_cast<int>(sizeof address.sun_path))
    return Sys::fail(d::ENAMETOOLONG_);
  // Never waits, the connection included: the caller holds up the audio server.
  int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | ((flags & O_CLOEXEC) ? SOCK_CLOEXEC : 0), 0);
  if (fd < 0) return host(fd);
  ucred peer{};
  socklen_t peer_len = sizeof peer;
  int err = 0;
  if (connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof address) != 0)
    err = errno;
  else if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &peer_len) != 0 || peer.uid != getuid())
    err = EACCES;
  if (err) {
    close(fd);
    return Sys::fail(d::err(err));
  }
  // The app leaves with the connection open, and a write to it then is EPIPE: the driver has
  // asked for that (signal(SIGPIPE, SIG_IGN)), but the guest's sigaction records nothing yet.
  signal(SIGPIPE, SIG_IGN);
  return host(fd);
}

// Guest processes share the host UID. Keep both FIFOs outside the guest root and
// restrict the device nodes to the iPhone audio service.
Sys open_microphone(int dflags, bool demand) {
  // Keep a reader on the demand pipe even when the panel loses focus. PCM is read-only.
  const int mode = demand ? d::O_RDWR_ : d::O_RDONLY_;
  if (!identity::phone() || strcmp(g_exe_path, "/usr/libexec/audiomxd") ||
      dflags != (mode | d::O_NONBLOCK_ | d::O_CLOEXEC_))
    return Sys::fail(d::EACCES_);
  char fifo[path::kMax];
  if (snprintf(fifo, sizeof fifo, "%s/../%s", path::root(), demand ? "mic-demand.fifo" : "mic-pcm.fifo") >=
      static_cast<int>(sizeof fifo))
    return Sys::fail(d::ENAMETOOLONG_);
  int fd = open(fifo, (demand ? O_RDWR : O_RDONLY) | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0) return host(fd);
  struct stat st;
  if (fstat(fd, &st) != 0 || !S_ISFIFO(st.st_mode) || st.st_uid != getuid() ||
      (st.st_mode & 07777) != 0600 || st.st_nlink != 1) {
    close(fd);
    return Sys::fail(d::EACCES_);
  }
  return host(fd);
}

// Guard private reply sockets and video fences across guest fork, close, dup and exec.
Lock g_open_lock;
std::vector<int> g_pending_opens;
bool g_execing;
unsigned g_opening;

struct LockedOpen {
  bool active;
  explicit LockedOpen(bool requested) : active(requested) {
    if (!requested) return;
    Hold hold(g_open_lock);
    if (g_execing) active = false;
    else ++g_opening;
  }
  ~LockedOpen() {
    if (!active) return;
    Hold hold(g_open_lock);
    --g_opening;
  }
};

// The caller holds the slot stripe. A live destination cannot be
// allocated by recvmsg until close releases the slot (or dup atomically
// replaces it). Never hold the open guard across its SO_LINGER wait.
// For an empty slot, serialize the replacement with descriptor delivery.
template<class F>
int change_fd(int fd, F change) {
  {
    Hold hold(g_open_lock);
    for (int pending : g_pending_opens) {
      if (pending == fd) {
        errno = EBADF;
        return -1;
      }
    }
    if (fcntl(fd, F_GETFD) < 0) return change();
  }
  return change();
}

// pin_volume_path's folder for a destructive open under /Volumes, kept as a pending open
// (g_pending_opens) while the open may wait: a fork meanwhile closes it in the child
// (open_after_fork), a guest dup2 or close onto its number is refused (change_fd), and it is
// taken out and closed under the open guard, never a descriptor that replaced it.
struct VolumePin {
  int fd = -1;  // -1: not under /Volumes (open the path itself); -2: refused, err
  int err = 0;
  char name[path::kMax];
  explicit VolumePin(const char* host_path) {
    Hold hold(g_open_lock);
    fd = trap::pin_volume_path(host_path, name, sizeof name, &err);
    if (fd >= 0) g_pending_opens.push_back(fd);
  }
  ~VolumePin() {
    if (fd < 0) return;
    int saved = errno;
    Hold hold(g_open_lock);
    std::erase(g_pending_opens, fd);
    close(fd);
    errno = saved;
  }
  VolumePin(const VolumePin&) = delete;
  VolumePin& operator=(const VolumePin&) = delete;
};

// A successful exclusive creation is the only proof that this caller
// created the inode. Never leave O_CREAT on the existing-file retry.
int open_known(const char* path, int flags, mode_t mode, bool& created) {
  created = false;
  if (!(flags & O_CREAT)) return open(path, flags);
  for (int i = 0; i < 16; ++i) {
    int fd = open(path, flags | O_EXCL, mode);
    if (fd >= 0) {
      created = true;
      return fd;
    }
    if (errno != EEXIST || (flags & O_EXCL)) return -1;
    fd = open(path, flags & ~O_CREAT);
    if (fd >= 0 || errno != ENOENT) return fd;
  }
  errno = EAGAIN;
  return -1;
}

// Guest processes must not observe an owner-write window between the
// host chmod and publication of the narrower guest mode.
shm::Lock* g_open_mode_lock;

bool needs_write(int flags) {
  return (flags & O_ACCMODE) != O_RDONLY || (flags & O_TRUNC);
}

// The guest's mode can be narrower than the host owner's. Only check
// virtualized regular files, using the opened inode, not a mutable name.
int write_denied(const char* path, int fd, uid_t uid, gid_t gid) {
  if (!uid) return 0;
  uint16_t mode;
  ssize_t n = fd >= 0 ? fgetxattr(fd, d::kModeAttr, &mode, sizeof mode)
                      : getxattr(path, d::kModeAttr, &mode, sizeof mode);
  if (n < 0 && (errno == ENODATA || errno == ENOTSUP)) return 0;
  // Linux denies user.* reads on genuinely write-only inodes. A
  // virtualized mode always has BOTH owner bits on the host.
  bool unreadable = n < 0 && errno == EACCES;
  if (!unreadable && n != sizeof mode) return EACCES;
  struct stat st;
  if ((fd >= 0 ? fstat(fd, &st) : stat(path, &st)) < 0) return errno;
  if (!S_ISREG(st.st_mode)) return 0;
  if (unreadable) return (st.st_mode & 0600) == 0200 ? 0 : EACCES;
  d::apply_guest_mode(st, path, fd, true, true, false);
  int shift = uid == st.st_uid ? 6 : gid == st.st_gid ? 3 : 0;
  return (mode & (2 << shift)) ? 0 : EACCES;
}

// Only one slot left. Keep the O_PATH reference in a private file
// table while reusing its slot in this process. No tentative file
// description is closed here, which would release POSIX record locks.
int reopen_last_slot(int path, int flags) {
  pid_t parent = getpid();
  alignas(16) char stack[16384];
  int pid = proc::clone_helper([](void* arg) -> int {
    if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != *static_cast<pid_t*>(arg)) return 1;
    for (;;) poll(nullptr, 0, -1);
  }, stack + sizeof stack, 0, &parent);
  int error = errno;
  close(path);
  if (pid < 0) {
    errno = error;
    return -1;
  }
  char link[64];
  path::format_proc_pid_fd(link, sizeof link, pid, path);
  int result = open(link, flags);
  error = errno;
  kill(pid, SIGKILL);
  while (proc::wait_helper(pid, nullptr) < 0 && errno == EINTR) {}
  errno = error;
  return result;
}

// For an ordinary destructive open, pin the inode before checking the
// virtual mode. Closing O_PATH cannot release POSIX record locks. Keep
// the private slot protected, but do not hold the guard over a FIFO open.
int checked_write_open(const char* name, int flags, mode_t mode, bool& created) {
  const auto& cr = proc::cred();
  // resolve_impl maps these fixed system devices directly to the host.
  // They carry no guest mode and need only the returned slot, even for
  // a SETEXEC redirection with one descriptor left. Never match /dev/fd.
  if (!cr.euid || !needs_write(flags) || (flags & O_PATH) ||
      !strcmp(name, "/dev/null") || !strcmp(name, "/dev/zero") ||
      !strcmp(name, "/dev/random") || !strcmp(name, "/dev/urandom") ||
      !strcmp(name, "/dev/tty") || !strcmp(name, "/dev/full") ||
      // PTY master/slave: opening is what allocates or attaches the pair,
      // so it must not go through the O_PATH pin + /proc/self/fd reopen.
      !strcmp(name, "/dev/ptmx") || !strncmp(name, "/dev/pts/", 9) ||
      !strncmp(name, "/dev/ttys", 9)) {
    bool may_block_fifo = false;
    if (__builtin_expect(threads::t_constrained_worker, 0) &&
        !(flags & (O_NONBLOCK | O_PATH | O_DIRECTORY)) &&
        strcmp(name, "/dev/null") && strcmp(name, "/dev/zero") &&
        strcmp(name, "/dev/random") && strcmp(name, "/dev/urandom") &&
        strcmp(name, "/dev/full")) {
      struct stat st;
      may_block_fifo = stat(name, &st) == 0 && S_ISFIFO(st.st_mode);
    }
    threads::BlockingGuard bg(may_block_fifo);
    return open(name, flags, mode);
  }
  int pinned;
  int reopen = flags & ~(O_CREAT | O_EXCL | O_NOFOLLOW);
  {
    Hold hold(g_open_lock);
    int how = O_PATH | O_CLOEXEC | (flags & (O_NOFOLLOW | O_DIRECTORY));
    created = false;
    for (int i = 0;; ++i) {
      if (flags & O_CREAT) {
        int fd = open(name, flags | O_EXCL, mode);
        if (fd >= 0) {
          created = true;
          return fd;
        }
        if (errno != EEXIST || (flags & O_EXCL)) return -1;
      }
      int path = open(name, how);
      if (path < 0) {
        if (errno == ENOENT && (flags & O_CREAT) && i < 15) continue;
        return -1;
      }
      struct stat st;
      if (fstat(path, &st) || S_ISLNK(st.st_mode)) {
        close(path);
        errno = ELOOP;
        return -1;
      }
      if (S_ISREG(st.st_mode)) {
        char link[64];
        path::format_proc_self_fd(link, sizeof link, path);
        shm::Hold mode_guard(*g_open_mode_lock);
        int error = write_denied(link, -1, cr.euid, cr.egid);
        int fd = -1;
        if (!error) {
          // Return the lowest free slot, including a closed stdout.
          int moved = fcntl(path, F_DUPFD_CLOEXEC, 0);
          if (moved < 0 && errno == EMFILE) return reopen_last_slot(path, reopen);
          if (moved >= 0) {
            close(path);
            path = moved;
            path::format_proc_self_fd(link, sizeof link, path);
            fd = open(link, reopen);
            if (fd < 0 && errno == EMFILE) return reopen_last_slot(path, reopen);
          }
          error = errno;
        }
        close(path);
        errno = error;
        return fd;
      }
      pinned = fcntl(path, F_DUPFD_CLOEXEC, fileport::kPrivate);
      int error = errno;
      close(path);
      if (pinned < 0) {
        errno = error;
        return -1;
      }
      g_pending_opens.push_back(pinned);
      break;
    }
  }
  char link[64];
  path::format_proc_self_fd(link, sizeof link, pinned);
  int fd;
  {
    threads::BlockingGuard bg(!(reopen & (O_NONBLOCK | O_PATH | O_DIRECTORY)));
    fd = open(link, reopen);
  }
  int error = errno;
  Hold hold(g_open_lock);
  std::erase(g_pending_opens, pinned);
  close(pinned);
  if (error) errno = error;
  return fd;
}

// Linux drops *all* of a process's POSIX locks on an inode when it closes
// even a failed tentative open. Do the open and flock in a separate file
// table and transfer only a successful description, like a Mach fileport.
// No SIGCHLD: only the opening thread waits for this non-guest helper.
struct OpenRequest {
  const char* path;
  int flags, op, sender;
  mode_t mode;
  pid_t parent;
  uid_t uid;
  gid_t gid;
  int keep;  // a descriptor path names through (pin_volume_path's folder), or -1
};

int acquire_open(void* arg) {
  const auto& r = *static_cast<OpenRequest*>(arg);
  if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != r.parent) return EIO;
  // Do not retain a lock that the caller is about to release by close,
  // or either endpoint of an unrelated pipe. Avoid malloc after clone.
  // Closing inherited file descriptors isn't enough: an inherited mmap
  // also pins its open description. This clone has a private address space
  // and runs on a host stack, outside the guest reservation.
  if (munmap(reinterpret_cast<void*>(vm::kGuestLo), vm::guest_hi() - vm::kGuestLo)) return errno;
  int dir = open("/proc/self/fd", O_DIRECTORY | O_RDONLY);
  if (dir < 0) return errno;
  alignas(dirent) char entries[4096];
  for (;;) {
    long len = syscall(SYS_getdents64, dir, entries, sizeof entries);
    if (len < 0) return errno;
    if (!len) break;
    for (long pos = 0; pos < len;) {
      auto* e = reinterpret_cast<dirent*>(entries + pos);
      pos += e->d_reclen;
      if (e->d_name[0] == '.') continue;
      int fd = atoi(e->d_name);
      if (fd != dir && fd != r.sender && fd != r.keep) close(fd);
    }
  }
  close(dir);
  int flags = r.flags & ~O_TRUNC;
  // An O_RDWR creator keeps write access even if its umask removes
  // owner write. As for narrow creation modes in do_open, represent
  // such a mode in the guest attribute so the mapping can have its
  // own description. Never change the mode of an existing file.
  bool creating;
  int fd = open_known(r.path, flags, r.mode, creating);
  if (fd < 0) return errno;
  if (!creating && needs_write(r.flags) && r.uid) {
    shm::Hold mode_guard(*g_open_mode_lock);
    if (int e = write_denied(nullptr, fd, r.uid, r.gid)) return e;
  }
  if (r.flags & O_TRUNC) {
    struct stat st;
    if (fstat(fd, &st)) return errno;
    if (S_ISDIR(st.st_mode)) return EISDIR;
  }
  if (flock(fd, r.op | ((r.flags & O_NONBLOCK) ? LOCK_NB : 0))) return errno;
  if (!creating && needs_write(r.flags) && r.uid) {
    shm::Hold mode_guard(*g_open_mode_lock);
    if (int e = write_denied(nullptr, fd, r.uid, r.gid)) return e;
  }
  // O_RDONLY alone does not check write access. Do that here, after
  // the lock wait and before sending anything to the caller. A failed
  // open or a close here cannot remove the caller's POSIX record locks.
  if ((r.flags & (O_ACCMODE | O_TRUNC)) == O_TRUNC) {
    struct stat st;
    if (fstat(fd, &st)) return errno;
    if (S_ISREG(st.st_mode)) {
      char path[64];
      path::format_proc_self_fd(path, sizeof path, fd);
      int writable = open(path, O_WRONLY | O_NONBLOCK);
      if (writable < 0) return errno;
      close(writable);
    }
  }
  char byte = creating;
  iovec iov{&byte, 1};
  alignas(cmsghdr) char control[CMSG_SPACE(sizeof fd)]{};
  msghdr msg{};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  msg.msg_control = control;
  msg.msg_controllen = sizeof control;
  auto* c = CMSG_FIRSTHDR(&msg);
  c->cmsg_level = SOL_SOCKET;
  c->cmsg_type = SCM_RIGHTS;
  c->cmsg_len = CMSG_LEN(sizeof fd);
  memcpy(CMSG_DATA(c), &fd, sizeof fd);
  return sendmsg(r.sender, &msg, MSG_NOSIGNAL) == 1 ? 0 : errno;
}

// The child never truncates. It is safe to cancel even between sendmsg
// and exit: closing the receiver discards the queued description.
int wait_open(ThreadHost* th, int child, int receiver) {
  pollfd event{receiver, POLLIN, 0};
  int status;
  for (;;) {
    int result = proc::wait_helper(child, &status, true);
    if (result == child) return WIFEXITED(status) ? WEXITSTATUS(status) : EIO;
    if (result < 0 && errno != EINTR) return errno;
    if (guest_signal_has_pending(th)) {
      kill(child, SIGKILL);
      while (proc::wait_helper(child, &status) < 0 && errno == EINTR) {}
      return EINTR;
    }
    // Bound the gap if the signal arrived just before entering poll.
    poll(&event, 1, 20);
  }
}

int truncate_locked(int fd, int flags) {
  struct stat st;
  if (fstat(fd, &st)) return -1;
  if (!S_ISREG(st.st_mode)) return 0;
  if ((flags & O_ACCMODE) != O_RDONLY) return ftruncate(fd, 0);
  // Resolve the transferred inode, even if the original name has moved.
  // Keep the caller's description read-only.
  char path[64];
  path::format_proc_self_fd(path, sizeof path, fd);
  return truncate(path, 0);
}

int locked_open(ThreadHost* th, const char* name, int flags, mode_t mode, int op, bool& created, int keep) {
  int receiver, child;
  {
    Hold hold(g_open_lock);
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair)) return -1;
    receiver = fcntl(pair[0], F_DUPFD_CLOEXEC, fileport::kPrivate);
    int error = errno;
    close(pair[0]);
    if (receiver < 0) {
      close(pair[1]);
      errno = error;
      return -1;
    }
    OpenRequest request{name, flags, op, pair[1], mode, getpid(), proc::cred().euid, proc::cred().egid, keep};
    constexpr size_t size = 64 * 1024;
    void* stack = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    child = stack == MAP_FAILED ? -1 :
        proc::clone_helper(acquire_open, static_cast<char*>(stack) + size, 0, &request);
    error = errno;
    if (stack != MAP_FAILED) munmap(stack, size);
    close(pair[1]);
    if (child < 0) {
      close(receiver);
      errno = error;
      return -1;
    }
    g_pending_opens.push_back(receiver);
  }
  int error;
  {
    threads::BlockingGuard bg(!(flags & O_NONBLOCK));
    error = wait_open(th, child, receiver);
  }
  Hold hold(g_open_lock);
  std::erase(g_pending_opens, receiver);
  // Serialize descriptor installation and truncation with guest close,
  // replacement and fork. In particular, MSG_CTRUNC must leave data intact.
  int fd = -1;
  char byte = 0;
  if (!error) {
    iovec iov{&byte, 1};
    alignas(cmsghdr) char control[CMSG_SPACE(sizeof fd)]{};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof control;
    int options = MSG_DONTWAIT | ((flags & O_CLOEXEC) ? MSG_CMSG_CLOEXEC : 0);
    ssize_t n = recvmsg(receiver, &msg, options);
    auto* c = CMSG_FIRSTHDR(&msg);
    if (n == 1 && c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS)
      memcpy(&fd, CMSG_DATA(c), sizeof fd);
    else error = n < 0 ? errno : (msg.msg_flags & MSG_CTRUNC) ? EMFILE : EIO;
  }
  close(receiver);
  if (fd >= 0 && (flags & O_TRUNC) && truncate_locked(fd, flags)) {
    error = errno;
    close(fd);
    fd = -1;
  }
  created = byte != 0;
  if (fd >= 0 && created && (flags & O_ACCMODE) == O_RDWR) {
    struct stat st;
    if (!fstat(fd, &st) && S_ISREG(st.st_mode) && (st.st_mode & 0600) == 0400) {
      // The host requires owner write for user xattrs. As in set_guest_mode,
      // record the guest restriction, restoring the host mode on failure.
      shm::Hold mode_guard(*g_open_mode_lock);
      uint16_t masked = st.st_mode & 07777;
      if (!fchmod(fd, (masked & 0777) | 0200) &&
          fsetxattr(fd, d::kModeAttr, &masked, sizeof masked, XATTR_CREATE))
        fchmod(fd, masked & 0777);
    }
  }
  if (error) errno = error;
  return fd;
}

Sys do_open(ThreadHost* th, int64_t dirfd, uint64_t p, int dflags, int mode) {
  const char* gpth = gstr(p);
  if (!gpth) return Sys::fail(d::EFAULT_);
  char host_path[path::kMax];
  bool follow = !(dflags & (d::O_NOFOLLOW_ | d::O_SYMLINK_));
  if (int e = at_path(dirfd, p, follow, host_path)) return Sys::fail(e);
  int lflags = d::open_flags_to_linux(dflags, host_path);
  // Keep O_NOFOLLOW on host open(2) for "/.nofollow/" paths so a concurrent swap of the
  // final component to a symlink after path::resolve() cannot open or truncate its target.
  if (path::has_nofollow_prefix(gpth)) lflags |= O_NOFOLLOW;
  const bool destructive = (lflags & O_ACCMODE) != O_RDONLY || (lflags & (O_CREAT | O_TRUNC | O_APPEND));
  if (sandbox::host_path_denied(host_path, destructive)) return Sys::fail(d::EPERM_);
  // Under /Volumes, checked with its folder pinned against an attach placing a volume there
  // (pin_volume_path, VolumePin), and opened through that folder (open_name) with nothing held.
  std::optional<VolumePin> pin;
  const char* open_name = host_path;
  if (destructive) {
    pin.emplace(host_path);
    if (pin->fd == -2) return Sys::fail(d::err(pin->err));
    if (pin->fd >= 0) open_name = pin->name;
  }
  const int pinned = pin ? pin->fd : -1;
  if (pinned < 0 && destructive && d::is_read_only_host_path(host_path)) return Sys::fail(d::EROFS_);
  diskimage::opening(host_path, lflags);  // DiskImageMounter's image: attached (no return)
  if ((lflags & O_TRUNC) && is_log_file(-1, host_path)) {
    logf("ikernel: pid %d (%s) opens the kernel log with O_TRUNC (%s): not truncated", proc::self_pid(),
         g_exe_path, host_path);
    lflags &= ~O_TRUNC;
  }
  uint32_t want = static_cast<uint32_t>(mode) & 07777;
  bool narrow = (lflags & O_CREAT) && (want & 0600) != 0600;
  bool creating = (lflags & O_CREAT) && access(host_path, F_OK) != 0;
  bool raw;
  uint32_t rdev;
  char image[path::kMax];
  if (disk_node(host_path, &raw, &rdev, image)) {
    int fd = open(image, (lflags & O_ACCMODE) | O_CLOEXEC);
    ILOG(kPath, "open %s (disk image %s) -> %d", host_path, image, fd);
    return fd < 0 && errno == ENOENT ? Sys::fail(d::ENXIO_) : host(fd);
  }
  // Android writes the host-side FIFO. Only the guest installer gets a read endpoint.
  // Keep it outside the mounted root: guest and host share a Linux uid.
  if (!strcmp(host_path, "/dev/idroid-quick-actions")) {
    if (strcmp(g_exe_path, "/usr/libexec/idroid-installd") || (lflags & O_ACCMODE) != O_RDONLY)
      return Sys::fail(d::EACCES_);
    char fifo[path::kMax];
    if (snprintf(fifo, sizeof fifo, "%s/../quick-actions.fifo", path::root()) >= static_cast<int>(sizeof fifo))
      return Sys::fail(d::ENAMETOOLONG_);
    if (mkfifo(fifo, 0600) != 0 && errno != EEXIST) return Sys::fail(d::err(errno));
    struct stat st;
    if (lstat(fifo, &st) != 0 || !S_ISFIFO(st.st_mode) || st.st_uid != getuid() || (st.st_mode & 0077))
      return Sys::fail(d::EACCES_);
    threads::BlockingGuard bg(!(lflags & O_NONBLOCK));
    return host(open(fifo, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | (lflags & O_NONBLOCK)));
  }
  // Android creates a fresh report for one confirmed check. Never open a guest-provided
  // path, create the file here, or allow later writes to follow a replacement.
  if (!strcmp(host_path, "/dev/idroid-network-report")) {
    if (strcmp(g_exe_path, "/usr/libexec/idroid-installd") || (lflags & O_ACCMODE) != O_WRONLY)
      return Sys::fail(d::EACCES_);
    char file[path::kMax];
    if (snprintf(file, sizeof file, "%s/../network-check.report", path::root()) >= static_cast<int>(sizeof file))
      return Sys::fail(d::ENAMETOOLONG_);
    int fd = open(file, O_WRONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return host(fd);
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != getuid() || (st.st_mode & 0077) ||
        st.st_nlink != 1 || st.st_size != 0) {
      close(fd);
      return Sys::fail(d::EACCES_);
    }
    return host(fd);
  }
  // Only the installer daemon may publish iOS's orientation lock state to the host.
  if (!strcmp(host_path, "/dev/idroid-orientation-lock")) {
    if (strcmp(g_exe_path, "/usr/libexec/idroid-installd") || (lflags & O_ACCMODE) != O_WRONLY)
      return Sys::fail(d::EACCES_);
    char file[path::kMax];
    if (snprintf(file, sizeof file, "%s/../orientation-lock", path::root()) >= static_cast<int>(sizeof file))
      return Sys::fail(d::ENAMETOOLONG_);
    int fd = open(file, O_WRONLY | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return host(fd);
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != getuid() || (st.st_mode & 0077) ||
        st.st_nlink != 1) {
      close(fd);
      return Sys::fail(d::EACCES_);
    }
    if (ftruncate(fd, 0) != 0) {
      int err = errno;
      close(fd);
      return Sys::fail(d::err(err));
    }
    return host(fd);
  }
  if (unsigned codec = avc::requested ? avc::device_codec(host_path) : 0) {
    if (!(avc::registered.load() & codec)) return Sys::fail(d::EACCES_);
    if (!avc::is_service(g_exe_path) || (lflags & O_ACCMODE) != O_RDWR)
      return Sys::fail(d::EACCES_);
    // A reattached listener must understand the entire negotiated protocol.
    unsigned required = codec;
    if (codec == avc::kHevc && avc::active.aerial) required |= avc::kAerial;
    if (avc::active.mac) required |= avc::kSurfaces;
    return open_bridge(lflags | O_CLOEXEC, "avc.sock", 0, required);
  }
  if (!strcmp(host_path, "/dev/idroid-folder")) {
    if ((lflags & O_ACCMODE) != O_RDWR || !folder_provider()) return Sys::fail(d::EACCES_);
    return open_bridge(lflags, "folder.sock", 0);
  }
  if (bluetooth::socket_path &&
      (!strcmp(host_path, bluetooth::kCommands) || !strcmp(host_path, bluetooth::kEvents))) {
    bool commands = !strcmp(host_path, bluetooth::kCommands);
    if (!bluetooth::daemon(g_exe_path) || (lflags & O_ACCMODE) != (commands ? O_WRONLY : O_RDONLY))
      return Sys::fail(d::EACCES_);
    return host(bluetooth::open_endpoint(commands, lflags));
  }
  if (!strcmp(host_path, "/dev/idroid-camera-encoder")) return open_camera(lflags, 8);
  if (!strcmp(host_path, "/dev/idroid-camera-stream")) return open_camera(lflags, 5);
  if (!strcmp(host_path, "/dev/idroid-camera-front-stream")) return open_camera(lflags, 7);
  if (!strcmp(host_path, "/dev/idroid-camera-ultrawide-stream")) return open_camera(lflags, 6);
  if (!strcmp(host_path, "/dev/idroid-haptic")) return open_haptic(lflags);
  if (!strcmp(host_path, "/dev/idroid-mic-pcm")) return open_microphone(dflags, false);
  if (!strcmp(host_path, "/dev/idroid-mic-demand")) return open_microphone(dflags, true);
  if (!strcmp(host_path, hostlink::kAudioDevice)) {
    // The speaker is the audio server's alone: the volume link's owner is whoever holds it,
    // so nothing else may hold it first. On macOS 15+, CoreAudio hosts third-party HAL plug-ins
    // out-of-process in com.apple.audio.Core-Audio-Driver-Service.helper.
    static constexpr const char* kMacDriverHelper =
        "/System/Library/Frameworks/CoreAudio.framework/Versions/A/XPCServices/"
        "com.apple.audio.Core-Audio-Driver-Service.helper.xpc/Contents/MacOS/"
        "com.apple.audio.Core-Audio-Driver-Service.helper";
    bool allowed = identity::mac()
                       ? (!strcmp(g_exe_path, "/usr/sbin/coreaudiod") || !strcmp(g_exe_path, kMacDriverHelper))
                       : !strcmp(g_exe_path, "/usr/libexec/audiomxd");
    if (!allowed) return Sys::fail(d::EPERM_);
    return host(hostlink::audio_open(lflags & O_CLOEXEC));
  }
  if (!strcmp(host_path, hostlink::kVolumeDevice)) return host(hostlink::volume_open(lflags & O_CLOEXEC));
  if (!strcmp(host_path, "/dev/fsevents")) return host(open("/dev/null", O_RDONLY | (lflags & O_CLOEXEC)));
  if (!strcmp(host_path, torch::kDevice))
    return host(torch::open_device(lflags & O_ACCMODE, (lflags & O_CLOEXEC) != 0,
                                   (lflags & O_NONBLOCK) != 0));
  // Darwin sys/fcntl.h: O_SHLOCK and O_EXLOCK acquire a flock before
  // truncating. A failed nonblocking open must leave existing data alone.
  int lock = (dflags & d::O_EXLOCK_) ? LOCK_EX : (dflags & d::O_SHLOCK_) ? LOCK_SH : 0;
  LockedOpen reservation(lock != 0);
  if (lock && !reservation.active) return Sys::fail(d::EBUSY_);
  mode_t create_mode = narrow ? (want | 0600) : want;
  VolumeAccess opening(host_path);
  if (!opening) return Sys::fail(d::EBUSY_);
  int fd = lock ? locked_open(th, open_name, lflags, create_mode, lock, creating, pinned)
                : checked_write_open(open_name, lflags, create_mode, creating);
  if (fd >= 0 && download::writer(g_exe_path, host_path, lflags)) {
    if (int error = download::lock_writer(fd, host_path)) {
      close(fd);
      return Sys::fail(d::err(error));
    }
  }
  if (fd >= 0 && narrow && creating) d::set_guest_mode(nullptr, fd, want);
  if (fd >= 0 && creating) d::set_owner(host_path, fd, proc::cred().euid, proc::cred().egid, true, true);
  ILOG(kPath, "open %s -> %d", host_path, fd);
  return host(fd);
}

// Checks access against the guest's virtualized owner and mode (set_guest_mode widens host
// owner bits while keeping the narrower guest mode in an xattr). Returns 0 or a Darwin errno.
int access_guest(const char* host_path, int mode, bool use_effective) {
  struct stat st;
  if (stat(host_path, &st) != 0) return d::err(errno);
  if (mode == F_OK) return 0;
  if (access(host_path, mode) != 0) {
    int e = d::err(errno);
    if (e != d::EACCES_) return e;
  }
  d::apply_guest_mode(st, host_path, -1, true);
  const proc::Cred& cr = proc::cred();
  const uint32_t uid = use_effective ? cr.euid : cr.ruid;
  const uint32_t gid = use_effective ? cr.egid : cr.rgid;
  if (uid == 0) {
    if ((mode & X_OK) && !S_ISDIR(st.st_mode) && !(st.st_mode & 0111)) return d::EACCES_;
    return 0;
  }
  const int shift = st.st_uid == uid ? 6 : st.st_gid == gid ? 3 : 0;
  const uint32_t bits = (static_cast<uint32_t>(st.st_mode) >> shift) & 7;
  if ((mode & R_OK) && !(bits & 4)) return d::EACCES_;
  if ((mode & W_OK) && !(bits & 2)) return d::EACCES_;
  if ((mode & X_OK) && !(bits & 1)) return d::EACCES_;
  return 0;
}

// Match ATTR_CMN_FILEID on each mount, including a root found by openbyid_np.
void stat_volume(const char* host, d::stat64_* st) {
  bool root;
  if (int32_t dev = volume_dev(host, &root); dev >= 0) {
    st->dev = dev;
    if (root && S_ISDIR(st->mode)) st->ino = 2;
  }
}

Sys do_stat(const char* host_path, bool follow, uint64_t out, const struct stat* pre_st = nullptr) {
  struct stat st;
  int r;
  if (pre_st) {
    st = *pre_st;
    r = 0;
  } else {
    r = follow ? stat(host_path, &st) : lstat(host_path, &st);
  }
  bool raw;
  uint32_t rdev;
  if (r != 0 && errno == ENOENT && disk_node(host_path, &raw, &rdev, nullptr)) {
    disk_stat(&st, raw, rdev);
    d::stat_from_linux(st, gp<d::stat64_>(out));
    gp<d::stat64_>(out)->rdev = static_cast<int32_t>(rdev);  // Darwin's already (iokit)
    return Sys::ok();
  }
  if (r != 0 && errno == ENOENT && !strcmp(host_path, torch::kDevice)) {
    memset(&st, 0, sizeof st);
    st.st_mode = S_IFCHR | 0666;
    st.st_nlink = 1;
    st.st_ino = 0x3fe;
    st.st_rdev = 0x0f01;
    st.st_blksize = 4096;
    d::stat_from_linux(st, gp<d::stat64_>(out));
    return Sys::ok();
  }
  if (r != 0) return Sys::fail(d::err(errno));
  d::apply_guest_mode(st, host_path, -1, follow);
  d::stat_from_linux(st, gp<d::stat64_>(out));
  gp<d::stat64_>(out)->flags = d::get_guest_flags(host_path, -1, follow);
  if (int64_t sec, nsec; (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode)) &&
                         d::get_guest_crtime(host_path, -1, follow, &sec, &nsec))
    gp<d::stat64_>(out)->birthtime = {sec, nsec};
  stat_volume(host_path, gp<d::stat64_>(out));
  return Sys::ok();
}

int linux_prot(uint64_t p) { return static_cast<int>(p & 7); }

// A Linux file mapping pins the description that owns flock, even after the
// last close. XNU releases the open lock at last close (abi/openlock). Ask
// the kernel about the actual description, including dup and fork aliases.
enum class MappingLock { None, Held, Unknown };

MappingLock mapped_flock(int fd) {
  char path[64];
  path::format_proc_self_fdinfo(path, sizeof path, fd);
  int info = open(path, O_RDONLY | O_CLOEXEC);
  if (info < 0) return MappingLock::Unknown;
  char buf[1024];
  size_t keep = 0;
  MappingLock found = MappingLock::Unknown;
  for (;;) {
    ssize_t n = read(info, buf + keep, sizeof buf - keep);
    if (n < 0 && errno == EINTR) continue;
    if (!n) found = MappingLock::None;
    if (n <= 0) break;
    size_t len = keep + n;
    if (std::string_view(buf, len).find(" FLOCK ") != std::string_view::npos) {
      found = MappingLock::Held;
      break;
    }
    keep = len < 6 ? len : 6;
    memmove(buf, buf + len - keep, keep);
  }
  close(info);
  return found;
}

struct MapRequest {
  void* addr;
  size_t len;
  int prot, flags, mode, source;
  bool probe;
  off_t offset;
  char path[64];
};

// Share the mapping but not the file table. Closing a temporary reopen
// in the caller would silently drop its POSIX locks. The parent is parked
// until this child exits, and the clone uses only host syscalls.
int map_reopened(void* arg) {
  const auto& r = *static_cast<MapRequest*>(arg);
  // Only the clone's private table is affected. Provide a scratch slot
  // even if every descriptor in the parent is occupied.
  close(r.source == 0 ? 1 : 0);
  if (r.probe && mapped_flock(r.source) == MappingLock::None)
    return mmap(r.addr, r.len, r.prot, r.flags, r.source, r.offset) == MAP_FAILED ? errno : 0;
  int fd = open(r.path, r.mode | O_NONBLOCK);
  // An existing descriptor may retain access that a new open cannot get
  // (e.g. restrictive umask). Never reduce a shared mapping's maximum
  // protection or change inode permissions. Keep the original mapping
  // semantics, including Linux's retained flock, if reopening is denied.
  if (fd < 0 && errno == EACCES) fd = r.source;
  if (fd < 0) return errno;
  return mmap(r.addr, r.len, r.prot, r.flags, fd, r.offset) == MAP_FAILED ? errno : 0;
}

Lock& fd_slot(int fd);

struct MapFileMeta {
  bool is_reg = false;
  int64_t size = 0;
};

void* map_file(void* addr, size_t len, int prot, int flags, int fd, off_t off,
               MapFileMeta* meta = nullptr) {
  if (fd < 0) return mmap(addr, len, prot, flags, fd, off);
  // Keep the probe, metadata lookup, access check and clone on the same description.
  Hold slot(fd_slot(fd));
  auto record_meta = [&]() {
    if (!meta) return;
    struct stat st;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
      meta->is_reg = true;
      meta->size = static_cast<int64_t>(st.st_size);
    }
  };
  MappingLock ownership;
  {
    // Protect the probe slot from guest close/dup2 and fork from allocation
    // through release. Never keep this guard across mmap or clone.
    Hold guard(g_open_lock);
    ownership = mapped_flock(fd);
  }
  if (ownership == MappingLock::None) {
    void* r = mmap(addr, len, prot, flags, fd, off);
    if (r != MAP_FAILED) record_meta();
    return r;
  }
  int status = fcntl(fd, F_GETFL);
  if (status < 0) return MAP_FAILED;
  int mode = status & O_ACCMODE;
  if (mode == O_WRONLY || (status & O_PATH)) {
    void* r = mmap(addr, len, prot, flags, fd, off);
    if (r != MAP_FAILED) record_meta();
    return r;
  }
  if (flags & MAP_PRIVATE) mode = O_RDONLY;
  MapRequest request{addr, len, prot, flags, mode, fd, ownership == MappingLock::Unknown, off, {}};
  path::format_proc_self_fd(request.path, sizeof request.path, fd);
  alignas(16) char stack[16384];
  int pid = proc::clone_helper(map_reopened, stack + sizeof stack, CLONE_VM | CLONE_VFORK, &request);
  if (pid < 0) return MAP_FAILED;
  int result;
  do result = proc::wait_helper(pid, &status); while (result < 0 && errno == EINTR);
  if (result < 0) return MAP_FAILED;
  if (WIFEXITED(status) && !WEXITSTATUS(status)) {
    record_meta();
    return addr;  // always MAP_FIXED
  }
  errno = WIFEXITED(status) ? WEXITSTATUS(status) : EIO;
  return MAP_FAILED;
}

Sys do_mmap(const uint64_t* a) {
  uint64_t addr = a[0], len = vm::round_up(a[1]);
  int prot = linux_prot(a[2]);
  int flags = static_cast<int>(a[3]);
  int fd = static_cast<int>(a[4]);
  int64_t off = static_cast<int64_t>(a[5]);
  if (len == 0) return Sys::fail(d::EINVAL_);
  bool anon = flags & d::MAP_ANON_;
  if (flags & d::MAP_FIXED_) {
    if ((addr & (vm::kPage - 1)) || !vm::range_in_guest(addr, len)) return Sys::fail(d::EINVAL_);
    vm::note_ro_cache_write(addr, len);
  } else if (!(addr && !(addr & (vm::kPage - 1)) && vm::is_free(addr, len))) {
    bool heap = anon && vm::is_heap_tag(static_cast<uint32_t>(fd) >> 24);
    addr = vm::allocate(len, heap ? vm::kHeapRangeLo : (addr ? addr : vm::kAllocHint));
    if (!addr) return Sys::fail(d::ENOMEM_);
  }
  // JavaScriptCore remaps MAP_JIT pages into a writable alias. A private
  // executable mapping would be copied by remap, leaving the code view empty.
  bool shared = (flags & d::MAP_SHARED_) || (anon && (flags & d::MAP_JIT_));
  int lflags = MAP_FIXED | (shared ? MAP_SHARED : MAP_PRIVATE);
  if (anon) lflags |= MAP_ANONYMOUS;
  // Only large sparse anonymous reservations (e.g. WebKit's 128 GiB Gigacage) need
  // MAP_NORESERVE to bypass Linux overcommit; setting it on small stacks/heaps lets
  // mprotect(PROT_NONE) guard pages merge their anon_vma into reserve_all()'s giant
  // PROT_NONE|MAP_NORESERVE VMA, which slows down fork().
  if ((flags & d::MAP_NORESERVE_) || (anon && !shared && len >= (256ull << 20))) lflags |= MAP_NORESERVE;
  memobj::on_unmap(addr, len);
  // Code dyld maps from a file (an app's own frameworks and dylibs: everything not in the shared
  // cache or the executable, which the loader rewrites) gets the loader's rewrite too: its inline
  // TSD accesses (`mrs xN, tpidrro_el0`) read the guest thread pointer from x18, as the host's
  // TPIDRRO_EL0 is 0. Unity's UnityFramework wrote its TSD slot through it at start (Sneaky
  // Sasquatch: SIGSEGV at 0x860). Mapped writable for the rewrite, which copies only the pages it
  // changes, then given the asked protection; only the file's own bytes are scanned.
  static const uint64_t host_page = []() {
    long p = sysconf(_SC_PAGESIZE);
    return p > 0 ? static_cast<uint64_t>(p) : 4096ull;
  }();
  const bool code = !anon && !(flags & d::MAP_SHARED_) && (prot & PROT_EXEC);
  const bool need_meta = !anon && !shared && off >= 0 && (code || host_page < vm::kPage);
  MapFileMeta meta{};
  void* r = map_file(reinterpret_cast<void*>(addr), len, code ? prot | PROT_WRITE : prot, lflags,
                     anon ? -1 : fd, anon ? 0 : off, need_meta ? &meta : nullptr);
  if (r == MAP_FAILED) {
    int e = errno;
    if (!(flags & d::MAP_FIXED_)) vm::release(addr, len);
    return Sys::fail(d::err(e));
  }
  if (code) {
    if (meta.is_reg && meta.size > off) {
      uint64_t in_file = static_cast<uint64_t>(meta.size - off);
      const uint64_t bytes = (in_file < len ? in_file : len) & ~3ull;
      loader::rewrite_tpidrro(addr, bytes);
      if (prot == (PROT_READ | PROT_EXEC)) isa_compat::note_image(addr, bytes);
    }
    mprotect(r, len, prot);
  }
  // XNU arm64 uses 16 KiB pages, so the partial final 16 KiB page of a regular file is zero-filled
  // to the 16 KiB boundary. On a 4 KiB Linux host, Linux only backs through the 4 KiB boundary
  // and raises SIGBUS (BUS_ADRERR) on the remaining sub-pages of that guest page (e.g. searchd
  // mapping 8 KiB Spotlight index files with MAP_PRIVATE and a guard page at +16 KiB). Overlay
  // those sub-pages with private anonymous zero pages while leaving pages at or past
  // round_up(in_file) file-backed so out-of-range accesses still raise SIGBUS as on XNU.
  if (meta.is_reg && meta.size > off && host_page < vm::kPage) {
    const vm::Range tail = vm::private_file_tail(static_cast<uint64_t>(meta.size - off), len, host_page);
    if (tail.hi > tail.lo) {
      void* p = reinterpret_cast<void*>(addr + tail.lo);
      size_t n = static_cast<size_t>(tail.hi - tail.lo);
      if (mmap(p, n, prot, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED) {
        int e = errno;
        if (!(flags & d::MAP_FIXED_)) {
          vm::release(addr, len);
        } else {
          (void)mmap(reinterpret_cast<void*>(addr), len, PROT_NONE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
          vm::mark(addr, len, false);
        }
        memobj::bump_maps_gen();
        return Sys::fail(d::err(e));
      }
    }
  }
  vm::mark(addr, len, true);
  memobj::bump_maps_gen(addr, addr + len);
  ILOG(kVm, "mmap %#llx+%#llx prot %d flags %#x fd %d off %#llx", (unsigned long long)addr,
       (unsigned long long)len, prot, flags, fd, (unsigned long long)off);
  return Sys::ok(addr);
}

// Darwin rlimit resource numbers -> Linux.
int rlimit_resource(uint64_t r) {
  switch (r & 0xFFF) {
    case 0: return RLIMIT_CPU;
    case 1: return RLIMIT_FSIZE;
    case 2: return RLIMIT_DATA;
    case 3: return RLIMIT_STACK;
    case 4: return RLIMIT_CORE;
    case 5: return RLIMIT_AS;
    case 6: return RLIMIT_MEMLOCK;
    case 7: return RLIMIT_NPROC;
    case 8: return RLIMIT_NOFILE;
    default: return -1;
  }
}

int fcntl_flags_from_linux(int l) {
  int r = l & 3;
  if (l & O_NONBLOCK) r |= d::O_NONBLOCK_;
  if (l & O_APPEND) r |= d::O_APPEND_;
  return r;
}

void dev_synth_duplicated(int from, int to);

Sys duplicated(int from, int to, bool clofork = false) {
  if (to >= 0) {
    kevent::fd_duplicated(from, to);
    necp_duplicated(from, to, clofork);
    dev_synth_duplicated(from, to);
  }
  return host(to);
}

// All three read-modify-write paths (F_SETFL, F_SETNOSIGPIPE and FIONBIO)
// share this lock across fork and descriptor passing. Never hold it over a write.
shm::Lock* g_status_lock;

// F_SETNOSIGPIPE belongs to the open file description. On anonymous pipes there
// is no file access time to maintain, so a Linux flag hidden from Darwin keeps
// the bit across dup, fork and descriptor passing, and drops it on last close.
bool anonymous_pipe(int fd) {
  struct statfs fs;
  return fstatfs(fd, &fs) == 0 && fs.f_type == PIPEFS_MAGIC;
}

// A broken pipe still reports EPIPE. Block SIGPIPE only for this writer and
// consume only a newly pending signal before restoring the thread's mask.
template <typename Write, typename ShortWrite>
ssize_t pipe_write(int fd, Write op, ShortWrite short_write) {
  int flags = fcntl(fd, F_GETFL);
  const bool may_block = flags >= 0 && !(flags & O_NONBLOCK);
  if (flags < 0 || !(flags & O_NOATIME) || !anonymous_pipe(fd)) {
    threads::BlockingGuard bg(may_block);
    return op();
  }
  sigset_t set, old, pending;
  sigemptyset(&set);
  sigaddset(&set, SIGPIPE);
  int error = pthread_sigmask(SIG_BLOCK, &set, &old);
  if (error) {
    errno = error;
    return -1;
  }
  bool had = sigpending(&pending) != 0 || sigismember(&pending, SIGPIPE);
  ssize_t result;
  {
    threads::BlockingGuard bg(may_block);
    result = op();
  }
  int saved = errno;
  // Linux can signal after copying some bytes when the reader closes during
  // a blocking write. In that case the syscall returns progress, not EPIPE.
  // A full write cannot generate SIGPIPE: leave any external signal pending.
  if (!had && ((result < 0 && saved == EPIPE) ||
               (result > 0 && !sigpending(&pending) && sigismember(&pending, SIGPIPE) &&
                short_write(static_cast<size_t>(result))))) {
    timespec zero{};
    while (sigtimedwait(&set, nullptr, &zero) < 0 && errno == EINTR) {}
  }
  pthread_sigmask(SIG_SETMASK, &old, nullptr);
  errno = saved;
  return result;
}

// Keep validation and hole punching on one description. Closing even a
// private dup would discard POSIX record locks held by the guest process.
// Stripe by destination so unrelated close/dup calls can proceed.
Lock fd_slots[256];
Lock& fd_slot(int fd) { return fd_slots[static_cast<unsigned>(fd) % std::size(fd_slots)]; }

Sys do_fcntl(const uint64_t* a) {
  int fd = static_cast<int>(a[0]);
  int cmd = static_cast<int>(a[1]);
  uint64_t arg = a[2];
  switch (cmd) {
    case 73:  // F_SETNOSIGPIPE (Darwin sys/fcntl.h)
    case 74: {  // F_GETNOSIGPIPE
      shm::Hold hold(*g_status_lock);
      int flags = fcntl(fd, F_GETFL);
      if (flags < 0) return host(flags);
      if (!anonymous_pipe(fd)) return Sys::fail(d::EINVAL_);
      if (cmd == 74) return Sys::ok((flags & O_NOATIME) != 0);
      return host(fcntl(fd, F_SETFL, arg ? flags | O_NOATIME : flags & ~O_NOATIME));
    }
    case 0: return duplicated(fd, fcntl(fd, F_DUPFD, static_cast<int>(arg)));
    case 67: return duplicated(fd, fcntl(fd, F_DUPFD_CLOEXEC, static_cast<int>(arg)));
    case 1: {
      int flags = fcntl(fd, F_GETFD);
      return flags < 0 ? host(flags) : Sys::ok(flags | necp_clofork(fd));
    }
    case 2: {
      int r = fcntl(fd, F_SETFD, static_cast<int>(arg));
      if (!r) necp_clofork(fd, static_cast<int>(arg & 2));
      return host(r);
    }
    case 3: {
      int r = fcntl(fd, F_GETFL);
      return r < 0 ? host(r) : Sys::ok(fcntl_flags_from_linux(r));
    }
    case 4: {
      shm::Hold hold(*g_status_lock);
      int cur = fcntl(fd, F_GETFL);
      if (cur < 0) return host(cur);
      int next = d::open_flags_to_linux(static_cast<int>(arg)) & (O_NONBLOCK | O_APPEND);
      next |= cur & O_NOATIME;  // Keep the pipe's F_SETNOSIGPIPE bit.
      // Preserve Linux's O_DIRECT packet-mode flag on pipes (e.g. /dev/idroid-torch one-way opens).
      if (cur & O_DIRECT) {
        struct stat st;
        if (fstat(fd, &st) == 0 && S_ISFIFO(st.st_mode)) next |= O_DIRECT;
      }
      return host(fcntl(fd, F_SETFL, next));
    }
    case 50:    // F_GETPATH
    case 102: { // F_GETPATH_NOFIRMLINK
      char guest[path::kMax];
      if (!fd_guest_path(fd, guest)) return Sys::fail(d::EBADF_);
      // XNU reports the last path of an open, unlinked temporary file. Linux
      // appends a marker in /proc/self/fd. Only trim one, and only for an
      // unlinked regular file: a live filename can end in the same text.
      constexpr char marker[] = " (deleted)";
      constexpr size_t suffix = sizeof(marker) - 1;
      size_t len = strlen(guest);
      auto marked = [&] { return len >= suffix && !strcmp(guest + len - suffix, marker); };
      if (marked()) {
        struct stat st;
        if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_nlink == 0) {
          // Unlink may have raced the first read of a literal suffix. Only
          // remove the marker from a path sampled after seeing zero links.
          if (!fd_guest_path(fd, guest)) return Sys::fail(d::EBADF_);
          len = strlen(guest);
          if (marked()) len -= suffix;
        }
      }
      if (const char* prefix = cmd == 102 ? firmlink_mount(guest) : nullptr) {
        size_t offset = strlen(prefix);
        if (len + offset >= 1024) return Sys::fail(d::ENAMETOOLONG_);
        memmove(guest + offset, guest, len);
        memcpy(guest, prefix, offset);
        len += offset;
      }
      if (len > 1023) len = 1023;
      guest[len] = '\0';
      return copy_out(arg, guest, len + 1) ? Sys::ok() : Sys::fail(d::EFAULT_);
    }
    case 99: {  // F_PUNCHHOLE, fpunchhole_t from Darwin sys/fcntl.h
      struct Range { uint32_t flags, reserved; int64_t offset, length; } range;
      Hold guard(fd_slot(fd));
      int flags = fcntl(fd, F_GETFL);
      if (flags < 0) return Sys::fail(d::err(errno));
      if (!copy_in(&range, arg, sizeof range)) return Sys::fail(d::EFAULT_);
      if ((flags & O_ACCMODE) == O_RDONLY || range.flags || is_log_file(fd)) return Sys::fail(d::EPERM_);
      if (d::is_read_only_fd(fd)) return Sys::fail(d::EROFS_);
      struct stat st;
      if (fstat(fd, &st)) return Sys::fail(d::err(errno));
      // Use the guest volume's block size (fill_statfs), independent of
      // the host page size. Linux would silently zero a partial block.
      if (!S_ISREG(st.st_mode) || fd_is_disk(fd, &st) || range.reserved || range.offset < 0 || range.length < 0 ||
          range.offset > INT64_MAX - range.length || (range.offset | range.length) % 4096)
        return Sys::fail(d::EINVAL_);
      if (!range.length || range.offset >= st.st_size) return Sys::ok();
      return host(fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, range.offset, range.length));
    }
    case 48:   // F_NOCACHE
    case 44:   // F_RDADVISE
    case 45:   // F_RDAHEAD
    case 51:   // F_FULLFSYNC
    case 85:   // F_BARRIERFSYNC
    case 101:  // F_SPECULATIVE_READ
      return Sys::ok();
    case 68: { // F_SETSTATICCONTENT: advisory storage hint used by CoreMedia's FigFile cache
      struct stat st;
      if (fstat(fd, &st) != 0) return Sys::fail(d::err(errno));
      if (S_ISCHR(st.st_mode) || S_ISBLK(st.st_mode) || fd_is_disk(fd, &st))
        return Sys::fail(d::ENODEV_);
      if (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode) ||
          (S_ISFIFO(st.st_mode) && !anonymous_pipe(fd)))
        return Sys::ok();
      return Sys::fail(d::EBADF_);
    }
    case 59:   // F_ADDSIGS
    case 61:   // F_ADDFILESIGS
    case 97:   // F_ADDFILESIGS_RETURN (dyld: code signature registered; nothing to check)
    case 98:   // F_CHECK_LV
    case 83:   // F_ADDFILESIGS_FOR_DYLD_SIM
    case 104:  // F_ADDFILESUPPL
      if (cmd == 97 && arg) {
        // fsignatures_t.fs_file_start <- end of the signed range: say the whole file
        struct stat st;
        if (fstat(fd, &st) == 0) memcpy(gp<uint8_t>(arg), &st.st_size, 8);
      }
      return Sys::ok();
    case 7: case 8: case 9:      // F_GETLK, F_SETLK, F_SETLKW
    case 10: case 93:            // F_SETLKWTIMEOUT, F_OFD_SETLKWTIMEOUT
    case 90: case 91: case 92:    // F_OFD_SETLK, F_OFD_SETLKW, F_OFD_GETLK
      return do_fcntl_lock(fd, cmd, arg);
    case 95:   // F_SETCONFINED: the fd stays in this process (no effect here)
      return Sys::ok();
    case 96:   // F_GETCONFINED
      return Sys::ok(0);
    case 63:   // F_GETPROTECTIONCLASS
      return Sys::ok(4);  // NSFileProtectionNone... class D
    case 64:   // F_SETPROTECTIONCLASS
      return Sys::ok();
    case 53:   // F_FREEZE_FS: writes to the file system wait until F_THAW_FS (a live fsck
    case 54:   // reads the disk meanwhile). Nothing writes to a disk's image, so nothing waits.
      return Sys::ok();
    default:
      ILOG(kMissing, "fcntl cmd %d", cmd);
      return Sys::fail(d::EINVAL_);
  }
}

// Translate between Linux struct termios and Darwin 64-bit struct termios (72 bytes:
// four uint64_t flag words, uint8_t c_cc[20], 4-byte pad, two uint64_t baud rates).
struct DarwinTermios {
  uint64_t iflag;
  uint64_t oflag;
  uint64_t cflag;
  uint64_t lflag;
  uint8_t cc[20];
  uint8_t pad[4];
  uint64_t ispeed;
  uint64_t ospeed;
};
static_assert(sizeof(DarwinTermios) == 72);

struct FlagMap { uint64_t darwin; tcflag_t linux_f; };
constexpr FlagMap kTermIflags[] = {
  {0x00000001u, IGNBRK},  {0x00000002u, BRKINT},  {0x00000004u, IGNPAR},
  {0x00000008u, PARMRK},  {0x00000010u, INPCK},   {0x00000020u, ISTRIP},
  {0x00000040u, INLCR},   {0x00000080u, IGNCR},   {0x00000100u, ICRNL},
  {0x00000200u, IXON},    {0x00000400u, IXOFF},   {0x00000800u, IXANY},
  {0x00002000u, IMAXBEL}, {0x00004000u, IUTF8},
};
constexpr FlagMap kTermOflags[] = {
  {0x00000001u, OPOST},  {0x00000002u, ONLCR},  {0x00000004u, XTABS},
  {0x00000020u, ONOCR},  {0x00000040u, ONLRET},
};
constexpr FlagMap kTermCflags[] = {
  {0x00000400u, CSTOPB}, {0x00000800u, CREAD},  {0x00001000u, PARENB},
  {0x00002000u, PARODD}, {0x00004000u, HUPCL},  {0x00008000u, CLOCAL},
  {0x00030000u, CRTSCTS},
};
constexpr FlagMap kTermLflags[] = {
  {0x00000001u, ECHOKE}, {0x00000002u, ECHOE},  {0x00000004u, ECHOK},
  {0x00000008u, ECHO},   {0x00000010u, ECHONL}, {0x00000020u, ECHOPRT},
  {0x00000040u, ECHOCTL},{0x00000080u, ISIG},   {0x00000100u, ICANON},
  {0x00000400u, IEXTEN}, {0x00000800u, EXTPROC},{0x00400000u, TOSTOP},
  {0x00800000u, FLUSHO}, {0x20000000u, PENDIN}, {0x80000000u, NOFLSH},
};
struct CcMap { uint8_t darwin_idx; uint8_t linux_idx; bool raw; };
constexpr CcMap kTermCc[] = {
  {0, VEOF, false},     {1, VEOL, false},     {2, VEOL2, false},
  {3, VERASE, false},   {4, VWERASE, false},  {5, VKILL, false},
  {6, VREPRINT, false}, {8, VINTR, false},    {9, VQUIT, false},
  {10, VSUSP, false},   {12, VSTART, false},  {13, VSTOP, false},
  {14, VLNEXT, false},  {15, VDISCARD, false},{16, VMIN, true},
  {17, VTIME, true},
};
struct BaudMap { speed_t linux_b; uint64_t rate; };
constexpr BaudMap kTermBauds[] = {
  {B0, 0}, {B50, 50}, {B75, 75}, {B110, 110}, {B134, 134}, {B150, 150}, {B200, 200},
  {B300, 300}, {B600, 600}, {B1200, 1200}, {B1800, 1800}, {B2400, 2400}, {B4800, 4800},
  {B9600, 9600}, {B19200, 19200}, {B38400, 38400}, {B57600, 57600}, {B115200, 115200},
  {B230400, 230400},
};

uint64_t baud_to_darwin(speed_t b) {
  for (const auto& m : kTermBauds) if (m.linux_b == b) return m.rate;
  return 38400;
}

speed_t baud_to_linux(uint64_t rate) {
  for (const auto& m : kTermBauds) if (m.rate == rate) return m.linux_b;
  return B38400;
}

void termios_to_darwin(const struct termios& lt, DarwinTermios* dt) {
  *dt = {};
  for (const auto& m : kTermIflags) if (lt.c_iflag & m.linux_f) dt->iflag |= m.darwin;
  for (const auto& m : kTermOflags) if ((lt.c_oflag & m.linux_f) == m.linux_f) dt->oflag |= m.darwin;
  switch (lt.c_cflag & CSIZE) {
    case CS5: dt->cflag |= 0x000u; break;
    case CS6: dt->cflag |= 0x100u; break;
    case CS7: dt->cflag |= 0x200u; break;
    default:  dt->cflag |= 0x300u; break;
  }
  for (const auto& m : kTermCflags) if (lt.c_cflag & m.linux_f) dt->cflag |= m.darwin;
  for (const auto& m : kTermLflags) if (lt.c_lflag & m.linux_f) dt->lflag |= m.darwin;
  memset(dt->cc, 0xff, sizeof dt->cc);  // Darwin _POSIX_VDISABLE
  for (const auto& m : kTermCc) {
    uint8_t v = lt.c_cc[m.linux_idx];
    dt->cc[m.darwin_idx] = (!m.raw && v == 0) ? 0xffu : v;
  }
  dt->ispeed = baud_to_darwin(cfgetispeed(&lt));
  dt->ospeed = baud_to_darwin(cfgetospeed(&lt));
}

void termios_to_linux(const DarwinTermios& dt, struct termios* lt) {
  tcflag_t imask = 0, omask = 0, cmask = CSIZE, lmask = 0;
  for (const auto& m : kTermIflags) imask |= m.linux_f;
  for (const auto& m : kTermOflags) omask |= m.linux_f;
  for (const auto& m : kTermCflags) cmask |= m.linux_f;
  for (const auto& m : kTermLflags) lmask |= m.linux_f;
  lt->c_iflag &= ~imask;
  lt->c_oflag &= ~omask;
  lt->c_cflag &= ~cmask;
  lt->c_lflag &= ~lmask;
  for (const auto& m : kTermIflags) if (dt.iflag & m.darwin) lt->c_iflag |= m.linux_f;
  for (const auto& m : kTermOflags) if (dt.oflag & m.darwin) lt->c_oflag |= m.linux_f;
  switch (dt.cflag & 0x300u) {
    case 0x000u: lt->c_cflag |= CS5; break;
    case 0x100u: lt->c_cflag |= CS6; break;
    case 0x200u: lt->c_cflag |= CS7; break;
    default:     lt->c_cflag |= CS8; break;
  }
  for (const auto& m : kTermCflags) if (dt.cflag & m.darwin) lt->c_cflag |= m.linux_f;
  for (const auto& m : kTermLflags) if (dt.lflag & m.darwin) lt->c_lflag |= m.linux_f;
  for (const auto& m : kTermCc) {
    uint8_t v = dt.cc[m.darwin_idx];
    lt->c_cc[m.linux_idx] = (!m.raw && v == 0xffu) ? 0u : v;
  }
  cfsetispeed(lt, baud_to_linux(dt.ispeed));
  cfsetospeed(lt, baud_to_linux(dt.ospeed));
}

Sys do_ioctl_termios(int fd, uint32_t req, uint64_t arg) {
  if (!arg || !vm::range_in_guest(arg, sizeof(DarwinTermios))) return Sys::fail(d::EFAULT_);
  struct termios lt{};
  if (tcgetattr(fd, &lt) != 0) return Sys::fail(d::err(errno));
  if (req == 0x40487413u) {  // TIOCGETA
    DarwinTermios dt;
    termios_to_darwin(lt, &dt);
    memcpy(gp<void>(arg), &dt, sizeof dt);
    return Sys::ok();
  }
  DarwinTermios dt;
  memcpy(&dt, gp<const void>(arg), sizeof dt);
  termios_to_linux(dt, &lt);
  int act = req == 0x80487415u ? TCSADRAIN : req == 0x80487416u ? TCSAFLUSH : TCSANOW;
  return tcsetattr(fd, act, &lt) == 0 ? Sys::ok() : Sys::fail(d::err(errno));
}

// The guest's /dev has no PTY slave nodes, but ttyname(3) finds a terminal
// by scanning /dev for its device number, and shells glob /dev/tty*. After
// the real entries, list the host's live PTY slaves as ttysNNN.
//
// Synthetic progress is tracked per descriptor, not in the host directory
// offset: Linux directory cookies are opaque (an indexed ext4 directory can
// hand out hash cookies above 2^60, including an EOF cookie of
// 0x7fffffffffffffff), and some filesystems reject a seek to a synthetic
// offset, which would leave the descriptor at real EOF and repeat the
// synthetic block forever. The host descriptor simply stays at its EOF
// cookie while synthetic entries are served; a guest seek to a synthetic
// cookie (d_seekoff of a synthetic record) is intercepted in B_lseek and
// only moves this state. The association between a description and the
// synthetic cookies issued for it survives rewinds until close, so a saved
// synthetic position can be restored; a seek to anything that was not
// issued as synthetic is a real cookie and goes to the host, leaving the
// synthetic phase only once that seek succeeds. Dup aliases share one
// group, established at dup time even before enumeration begins.
constexpr off_t kDevSynthBase = off_t{1} << 60;
constexpr off_t kDevSynthDone = kDevSynthBase + 1000000;

struct DevSynthState {
  int fd = -1;
  dev_t dev = 0;
  ino_t ino = 0;
  off_t host_eof = 0;  // host cookie at real EOF; -1 until EOF is reached
  size_t index = 0;    // next synthetic entry to serve
  bool done = false;
  uint64_t group = 0;  // dup aliases of one description share a group
  bool active = false; // currently in the synthetic phase
  // Synthetic cookies actually issued for this description: indices up to
  // issued_max (basep and record d_seekoff values), plus the done cookie
  // once issued_done. Anything else is an opaque host cookie.
  size_t issued_max = 0;
  bool issued_any = false;
  bool issued_done = false;
};
uint64_t g_dev_synth_next_group = 1;
Lock g_dev_synth_lock;
std::vector<DevSynthState> g_dev_synth;

DevSynthState* dev_synth_find(int fd) {
  for (auto& st : g_dev_synth)
    if (st.fd == fd) return &st;
  return nullptr;
}

void dev_synth_drop(int fd) {
  Hold hold(g_dev_synth_lock);
  std::erase_if(g_dev_synth, [fd](const DevSynthState& st) { return st.fd == fd; });
}

// The cursor belongs to the open file description, so a dup alias shares
// it: copy the state to the new descriptor (replacing any stale state the
// target number carried), and keep aliases in step by validating against
// the shared host offset on every read.
void dev_synth_sync_group(const DevSynthState& src) {
  for (auto& other : g_dev_synth)
    if (other.fd != src.fd && other.group == src.group) {
      other.host_eof = src.host_eof;
      other.index = src.index;
      other.done = src.done;
      other.active = src.active;
      other.issued_max = src.issued_max;
      other.issued_any = src.issued_any;
      other.issued_done = src.issued_done;
    }
}

void dev_synth_duplicated(int from, int to) {
  char dir[path::kMax];
  const bool is_dev = fd_guest_path(from, dir) && !strcmp(dir, "/dev");
  Hold hold(g_dev_synth_lock);
  DevSynthState copy;
  bool have = false;
  if (DevSynthState* st = dev_synth_find(from)) {
    copy = *st;
    copy.fd = to;
    have = true;
  } else if (is_dev) {
    // Establish the shared association now, before enumeration begins,
    // so an alias duplicated early cannot replay the synthetic block.
    struct stat fst;
    if (fstat(from, &fst) == 0) {
      DevSynthState assoc;
      assoc.fd = from;
      assoc.dev = fst.st_dev;
      assoc.ino = fst.st_ino;
      assoc.host_eof = -1;
      assoc.group = g_dev_synth_next_group++;
      g_dev_synth.push_back(assoc);
      copy = assoc;
      copy.fd = to;
      have = true;
    }
  }
  std::erase_if(g_dev_synth, [to](const DevSynthState& st) { return st.fd == to; });
  if (have) g_dev_synth.push_back(copy);
}

// Serves synthetic entries starting at *index, advancing it past the ones
// written. Returns bytes written, 0 at synthetic EOF, or -1 with *err set
// when the first pending record cannot fit (matching the real helper: the
// caller must not move the position or write basep then).
int64_t dev_synth_entries(uint8_t* out, size_t cap, size_t* index, int* err) {
  std::vector<unsigned> ptns;
  if (DIR* d = opendir("/dev/pts")) {
    while (dirent* e = readdir(d)) {
      unsigned ptn = 0;
      bool digits = e->d_name[0] != 0;
      for (const char* p = e->d_name; *p; ++p) {
        if (*p < '0' || *p > '9') { digits = false; break; }
        ptn = ptn * 10 + static_cast<unsigned>(*p - '0');
      }
      if (digits) ptns.push_back(ptn);
    }
    closedir(d);
  }
  // Listing /dev/pts may be denied to the app; this process's own slave
  // descriptors are the ones ttyname(3) is looking for anyway.
  if (DIR* d = opendir("/proc/self/fd")) {
    while (dirent* e = readdir(d)) {
      char link[64], target[64];
      snprintf(link, sizeof link, "/proc/self/fd/%s", e->d_name);
      ssize_t n = readlink(link, target, sizeof target - 1);
      if (n <= 0) continue;
      target[n] = 0;
      if (strncmp(target, "/dev/pts/", 9) != 0 || !target[9]) continue;
      unsigned ptn = 0;
      bool digits = true;
      for (const char* p = target + 9; *p; ++p) {
        if (*p < '0' || *p > '9') { digits = false; break; }
        ptn = ptn * 10 + static_cast<unsigned>(*p - '0');
      }
      if (digits) ptns.push_back(ptn);
    }
    closedir(d);
  }
  std::sort(ptns.begin(), ptns.end());
  ptns.erase(std::unique(ptns.begin(), ptns.end()), ptns.end());
  size_t used = 0;
  size_t i = *index;
  for (; i < ptns.size(); ++i) {
    char name[32];
    int namlen = snprintf(name, sizeof name, "ttys%03u", ptns[i]);
    size_t rec = (21 + static_cast<size_t>(namlen) + 1 + 7) & ~size_t{7};
    if (used + rec > cap) break;
    char host[32];
    snprintf(host, sizeof host, "/dev/pts/%u", ptns[i]);
    struct stat st;
    uint64_t ino = stat(host, &st) == 0 ? static_cast<uint64_t>(st.st_ino) : 0;
    uint8_t* r = out + used;
    uint64_t seek = static_cast<uint64_t>(kDevSynthBase + static_cast<off_t>(i) + 1);
    uint16_t reclen = static_cast<uint16_t>(rec), nl = static_cast<uint16_t>(namlen);
    memcpy(r, &ino, 8);
    memcpy(r + 8, &seek, 8);
    memcpy(r + 16, &reclen, 2);
    memcpy(r + 18, &nl, 2);
    r[20] = 2;  // DT_CHR
    memcpy(r + 21, name, static_cast<size_t>(namlen) + 1);
    if (rec > 21 + static_cast<size_t>(namlen) + 1)
      memset(r + 21 + namlen + 1, 0, rec - (21 + static_cast<size_t>(namlen) + 1));
    used += rec;
  }
  if (used == 0 && i < ptns.size()) {
    *err = d::EINVAL_;
    return -1;
  }
  *index = i;
  return static_cast<int64_t>(used);
}

// TIOCGETD and TIOCSETD: Darwin's TTYDISC (0) is Linux's N_TTY, the only line
// discipline a host pty has. stty asks for it before changing terminal modes.
Sys do_ioctl_ldisc(int fd, uint32_t req, uint64_t arg) {
  if (!arg || !vm::range_in_guest(arg, 4)) return Sys::fail(d::EFAULT_);
  struct termios lt{};
  if (tcgetattr(fd, &lt) != 0) return Sys::fail(d::err(errno));
  if (req == 0x4004741au) {  // TIOCGETD
    int32_t ldisc = 0;       // TTYDISC
    memcpy(gp<void>(arg), &ldisc, 4);
    return Sys::ok();
  }
  int32_t ldisc = 0;
  memcpy(&ldisc, gp<const void>(arg), 4);
  return ldisc == 0 ? Sys::ok() : Sys::fail(d::ENXIO_);
}

Sys do_getdirentries64(const uint64_t* a) {
  const int fd = static_cast<int>(a[0]);
  char dev_dir[path::kMax];
  const bool have_guest_path = fd_guest_path(fd, dev_dir);
  const bool is_dev = have_guest_path && !strcmp(dev_dir, "/dev");
  int64_t base = 0;
  int64_t n;
  if (is_dev) {
    Hold hold(g_dev_synth_lock);
    struct stat fst;
    const bool have_stat = fstat(fd, &fst) == 0;
    DevSynthState* st = dev_synth_find(fd);
    if (st && (!have_stat || st->dev != fst.st_dev || st->ino != fst.st_ino)) {
      std::erase_if(g_dev_synth, [fd](const DevSynthState& x) { return x.fd == fd; });
      st = nullptr;
    }
    if (st && st->active && st->host_eof >= 0 &&
        lseek(fd, 0, SEEK_CUR) != st->host_eof) {
      // The shared host offset moved under us (an alias seeked in the
      // real phase): suspend synthetic enumeration, keep the association.
      st->active = false;
      dev_synth_sync_group(*st);
    }
    if (st && st->active) {
      // Synthetic phase: the host descriptor stays at its EOF cookie.
      base = st->done ? kDevSynthDone
                      : kDevSynthBase + static_cast<off_t>(st->index);
      if (st->done) {
        n = 0;
      } else {
        int e = 0;
        n = dev_synth_entries(gp<uint8_t>(a[1]), static_cast<size_t>(a[2]),
                              &st->index, &e);
        if (n < 0) return Sys::fail(e);
        if (n == 0) {
          st->done = true;
          st->issued_done = true;
        }
        st->issued_any = true;
        if (st->index > st->issued_max) st->issued_max = st->index;
        dev_synth_sync_group(*st);
      }
    } else {
      int e = 0;
      n = bsd_fd::getdirentries64(fd, gp<uint8_t>(a[1]), a[2],
                                  a[3] ? &base : nullptr, &e);
      if (n < 0) return Sys::fail(e);
      if (n == 0 && have_stat) {
        // Real EOF: serve the synthetic phase, but commit the state only
        // after a successful read. A short buffer fails with EINVAL and
        // must leave the reported offset (and basep) exactly as it was,
        // like the real helper; a larger retry then re-enters here.
        size_t index = 0;
        int se = 0;
        n = dev_synth_entries(gp<uint8_t>(a[1]), static_cast<size_t>(a[2]),
                              &index, &se);
        if (n < 0) return Sys::fail(se);
        base = kDevSynthBase;
        if (!st) {
          DevSynthState fresh;
          fresh.fd = fd;
          fresh.dev = fst.st_dev;
          fresh.ino = fst.st_ino;
          fresh.group = g_dev_synth_next_group++;
          g_dev_synth.push_back(fresh);
          st = &g_dev_synth.back();
        }
        st->host_eof = lseek(fd, 0, SEEK_CUR);
        st->index = index;
        st->done = n == 0;
        st->active = true;
        st->issued_any = true;
        if (index > st->issued_max) st->issued_max = index;
        if (n == 0) st->issued_done = true;
        dev_synth_sync_group(*st);
      }
    }
  } else {
    int e = 0;
    n = bsd_fd::getdirentries64(fd, gp<uint8_t>(a[1]), a[2], a[3] ? &base : nullptr, &e);
    if (n < 0) return Sys::fail(e);
  }
  if (a[3]) memcpy(gp<uint8_t>(a[3]), &base, 8);
  // What the read returned names files: their inodes are worth keeping, so that a call
  // that comes back with one (openbyid_np) can find the file again. The folder is the one the
  // descriptor names, and only a descriptor that names one of the guest's has such a name:
  // without it there is nothing to put a listed entry under, and no table to fill.
  char dir[path::kMax];
  if (have_guest_path) strcpy(dir, dev_dir);
  if (n > 0 && have_guest_path) {
    uint8_t* block = gp<uint8_t>(a[1]);
    const int32_t fsid = volume_dev(static_cast<int>(a[0]));
    char g[path::kMax];
    const size_t dlen = (dir[0] == '/' && dir[1] == '\0') ? 0 : strlen(dir);
    if (dlen + 2 < sizeof g) {
      if (dlen) memcpy(g, dir, dlen);
      g[dlen] = '/';
      const size_t base_len = dlen + 1;
      size_t at = 0;
      bsd_fd::Listed e;
      const uint64_t root_id = 2;
      while (at < static_cast<size_t>(n)) {
        size_t record = at;
        if (!bsd_fd::listed_at(block, static_cast<size_t>(n), &at, &e)) break;
        if (!e.namlen) continue;
        if (bsd_fd::listed_is_dot(e)) {
          // Match stat(".") and stat(".."), even at the guest root.
          bool root = volume_root(dir);
          if (e.namlen == 2 && dlen) {
            char* slash = strrchr(dir, '/');
            root = slash == dir;
            if (slash && !root) {
              *slash = 0;
              root = volume_root(dir);
              *slash = '/';
            }
          }
          if (root) memcpy(block + record, &root_id, sizeof root_id);
          continue;
        }
        if (base_len + e.namlen < sizeof g) {
          memcpy(g + base_len, e.name, e.namlen);
          g[base_len + e.namlen] = '\0';
          struct stat entry;
          if (volume_root(g) && !fstatat(static_cast<int>(a[0]), e.name, &entry, AT_SYMLINK_NOFOLLOW) &&
              S_ISDIR(entry.st_mode)) memcpy(block + record, &root_id, sizeof root_id);
          else note_inode_path(fsid, e.ino, g);
        }
      }
    }
  }
  return Sys::ok(static_cast<uint64_t>(n));
}

// ulock: the low byte of op is the type (XNU: 1 COMPARE_AND_WAIT, 2 UNFAIR_LOCK,
// 3 COMPARE_AND_WAIT_SHARED, 4 UNFAIR_LOCK64_SHARED, 5 COMPARE_AND_WAIT64,
// 6 COMPARE_AND_WAIT64_SHARED); ULF_* flags above it. With ULF_NO_ERRNO (0x01000000) an
// error is the negative return value, not errno.
bool ulock_shared(uint32_t type) { return type == 3 || type == 4 || type == 6; }
bool ulock_64(uint32_t type) { return type == 4 || type == 5 || type == 6; }

Sys ulock_result(uint32_t op, int err, uint64_t value = 0) {
  if (!err) return Sys::ok(value);
  if (op & 0x01000000u) return Sys::ok(static_cast<uint64_t>(-static_cast<int64_t>(err)));
  return Sys::fail(err);
}

// psynch condition variables (pthread condvars over non-ulock mutexes). The userspace
// side keeps the L/S/U sequence words; an ordinary signaller advances U before calling in. A
// waiter sleeps on U (a shared futex: process-shared condvars live in shared memory)
// for the value it saw, so a signal that came first is never lost, and returns EINTR:
// libpthread treats that as a wakeup and settles S itself (one waiter fewer).
uint32_t* cv_useq(uint64_t cv) {
  uint32_t bits;
  memcpy(&bits, reinterpret_cast<void*>(cv + 12), 4);
  bool misalign = (bits >> 29) & 1;
  return reinterpret_cast<uint32_t*>(cv + (misalign ? 24 : 32));
}

Sys psynch_mutexdrop(uint64_t m);

Sys psynch_cvwait(const uint64_t* a) {
  // (cv, cvlsgen, cvugen, mutex, mugen, flags, sec, nsec)
  uint32_t* u = cv_useq(a[0]);
  uint32_t seen = static_cast<uint32_t>(a[2]);
  int64_t sec = static_cast<int64_t>(a[6]);
  int32_t nsec = static_cast<int32_t>(a[7]);
  struct timespec ts{static_cast<time_t>(sec), nsec}, *tp = (sec || nsec) ? &ts : nullptr;
  // A mutex passed in had waiters when libpthread released it: the kernel hands it on
  // (XNU's mutexdrop) before the waiter sleeps.
  if (a[3]) psynch_mutexdrop(a[3]);
  threads::BlockingGuard bg;
  long r = syscall(SYS_futex, u, FUTEX_WAIT, seen, tp, nullptr, 0);
  if (r != 0 && errno == ETIMEDOUT) return Sys::fail(d::ETIMEDOUT_);
  return Sys::fail(d::EINTR_);
}

Sys psynch_cvwake(uint64_t cv, bool all) {
  syscall(SYS_futex, cv_useq(cv), FUTEX_WAKE, all ? INT32_MAX : 1, nullptr, nullptr, 0);
  return Sys::ok(0);
}

Sys psynch_cvsignal(const uint64_t* a) {
  if (!a[3]) return psynch_cvwake(a[0], false);

  // We deliver directed signals as broadcasts. Unlike pthread_cond_broadcast,
  // pthread_cond_signal_thread_np does not advance U before entering the kernel.
  // Publish the signaller's L before waking: a waiter may have released its
  // mutex and sampled U without having reached FUTEX_WAIT yet.
  if (!vm::range_in_guest(a[0], 48)) return Sys::fail(d::EFAULT_);
  uint32_t bits = 0;
  iovec local{&bits, sizeof bits}, remote{reinterpret_cast<void*>(a[0] + 12), sizeof bits};
  if (process_vm_readv(getpid(), &local, 1, &remote, 1, 0) != sizeof bits) return Sys::fail(d::EFAULT_);
  uint64_t u_addr = a[0] + (((bits >> 29) & 1) ? 24 : 32);
  if ((u_addr & 3) || !vm::range_in_guest(u_addr, 4)) return Sys::fail(d::EFAULT_);
  uint32_t* u = reinterpret_cast<uint32_t*>(u_addr);

  uint32_t seen = static_cast<uint32_t>(a[2]);
  uint32_t limit = static_cast<uint32_t>(a[1]) & ~0xffu;
  for (int faults = 0; static_cast<int32_t>(limit - seen) > 0;) {
    int r = idroid_guest_cas32(u, &seen, limit);
    if (r > 0) break;
    if (r < 0) {
      // Retry briefly in case another thread concurrently restored a CoW snapshot page
      // right before our fault reached memobj::on_write_fault().
      if (++faults >= 3) return Sys::fail(d::EFAULT_);
      sched_yield();
    }
  }
  syscall(SYS_futex, u, FUTEX_WAKE, INT32_MAX, nullptr, nullptr, 0);
  return Sys::ok(0);
}

// psynch mutexes (fairshare and firstfit policies, chosen per mutex). The userspace side
// keeps the sequence words; the kernel only parks lockers and hands the lock on. Here a
// mutex's handoffs are counted (a drop that comes before its waiter is not lost): a
// waiter takes one and returns, and libpthread then takes the lock or, if another
// thread got it first (firstfit), waits again.
struct MutexGrant {
  std::atomic<uint64_t> addr{0};
  std::atomic<uint32_t> grants{0};
};
constexpr int kMutexSlots = 4096;
MutexGrant g_mutex_grants[kMutexSlots];

MutexGrant* mutex_slot(uint64_t m) {
  uint32_t h = static_cast<uint32_t>((m >> 3) * 2654435761u) % kMutexSlots;
  for (int i = 0; i < kMutexSlots; ++i) {
    MutexGrant& g = g_mutex_grants[(h + i) % kMutexSlots];
    uint64_t cur = g.addr.load();
    if (cur == m) return &g;
    if (cur == 0) {
      uint64_t zero = 0;
      if (g.addr.compare_exchange_strong(zero, m) || zero == m) return &g;
    }
  }
  return nullptr;
}

// psynch read-write locks. libpthread keeps the lock's L/S/U sequence words and comes here
// only when a locker has to wait (psynch_rw_rdlock, psynch_rw_wrlock) or when the last
// holder leaves a lock that has waiters (psynch_rw_unlock: U has reached S and L carries
// K, E or W). What XNU's kern_synch.c does is done here: lockers queue by their sequence
// number; an unlock that finds all of them (L - U) queued grants the lowest, one writer or
// every reader below the lowest writer, and answers the bits libpthread folds into L and S;
// an unlock that came before its lockers is kept (a prepost) and granted by the locker
// that completes the count. After readers were granted with no writer behind them, a reader
// that still saw the K bit is let through at once (the overlap).
//
// A lock is known by its address in this process: one that processes share is not carried
// across them.
constexpr uint32_t kRwInc = 0x100, kRwCount = ~0xffu;
constexpr uint32_t kRwlK = 0x01, kRwlE = 0x02, kRwlW = 0x04, kRwlM = 0x40, kRwlI = 0x80;
constexpr uint32_t kRwsS = 0x01, kRwsSave = 0x04;

bool rw_lower(uint32_t x, uint32_t y) {
  x &= kRwCount, y &= kRwCount;
  return x < y ? (y - x) < (kRwCount / 2) : (x - y) > (kRwCount / 2);
}
bool rw_higher(uint32_t x, uint32_t y) {
  x &= kRwCount, y &= kRwCount;
  return x > y ? (x - y) < (kRwCount / 2) : (y - x) > (kRwCount / 2);
}
bool rw_same(uint32_t x, uint32_t y) { return (x & kRwCount) == (y & kRwCount); }

// How many lockers lie between two sequence words.
uint32_t rw_diff(uint32_t upto, uint32_t lowest) {
  upto &= kRwCount, lowest &= kRwCount;
  if (upto == lowest) return 0;
  if (rw_lower(upto, lowest)) std::swap(upto, lowest);
  uint32_t d = upto > lowest ? upto - lowest : (kRwCount - lowest) + upto + kRwInc;
  return d >> 8;
}

struct RwWaiter {
  RwWaiter* next = nullptr;
  uint32_t seq = 0;
  uint32_t bits = 0;  // what its call answers
  std::atomic<uint32_t> granted{0};
};

struct RwQueue {
  uint64_t addr = 0;
  RwWaiter* first[2] = {nullptr, nullptr};  // readers, writers: by sequence number
  uint32_t count[2] = {0, 0};
  bool init_cleared = false;   // the lock was seen reset (I bit) and what was kept is dropped
  bool overlap_guard = false;  // readers were granted and no writer waits
  uint32_t next_seq = kRwsS, last_seq = kRwsS, last_unlock_seq = kRwlI;
  uint32_t prepost_count = 0, prepost_lseq = 0, prepost_sseq = kRwsS;
  int64_t used_at = 0;  // seconds

  bool in_use() const { return count[0] || count[1] || prepost_count; }
  void clear() {
    next_seq = kRwsS, overlap_guard = false;
    prepost_count = 0, prepost_lseq = 0, prepost_sseq = kRwsS;
    last_unlock_seq = kRwlI, last_seq = kRwsS;
  }
};
constexpr int kRwQueues = 512;
constexpr int64_t kRwIdleSeconds = 10;  // XNU frees a queue nobody used for this long
RwQueue g_rw_queues[kRwQueues];
Lock g_rw_lock;

void rw_table_lock() { g_rw_lock.lock(); }
void rw_table_unlock() { g_rw_lock.unlock(); }

// The lock's queue, made if it has none. Null when every queue has waiters.
RwQueue* rw_queue(uint64_t addr) {
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  RwQueue* spare = nullptr;
  for (auto& q : g_rw_queues) {
    if (q.addr == addr) {
      // Left alone this long, it is the kernel's freed one: the lock starts over.
      if (!q.in_use() && now.tv_sec - q.used_at >= kRwIdleSeconds) {
        q.clear();
        q.init_cleared = false;
      }
      q.used_at = now.tv_sec;
      return &q;
    }
    if (q.in_use()) continue;
    // One never used, or else the one left alone the longest.
    if (!spare || (spare->addr && (!q.addr || q.used_at < spare->used_at))) spare = &q;
  }
  if (!spare) return nullptr;
  spare->clear();
  spare->init_cleared = false;
  spare->addr = addr;
  spare->used_at = now.tv_sec;
  return spare;
}

void rw_enqueue(RwQueue& q, int kind, RwWaiter* w) {
  RwWaiter** at = &q.first[kind];
  while (*at && !rw_higher((*at)->seq, w->seq)) at = &(*at)->next;
  w->next = *at;
  *at = w;
  ++q.count[kind];
}

// The first waiter of a kind leaves with `bits`.
void rw_wake_first(RwQueue& q, int kind, uint32_t bits) {
  RwWaiter* w = q.first[kind];
  q.first[kind] = w->next;
  --q.count[kind];
  w->bits = bits;
  w->granted.store(1, std::memory_order_release);
  syscall(SYS_futex, &w->granted, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
}

// Waiters of a kind up to a sequence number.
uint32_t rw_count_to(const RwQueue& q, int kind, uint32_t upto) {
  if (!q.count[kind] || rw_higher(q.first[kind]->seq, upto)) return 0;
  uint32_t n = 0;
  for (RwWaiter* w = q.first[kind]; w; w = w->next) {
    if (rw_higher(w->seq, upto)) break;
    ++n;
    if (rw_same(w->seq, upto)) break;
  }
  return n;
}

// The lock was reset in userspace (I bit): the first call to notice drops what was kept.
bool rw_check_init(RwQueue& q, uint32_t lgen) {
  if (!(lgen & kRwlI)) return false;
  if (!q.init_cleared) {
    q.clear();
    q.init_cleared = true;
  }
  return true;
}

// An unlock's grants (XNU: kwq_handle_unlock). `self` is -1 for an unlock; for a locker
// that completes a prepost it is its kind (0 reader, 1 writer) and `self_seq` its sequence
// number, and `self_granted` says whether it is among those granted. The update bits.
uint32_t rw_grant(RwQueue& q, uint32_t rw_wc, int self, uint32_t self_seq, bool* self_granted) {
  q.last_seq = rw_wc;
  q.last_unlock_seq = rw_wc & kRwCount;
  q.overlap_guard = false;
  if (self_granted) *self_granted = false;

  bool present[2];
  uint32_t low[2] = {0, 0};
  for (int k = 0; k < 2; ++k) {
    present[k] = q.count[k] || self == k;
    if (!present[k]) continue;
    low[k] = q.count[k] ? q.first[k]->seq : self_seq;
    if (q.count[k] && self == k && rw_lower(self_seq, low[k])) low[k] = self_seq;
  }
  if (!present[0] && !present[1]) return 0;

  uint32_t bits = 0;
  if (present[0] && !(present[1] && rw_lower(low[1], low[0]))) {
    // Readers: all of them, or those below the lowest writer.
    uint32_t n;
    bool mine = false;
    if (present[1]) {
      bits |= kRwlW | kRwlK;
      n = rw_count_to(q, 0, low[1]);
      mine = self == 0 && rw_lower(self_seq, low[1]);
    } else {
      q.overlap_guard = true;
      n = q.count[0];
      mine = self == 0;
    }
    if (mine) ++n;
    bits += n << 8;
    q.next_seq = (rw_wc & kRwCount) + bits;
    if (mine && self_granted) *self_granted = true;
    while (q.count[0] && (!present[1] || rw_lower(q.first[0]->seq, low[1]))) rw_wake_first(q, 0, bits);
  } else {
    // One writer.
    bits = kRwInc | kRwlK | kRwlE;
    if (self == 1 && low[1] == (self_seq & kRwCount)) {
      if (q.count[1]) bits |= kRwlW;
      if (self_granted) *self_granted = true;
    } else {
      if (q.count[1] > 1 || self == 1) bits |= kRwlW;
      rw_wake_first(q, 1, bits);
    }
    q.next_seq = (rw_wc & kRwCount) + bits;
  }
  return bits;
}

Sys psynch_rw_lock(int kind, const uint64_t* a) {
  // (rwlock, lgenval, ugenval, rw_wc, flags)
  uint32_t lgen = static_cast<uint32_t>(a[1]), rw_wc = static_cast<uint32_t>(a[3]);
  uint32_t seq = lgen & kRwCount;
  RwWaiter self;
  self.seq = seq;

  rw_table_lock();
  RwQueue* q = rw_queue(a[0]);
  if (!q) {
    rw_table_unlock();
    logf("psynch rwlock %#llx: every queue is in use", static_cast<unsigned long long>(a[0]));
    return Sys::fail(d::ENOMEM_);
  }
  rw_check_init(*q, lgen);

  // A reader after readers were granted with no writer behind them: through at once.
  if (kind == 0 && q->overlap_guard && !(rw_wc & kRwsSave) && !(lgen & kRwlW) &&
      (rw_lower(rw_wc, q->next_seq) || rw_same(rw_wc, q->next_seq) ||
       rw_higher(q->last_seq, rw_wc) || rw_same(q->last_seq, rw_wc))) {
    q->next_seq += kRwInc;
    uint32_t bits = kRwInc | (q->next_seq & 0xff) | kRwlM;
    rw_table_unlock();
    return Sys::ok(bits);
  }

  // An unlock came before its lockers: the one that completes their count grants.
  if (q->prepost_count && (rw_lower(seq, q->prepost_lseq) || rw_same(seq, q->prepost_lseq))) {
    if (--q->prepost_count == 0) {
      uint32_t sseq = q->prepost_sseq;
      q->prepost_lseq = 0, q->prepost_sseq = kRwsS;
      q->init_cleared = false;
      bool mine = false;
      uint32_t bits = rw_grant(*q, sseq, kind, seq, &mine);
      if (mine) {
        rw_table_unlock();
        return Sys::ok(bits);
      }
    }
  }

  rw_enqueue(*q, kind, &self);
  rw_table_unlock();
  while (!self.granted.load(std::memory_order_acquire)) {
    threads::BlockingGuard bg;
    syscall(SYS_futex, &self.granted, FUTEX_WAIT_PRIVATE, 0, nullptr, nullptr, 0);
  }
  return Sys::ok(self.bits);
}

Sys psynch_rw_unlock(const uint64_t* a) {
  // (rwlock, lgenval, ugenval, rw_wc, flags)
  uint32_t lgen = static_cast<uint32_t>(a[1]), ugen = static_cast<uint32_t>(a[2]);
  uint32_t rw_wc = static_cast<uint32_t>(a[3]);
  uint32_t seq = lgen & kRwCount;

  rw_table_lock();
  RwQueue* q = rw_queue(a[0]);
  if (!q) {
    rw_table_unlock();
    logf("psynch rwlock %#llx: every queue is in use", static_cast<unsigned long long>(a[0]));
    return Sys::fail(d::ENOMEM_);
  }
  bool init = rw_check_init(*q, lgen);
  uint32_t bits = 0;
  // Older than the last unlock handled: a spurious one.
  if (q->last_unlock_seq == kRwlI || !rw_lower(ugen, q->last_unlock_seq)) {
    uint32_t want = rw_diff(lgen, ugen);
    uint32_t have = rw_count_to(*q, 0, seq);
    if (have < want) have += rw_count_to(*q, 1, seq);
    if (have == 0 || have < want) {
      // Lockers still on their way in: kept for them.
      if ((q->prepost_sseq & kRwsS) || rw_higher(rw_wc, q->prepost_sseq) || rw_same(rw_wc, q->prepost_sseq)) {
        q->prepost_count = want - have;
        q->prepost_lseq = seq;
        q->prepost_sseq = rw_wc;
        bits = lgen;
      }
    } else {
      if (init) q->init_cleared = false;
      q->prepost_count = 0, q->prepost_lseq = 0, q->prepost_sseq = kRwsS;
      bits = rw_grant(*q, rw_wc, -1, 0, nullptr);
    }
  }
  rw_table_unlock();
  return Sys::ok(bits);
}

// Waiters per unfair-lock address in this process. XNU returns how many waiters remain
// after this one leaves: libplatform keeps the lock's "waiters" bit from it (its unlock
// then wakes the next one), and pthread_dependency_wait_np accepts only 0.
struct UlockWaiters {
  uint64_t addr;
  int32_t n;
};
constexpr int kUlockSlots = 512;
UlockWaiters g_ulock_waiters[kUlockSlots];
Lock g_ulock_waiters_lock;

}  // namespace

// Serialize pipe creation and retirement with fork, never a socket or
// fence wait. The high slots also keep guest fd operations off the pipe.
VideoFence::VideoFence() {
  Hold hold(g_open_lock);
  int pair[2];
  if (g_execing || pipe2(pair, O_CLOEXEC | O_NONBLOCK)) return;
  reader = fcntl(pair[0], F_DUPFD_CLOEXEC, fileport::kPrivate);
  if (reader >= 0) writer = fcntl(pair[1], F_DUPFD_CLOEXEC, fileport::kPrivate);
  close(pair[0]);
  close(pair[1]);
  if (writer < 0) {
    if (reader >= 0) close(std::exchange(reader, -1));
    return;
  }
  g_pending_opens.push_back(reader);
  g_pending_opens.push_back(writer);
  ++g_opening;
}

void VideoFence::drop_reader() {
  Hold hold(g_open_lock);
  std::erase(g_pending_opens, reader);
  close(std::exchange(reader, -1));
}

VideoFence::~VideoFence() {
  if (writer < 0) return;
  Hold hold(g_open_lock);
  if (reader >= 0) {
    std::erase(g_pending_opens, reader);
    close(reader);
  }
  std::erase(g_pending_opens, writer);
  close(writer);
  --g_opening;
}

// SETEXEC can otherwise replace a descriptor under an outstanding flock
// and unmap the waiting thread's stack before the syscall returns.
bool begin_open_exec() {
  Hold hold(g_open_lock);
  if (g_opening || g_execing) return false;
  g_execing = true;
  return true;
}
void end_open_exec() {
  Hold hold(g_open_lock);
  g_execing = false;
}
void open_before_fork() {
  g_open_lock.lock();
  // Also freeze the synthetic /dev cursor table: the child must not
  // inherit g_dev_synth_lock locked by a thread that exists only in the
  // parent (every close takes it), nor a vector mid-mutation.
  g_dev_synth_lock.lock();
}
void open_after_fork(bool child) {
  if (child) {
    for (int fd : g_pending_opens) close(fd);
    g_pending_opens.clear();
    g_opening = 0;
    g_execing = false;
  }
  g_dev_synth_lock.unlock();
  g_open_lock.unlock();
}

int spawn_open(const char* name, int flags, unsigned mode) {
  // As do_open: nothing written, made or truncated on a read-only volume (an attached disk
  // image, whose files an eject or the next boot deletes; the sealed System volume), and under
  // /Volumes opened through its pinned folder with nothing held (pin_volume_path).
  bool created = false;
  if ((flags & O_ACCMODE) != O_RDONLY || (flags & (O_CREAT | O_TRUNC | O_APPEND))) {
    VolumePin pin(name);
    if (pin.fd == -2) {
      errno = pin.err;
      return -1;
    }
    if (pin.fd >= 0) return checked_write_open(pin.name, flags, mode, created);
    if (d::is_read_only_host_path(name)) {
      errno = EROFS;
      return -1;
    }
  }
  VolumeAccess opening(name);
  if (!opening) {
    errno = EBUSY;
    return -1;
  }
  return checked_write_open(name, flags, mode, created);
}

Sys checked_truncate(const char* name, int64_t length) {
  const auto& cr = proc::cred();
  if (!cr.euid) return host(truncate(name, length));
  Hold hold(g_open_lock);
  struct Request {
    const char* path;
    int64_t length;
    uid_t uid;
    gid_t gid;
    bool private_table;
  } request{name, length, cr.euid, cr.egid, false};
  auto run = [](void* arg) -> int {
    auto& r = *static_cast<Request*>(arg);
    if (r.private_table) {
      close(0);
      shm::clear_tid_cache();
    }
    int path = open(r.path, O_PATH | O_CLOEXEC);
    if (path < 0) return errno;
    char link[64];
    path::format_proc_self_fd(link, sizeof link, path);
    shm::Hold mode_guard(*g_open_mode_lock);
    int error = write_denied(link, -1, r.uid, r.gid);
    if (!error && truncate(link, r.length)) error = errno;
    close(path);
    return error;
  };
  int error = run(&request);
  if (error == EMFILE) {
    // Pathname truncation needs no free caller slot. Borrow one in
    // a private file table without dropping the caller's record locks.
    request.private_table = true;
    alignas(16) char stack[16384];
    int pid = proc::clone_helper(run, stack + sizeof stack, CLONE_VM | CLONE_VFORK, &request);
    shm::clear_tid_cache();
    if (pid < 0) return host(-1);
    int status, result;
    do result = proc::wait_helper(pid, &status); while (result < 0 && errno == EINTR);
    if (result < 0) return host(-1);
    error = WIFEXITED(status) ? WEXITSTATUS(status) : EIO;
  }
  return error ? Sys::fail(d::err(error)) : Sys::ok();
}

bool is_open_receiver(int fd) {
  if (fd < fileport::kPrivate) return false;
  Hold hold(g_open_lock);
  for (int pending : g_pending_opens)
    if (pending == fd) return true;
  return false;
}

bool synthetic_device(const char* host_path) {
  bool raw;
  uint32_t rdev;
  return !strcmp(host_path, torch::kDevice) || disk_node(host_path, &raw, &rdev, nullptr);
}

bool is_anonymous_pipe(int fd) { return anonymous_pipe(fd); }

void init_status_lock() {
  g_status_lock = new (shm::alloc(sizeof(shm::Lock))) shm::Lock();
  g_open_mode_lock = new (shm::alloc(sizeof(shm::Lock))) shm::Lock();
}

void reset_sync_after_fork() {
  bsd_aio::reset();
  memobj::reset_lock_after_fork();
  vm::reset_reclaim_lock_after_fork();
  for (auto& w : g_ulock_waiters) w = {0, 0};
  new (&g_ulock_waiters_lock) Lock();
  for (auto& g : g_mutex_grants) {
    g.addr.store(0);
    g.grants.store(0);
  }
  for (auto& q : g_rw_queues) q = RwQueue{};
  new (&g_rw_lock) Lock();
}

void reset_fd_slots_after_fork() {
  for (auto& slot : fd_slots) new (&slot) Lock();
}

int close_guest_slot(int fd) {
  if (gpu::is_host_pidfd(fd)) { errno = EBADF; return -1; }
  Hold guard(fd_slot(fd));
  return change_fd(fd, [&] { return close(fd); });
}

int replace_guest_slot(int from, int to, int flags) {
  if (gpu::is_host_pidfd(from) || gpu::is_host_pidfd(to)) { errno = EBADF; return -1; }
  Hold guard(fd_slot(to));
  return change_fd(to, [&] { return flags ? dup3(from, to, flags) : dup2(from, to); });
}

namespace {

Sys psynch_mutexwait(uint64_t m) {
  MutexGrant* g = mutex_slot(m);
  if (!g) return Sys::fail(d::ENOMEM_);
  while (true) {
    uint32_t v = g->grants.load();
    if (v > 0) {
      if (g->grants.compare_exchange_weak(v, v - 1)) return Sys::ok(0);
      continue;
    }
    threads::BlockingGuard bg;
    syscall(SYS_futex, &g->grants, FUTEX_WAIT_PRIVATE, 0, nullptr, nullptr, 0);
  }
}

Sys psynch_mutexdrop(uint64_t m) {
  MutexGrant* g = mutex_slot(m);
  if (!g) return Sys::fail(d::ENOMEM_);
  g->grants.fetch_add(1);
  syscall(SYS_futex, &g->grants, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
  return Sys::ok(0);
}

void ulock_waiter_enter(uint64_t addr) {
  Hold h(g_ulock_waiters_lock);
  int free_slot = -1;
  for (int i = 0; i < kUlockSlots; ++i) {
    if (g_ulock_waiters[i].n > 0 && g_ulock_waiters[i].addr == addr) {
      ++g_ulock_waiters[i].n;
      return;
    }
    if (free_slot < 0 && g_ulock_waiters[i].n == 0) free_slot = i;
  }
  if (free_slot >= 0) g_ulock_waiters[free_slot] = {addr, 1};
}

// Leaves and returns the waiters that remain.
int ulock_waiter_leave(uint64_t addr) {
  Hold h(g_ulock_waiters_lock);
  int left = 0;
  for (auto& w : g_ulock_waiters)
    if (w.n > 0 && w.addr == addr) {
      left = --w.n;
      break;
    }
  return left;
}

Sys do_ulock_wait(uint32_t op, uint64_t addr, uint64_t value, uint64_t timeout_ns) {
  uint32_t type = op & 0xFF;
  bool shared = ulock_shared(type);
  if (!vm::range_in_guest(addr, ulock_64(type) ? 8 : 4)) return ulock_result(op, d::EFAULT_);
  if (ulock_64(type)) {
    uint64_t cur;
    memcpy(&cur, gp<uint8_t>(addr), 8);
    if (cur != value) return ulock_result(op, 0);
  }
  struct timespec ts, *tp = nullptr;
  if (timeout_ns) {
    ts.tv_sec = static_cast<time_t>(timeout_ns / 1000000000ull);
    ts.tv_nsec = static_cast<long>(timeout_ns % 1000000000ull);
    tp = &ts;
  }
  // Unfair locks report the waiters that remain (process-private ones are counted here;
  // a shared one across processes reports one, which costs at most a needless wake).
  bool unfair = type == 2 || type == 4;
  if (type == 2) ulock_waiter_enter(addr);
  long r;
  {
    threads::BlockingGuard bg;
    r = syscall(SYS_futex, addr, shared ? FUTEX_WAIT : FUTEX_WAIT_PRIVATE,
                static_cast<uint32_t>(value), tp, 0, 0);
  }
  int err = r < 0 ? errno : 0;
  uint64_t left = type == 2 ? static_cast<uint64_t>(ulock_waiter_leave(addr)) : 1;
  if (err == ETIMEDOUT) return ulock_result(op, d::ETIMEDOUT_);
  if (err == EINTR) return ulock_result(op, d::EINTR_);
  if (err && err != EAGAIN) return ulock_result(op, d::err(err));
  return unfair ? Sys::ok(left) : ulock_result(op, 0);  // EAGAIN: the value changed
}

Sys do_ulock_wake(uint32_t op, uint64_t addr) {
  uint32_t type = op & 0xFF;
  bool shared = ulock_shared(type);
  bool all = op & 0x100;  // ULF_WAKE_ALL
  long r = syscall(SYS_futex, addr, shared ? FUTEX_WAKE : FUTEX_WAKE_PRIVATE, all ? 0x7fffffff : 1, 0, 0, 0);
  if (r < 0) return ulock_result(op, d::err(errno));
  if (r == 0) return ulock_result(op, d::ENOENT_);
  return ulock_result(op, 0);
}

[[noreturn]] void do_exit(int status) {
  ILOG(kTrap, "exit(%d)", status);
  proc::on_exit(status << 8);
  _exit(status);
}

// The eventlink traps answer as libsystem_kernel unpacks them: the count in the low 56
// bits, the kern_return_t in the high 8 (and never an errno).
Sys eventlink_result(uint64_t kr, uint64_t count) {
  return Sys::ok(kr << 56 | (count & 0x00FFFFFFFFFFFFFFull));
}

// (port, wait count, [signal count,] deadline, clock id, option): a deadline in mach
// absolute time, 0 for none; MELSW_OPTION_NO_WAIT (1) does not wait at all.
Sys eventlink_wait_trap(const uint64_t* a, bool signal) {
  const uint64_t deadline = a[signal ? 3 : 2], option = a[signal ? 5 : 4];
  int64_t timeout_ns = -1;
  if (option & 1) {
    timeout_ns = 0;
  } else if (deadline) {
    const uint64_t now = commpage::absolute_time();
    if (deadline <= now) {
      timeout_ns = 0;
    } else {
      const unsigned __int128 ns = static_cast<unsigned __int128>(deadline - now) * commpage::kTimebaseNumer /
                                   commpage::kTimebaseDenom;
      timeout_ns = ns > INT64_MAX ? -1 : static_cast<int64_t>(ns);
    }
  }
  uint64_t count = a[1];
  uint64_t kr = ipc::eventlink_wait(static_cast<uint32_t>(a[0]), &count, signal, timeout_ns);
  return eventlink_result(kr, count);
}

}  // namespace

static bool is_loopback_addr(const sockaddr_storage& ss) {
  if (ss.ss_family == AF_INET)
    return (ntohl(reinterpret_cast<const sockaddr_in&>(ss).sin_addr.s_addr) >> 24) == 127;
  if (ss.ss_family == AF_INET6) {
    const in6_addr& a6 = reinterpret_cast<const sockaddr_in6&>(ss).sin6_addr;
    static constexpr uint8_t kV6Lo[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    static constexpr uint8_t kV4Map[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
    return memcmp(a6.s6_addr, kV6Lo, 16) == 0 ||
           (memcmp(a6.s6_addr, kV4Map, 12) == 0 && a6.s6_addr[12] == 127);
  }
  return false;
}

static bool is_loopback_darwin_addr(uint64_t addr, uint64_t len) {
  if (!addr || len < 8 || !vm::range_in_guest(addr, len < 28 ? len : 28)) return false;
  const auto* p = gp<uint8_t>(addr);
  uint8_t af = p[1];
  if (af == 2 /*AF_INET*/ && len >= 8) return p[4] == 127;
  if (af == 30 /*Darwin AF_INET6*/ && len >= 24) {
    static constexpr uint8_t kV6Lo[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    static constexpr uint8_t kV4Map[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
    return memcmp(p + 8, kV6Lo, 16) == 0 || (memcmp(p + 8, kV4Map, 12) == 0 && p[20] == 127);
  }
  return false;
}

// Count successful guest file I/O (virtual disk) and IPv4/IPv6 socket transfers,
// excluding pipes, Mach traffic and host-side bookkeeping. TCP packet counts are
// estimated from byte lengths using a 1460-byte MSS; loopback transfers are charged
// to lo0 rather than en0.
static Sys transfer(int fd, bool write, Sys result, uint64_t darwin_peer = 0, uint64_t darwin_peer_len = 0) {
  if (result.err || !result.v0 || !identity::mac()) return result;
  struct stat st{};
  if (fstat(fd, &st)) return result;
  if (S_ISREG(st.st_mode)) {
    auto& t = proc::transfers();
    (write ? t.writes : t.reads).fetch_add(1, std::memory_order_relaxed);
    (write ? t.written_bytes : t.read_bytes).fetch_add(result.v0, std::memory_order_relaxed);
  } else if (S_ISSOCK(st.st_mode)) {
    int domain = 0, type = 0;
    socklen_t len = sizeof domain;
    if (!getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &domain, &len) && (domain == AF_INET || domain == AF_INET6)) {
      len = sizeof type;
      bool is_tcp = getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &len) == 0 && type == SOCK_STREAM;
      bool is_lo = is_loopback_darwin_addr(darwin_peer, darwin_peer_len);
      if (!is_lo) {
        sockaddr_storage ss{};
        socklen_t slen = sizeof ss;
        if (getpeername(fd, reinterpret_cast<sockaddr*>(&ss), &slen) == 0) {
          is_lo = is_loopback_addr(ss);
        } else {
          slen = sizeof ss;
          if (getsockname(fd, reinterpret_cast<sockaddr*>(&ss), &slen) == 0) is_lo = is_loopback_addr(ss);
        }
      }
      uint64_t pkts = is_tcp ? (result.v0 + 1459) / 1460 : 1;
      if (!pkts) pkts = 1;
      proc::record_net(is_tcp, write, is_lo, result.v0, pkts);
    }
  }
  return result;
}

// Only interpret argument zero as a descriptor on descriptor operations.
static bool takes_fd(int n) {
  switch (n) {
    case B_read: case B_read_nocancel: case B_readv: case B_readv_nocancel:
    case B_write: case B_write_nocancel: case B_writev: case B_writev_nocancel:
    case B_recvmsg: case B_recvmsg_nocancel: case B_recvmsg_x:
    case B_recvfrom: case B_recvfrom_nocancel: case B_shutdown:
    case B_sendmsg: case B_sendmsg_nocancel: case B_sendmsg_x:
    case B_sendto: case B_sendto_nocancel: case B_sendfile:
    case B_ioctl: case B_fcntl: case B_fcntl_nocancel:
    case B_dup: case B_dup2: case B_dup3: case B_fileport_makeport:
    case B_getsockname: case B_getpeername: case B_getsockopt: case B_setsockopt:
    case B_bind: case B_listen: case B_connect: case B_connect_nocancel:
    case B_accept: case B_accept_nocancel: case B_flock:
    case B_fstat: case B_fstat64: case B_fstat_extended: case B_fstat64_extended:
    case B_close: case B_close_nocancel: case B_guarded_close_np:
    case B_guarded_write_np: case B_guarded_writev_np:
      return true;
    default: return false;
  }
}

Sys bsd(Ctx& c, int n, const uint64_t* a) {
  if (static_cast<int>(a[0]) >= fileport::kPrivate && takes_fd(n) &&
      (is_open_receiver(a[0]) || gpu::is_host_pidfd(static_cast<int>(a[0]))))
    return Sys::fail(d::EBADF_);
  switch (n) {
    case B_exit: do_exit(static_cast<int>(a[0]));
    case B_read: case B_read_nocancel: {
      const int fd = static_cast<int>(a[0]);
      threads::BlockingGuard bg(threads::fd_may_block(fd));
      ssize_t r = read(fd, gp<void>(a[1]), a[2]);
      if (r < 0 && errno == EFAULT && memobj::prepare_write(a[1], a[2]))
        r = read(fd, gp<void>(a[1]), a[2]);
      return transfer(a[0], false, host(r));
    }
    case B_write: case B_write_nocancel: case B_guarded_write_np: {
      int fd = static_cast<int>(a[0]);
      if (torch::is_inherited_writable(fd)) return Sys::fail(d::EPERM_);
      bool guarded = n == B_guarded_write_np;
      const uint64_t* args = a + (guarded ? 2 : 1);  // skip guard*
      void* buf = gp<void>(args[0]);
      size_t len = args[1];
      bool dgram = local_dgram(fd);
      if (dgram && net_route_fd(fd)) return net_route_write(fd, args[0], len);
      if (dgram && net_ctl_fd(fd)) {
        if (len > 65536) return Sys::fail(d::EINVAL_);
        if (len && !vm::range_in_guest(args[0], len)) return Sys::fail(d::EFAULT_);
        return net_ctl_write(fd, buf, len);
      }
      if (!guarded && log_on(Log::kTrap) && len < 1024) {
        char t[200];
        size_t m = len < sizeof t - 1 ? len : sizeof t - 1;
        memcpy(t, buf, m);
        for (size_t q = 0; q < m; ++q) if (t[q] < 0x20 || t[q] > 0x7e) t[q] = '.';
        t[m] = 0;
        logf("  write fd %d: %s", fd, t);
      }
      if (dgram) {
        iovec iov{buf, len};
        return net_dgram_write(fd, &iov, 1);
      }
      long r = pipe_write(fd, [&] { return write(fd, buf, len); },
                          [len](size_t written) { return written < len; });
      if (!guarded && r < 0 && errno == EBADF && (fd == 1 || fd == 2)) {
        // stdout/stderr closed by the guest's setup: keep the text in the kernel log.
        logf("[pid %d fd %d] %.*s", proc::self_pid(), fd,
             static_cast<int>(len > 900 ? 900 : len), static_cast<char*>(buf));
      }
      return transfer(fd, true, host(r));
    }
    case B_pread: case B_pread_nocancel: {
      ssize_t r = pread(static_cast<int>(a[0]), gp<void>(a[1]), a[2], static_cast<off_t>(a[3]));
      if (r < 0 && errno == EFAULT && memobj::prepare_write(a[1], a[2]))
        r = pread(static_cast<int>(a[0]), gp<void>(a[1]), a[2], static_cast<off_t>(a[3]));
      return transfer(a[0], false, host(r));
    }
    case B_pwrite: case B_pwrite_nocancel:
      return transfer(a[0], true, host(pwrite(static_cast<int>(a[0]), gp<void>(a[1]), a[2], static_cast<off_t>(a[3]))));
    case B_preadv: case B_preadv_nocancel:
      return transfer(a[0], false, host(preadv(static_cast<int>(a[0]), gp<iovec>(a[1]), static_cast<int>(a[2]), static_cast<off_t>(a[3]))));
    case B_pwritev: case B_pwritev_nocancel:
      return transfer(a[0], true, host(pwritev(static_cast<int>(a[0]), gp<iovec>(a[1]), static_cast<int>(a[2]), static_cast<off_t>(a[3]))));
    // Guarded variants (fd, guard*, ...): the guard only makes misuse of the fd fatal.
    case B_guarded_pwrite_np:
      return transfer(a[0], true, host(pwrite(static_cast<int>(a[0]), gp<void>(a[2]), a[3], static_cast<off_t>(a[4]))));
    case B_readv: case B_readv_nocancel: {
      const int fd = static_cast<int>(a[0]);
      threads::BlockingGuard bg(threads::fd_may_block(fd));
      auto* iov = gp<iovec>(a[1]);
      int cnt = static_cast<int>(a[2]);
      ssize_t r = readv(fd, iov, cnt);
      if (r < 0 && errno == EFAULT && cnt > 0 && cnt <= 1024) {
        bool hit = false;
        for (int i = 0; i < cnt; ++i)
          hit |= memobj::prepare_write(reinterpret_cast<uint64_t>(iov[i].iov_base), iov[i].iov_len);
        if (hit) r = readv(fd, iov, cnt);
      }
      return transfer(a[0], false, host(r));
    }
    case B_writev: case B_writev_nocancel: case B_guarded_writev_np: {
      int fd = static_cast<int>(a[0]);
      if (torch::is_inherited_writable(fd)) return Sys::fail(d::EPERM_);
      bool guarded = n == B_guarded_writev_np;
      const uint64_t* args = a + (guarded ? 2 : 1);
      auto* v = gp<iovec>(args[0]);
      int count = static_cast<int>(args[1]);
      bool dgram = local_dgram(fd);
      if (dgram && net_ctl_fd(fd)) {
        if (count < 0 || count > 64 || (count > 0 && !vm::range_in_guest(args[0], static_cast<size_t>(count) * sizeof(iovec))))
          return Sys::fail(d::EINVAL_);
        std::vector<uint8_t> flat;
        for (int k = 0; k < count; ++k) {
          if (v[k].iov_len > 65536 - flat.size()) return Sys::fail(d::EINVAL_);
          uint64_t base = reinterpret_cast<uint64_t>(v[k].iov_base);
          if (v[k].iov_len && !vm::range_in_guest(base, v[k].iov_len)) return Sys::fail(d::EFAULT_);
          const auto* p = static_cast<const uint8_t*>(v[k].iov_base);
          flat.insert(flat.end(), p, p + v[k].iov_len);
        }
        return net_ctl_write(fd, flat.data(), flat.size());
      }
      // sendmsg would send an empty datagram for zero vectors and return
      // EMSGSIZE for too many. Keep writev's count check before either.
      if (count <= 0 || count > 1024)
        return dgram ? Sys::fail(d::EINVAL_) : host(writev(fd, v, count));
      if (!guarded && log_on(Log::kTrap) && (fd == 1 || fd == 2)) {
        for (int k = 0; k < count && k < 8; ++k) {
          char t[600];
          size_t m = v[k].iov_len < sizeof t - 1 ? v[k].iov_len : sizeof t - 1;
          memcpy(t, v[k].iov_base, m);
          for (size_t q = 0; q < m; ++q) if (t[q] < 0x20 || t[q] > 0x7e) t[q] = '.';
          t[m] = 0;
          logf("  writev fd %d: %s", fd, t);
        }
      }
      if (dgram) return net_dgram_write(fd, v, count);
      auto short_write = [&](size_t written) {
        // Only consulted on a pending SIGPIPE. The guest may have unmapped the
        // vector by now. Do not fault or consume a signal on an unreadable one.
        for (int i = 0; i < count; ++i) {
          iovec part;
          if (!copy_in(&part, args[0] + i * sizeof part, sizeof part)) return false;
          if (part.iov_len > written) return true;
          written -= part.iov_len;
        }
        return false;
      };
      return transfer(fd, true, host(pipe_write(fd, [&] { return writev(fd, v, count); }, short_write)));
    }
    case B_guarded_close_np:
    case B_close: case B_close_nocancel: {
      int fd = static_cast<int>(a[0]);
      if (fd == kLogFd || fileport::is_endpoint(fd) || proc::is_image_fd(fd)) return Sys::fail(d::EBADF_);
      if (fd >= 0) {
        if (int err = kevent::fd_closed(fd)) return Sys::fail(err);
        net_fd_closed(fd);
        dev_synth_drop(fd);
      }
      int lo = fd >= 0 ? net_lo_closing(fd) : -1;
      Sys r = host(close_guest_slot(fd));
      net_lo_closed(lo);
      return r;
    }
    case B_lseek: {
      // Darwin unistd.h assigns SEEK_HOLE and SEEK_DATA in the opposite order to Linux.
      int whence = static_cast<int>(a[2]);
      if (whence == 3) whence = SEEK_HOLE;
      else if (whence == 4) whence = SEEK_DATA;
      const int fd = static_cast<int>(a[0]);
      const off_t off = static_cast<off_t>(a[1]);
      char dev_dir[path::kMax];
      if (fd_guest_path(fd, dev_dir) && !strcmp(dev_dir, "/dev")) {
        Hold hold(g_dev_synth_lock);
        DevSynthState* st = dev_synth_find(fd);
        if (st && (whence == SEEK_SET || whence == SEEK_CUR)) {
          // Only cookies actually issued as synthetic for this
          // description are ours. A large real cookie (ext4 hash
          // cookies can exceed the whole synthetic range) passes
          // through to the host below, even mid-enumeration.
          const off_t virtual_pos =
              st->done ? kDevSynthDone
                       : kDevSynthBase + static_cast<off_t>(st->index);
          const off_t target = whence == SEEK_SET ? off : virtual_pos + off;
          const bool issued_synth =
              (target == kDevSynthDone && st->issued_done) ||
              (st->issued_any && target >= kDevSynthBase &&
               target - kDevSynthBase <= static_cast<off_t>(st->issued_max));
          if (issued_synth && (whence == SEEK_SET || st->active)) {
            // A rewind moved the shared host descriptor back into the real entries.
            // Restore its EOF cookie before making the synthetic cursor active again.
            if (!st->active && st->host_eof >= 0 && lseek(fd, st->host_eof, SEEK_SET) < 0)
              return Sys::fail(d::err(errno));
            if (target == kDevSynthDone) {
              st->done = true;
            } else {
              st->done = false;
              st->index = static_cast<size_t>(target - kDevSynthBase);
            }
            st->active = true;
            dev_synth_sync_group(*st);
            return Sys::ok(static_cast<uint64_t>(target));
          }
          if (whence == SEEK_CUR && off == 0 && st->active)
            return Sys::ok(static_cast<uint64_t>(virtual_pos));
          // Real seek: leave the synthetic phase only if the host
          // accepts it, preserving the cursor on failure. The
          // association (and issued cookies) survives for restore.
          const off_t host_off = whence == SEEK_CUR && st->active
                                     ? st->host_eof + off
                                     : off;
          const int host_whence = whence == SEEK_CUR && st->active
                                      ? SEEK_SET
                                      : whence;
          off_t result = lseek(fd, host_off, host_whence);
          if (result < 0) return Sys::fail(d::err(errno));
          st->active = false;
          dev_synth_sync_group(*st);
          return Sys::ok(static_cast<uint64_t>(result));
        }
      }
      return host(lseek(fd, off, whence));
    }
    // Guarded descriptors (path, guard*, guardflags, flags, mode): the guard only makes
    // misuse of the fd fatal, so they are plain descriptors here.
    case B_change_fdguard_np: {
      // (fd, guard*, guardflags, nguard*, nguardflags, fdflagsp*): guards are not enforced
      // here, but preserve XNU's FD_CLOEXEC transition and return the previous fd flags.
      int fd = static_cast<int>(a[0]);
      if (gpu::is_host_pidfd(fd)) return Sys::fail(d::EBADF_);
      if (a[5] && !vm::range_in_guest(a[5], sizeof(int))) return Sys::fail(d::EFAULT_);
      int old_flags = fcntl(fd, F_GETFD);
      if (old_flags < 0) return Sys::fail(d::err(errno));
      int new_flags = old_flags;
      if (a[3] && (a[4] & 2 /*GUARD_DUP*/)) {
        new_flags = FD_CLOEXEC;
      } else if (!a[3]) {
        new_flags = a[5] ? (*gp<int>(a[5]) & FD_CLOEXEC) : 0;
      }
      if (new_flags != old_flags && fcntl(fd, F_SETFD, new_flags) < 0) return Sys::fail(d::err(errno));
      if (a[5]) *gp<int>(a[5]) = old_flags;
      return Sys::ok();
    }
    case B_guarded_open_np: return do_open(c.th, d::AT_FDCWD_, a[0], static_cast<int>(a[3]), static_cast<int>(a[4]));
    case B_guarded_open_dprotected_np: return do_open(c.th, d::AT_FDCWD_, a[0], static_cast<int>(a[3]), static_cast<int>(a[6]));
    case B_open: case B_open_nocancel: return do_open(c.th, d::AT_FDCWD_, a[0], static_cast<int>(a[1]), static_cast<int>(a[2]));
    // (path, flags, class, dpflags, mode) / (fd, path, flags, class, dpflags, mode): data
    // protection classes do not exist here; the file is opened as usual.
    case B_open_dprotected_np: return do_open(c.th, d::AT_FDCWD_, a[0], static_cast<int>(a[1]), static_cast<int>(a[4]));
    case B_openat_dprotected_np: return do_open(c.th, static_cast<int64_t>(a[0]), a[1], static_cast<int>(a[2]), static_cast<int>(a[5]));
    // open_extended(path, flags, uid, gid, mode, xsecurity): the owner a new file is to get
    // and an ACL it is to carry. Ownership here is the guest's own record, kept beside the file
    // (an extended attribute, darwin::set_owner), and a new file takes its creator's
    // credentials there, so an explicit uid and gid are not acted on: the file is the caller's.
    // No file here carries an ACL either, so xsecurity is unused, and the open is open(2)'s.
    case B_open_extended: return do_open(c.th, d::AT_FDCWD_, a[0], static_cast<int>(a[1]), static_cast<int>(a[4]));
    case B_openat: case B_openat_nocancel: return do_open(c.th, static_cast<int64_t>(a[0]), a[1], static_cast<int>(a[2]), static_cast<int>(a[3]));
    case B_dup: return duplicated(static_cast<int>(a[0]), dup(static_cast<int>(a[0])));
    case B_dup2: {
      int from = static_cast<int>(a[0]), to = static_cast<int>(a[1]), lo = -1;
      if (to == kLogFd || fileport::is_endpoint(to) || proc::is_image_fd(to) || gpu::is_host_pidfd(to)) return Sys::fail(d::EBADF_);
      bool replacing = from != to && to >= 0 && fcntl(from, F_GETFD) >= 0;
      kevent::FdReplacement reserve(replacing ? to : -1);
      if (replacing) {
        if (int err = kevent::fd_closed(to)) return Sys::fail(err);
        net_fd_closed(to);
        lo = net_lo_closing(to);
      }
      Sys r = duplicated(from, replace_guest_slot(from, to, 0));
      net_lo_closed(lo);
      return r;
    }
    case B_dup3: {
      int from = static_cast<int>(a[0]), to = static_cast<int>(a[1]), flags = static_cast<int>(a[2]), lo = -1;
      if (flags & ~(d::O_CLOEXEC_ | d::O_CLOFORK_)) return Sys::fail(d::EINVAL_);
      if (from == to) return Sys::fail(d::EINVAL_);
      if (to == kLogFd || fileport::is_endpoint(to) || proc::is_image_fd(to) || gpu::is_host_pidfd(to)) return Sys::fail(d::EBADF_);
      bool replacing = to >= 0 && fcntl(from, F_GETFD) >= 0;
      kevent::FdReplacement reserve(replacing ? to : -1);
      if (replacing) {
        if (int err = kevent::fd_closed(to)) return Sys::fail(err);
        net_fd_closed(to);
        lo = net_lo_closing(to);
      }
      Sys r = duplicated(from, replace_guest_slot(from, to, (flags & d::O_CLOEXEC_) ? O_CLOEXEC : 0),
                         flags & d::O_CLOFORK_);
      net_lo_closed(lo);
      return r;
    }
    case B_fstat64: {
      int fd = static_cast<int>(a[0]);
      struct stat st;
      if (fstat(fd, &st) != 0) return Sys::fail(d::err(errno));
      // Resolve the fd's host path once: reused for disk detection, immutable-system
      // xattr skipping, default_owner, and volume_dev (instead of three readlinks).
      char hp_buf[path::kMax];
      const char* hp = nullptr;
      if (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode) || S_ISLNK(st.st_mode)) {
        char proc[64];
        path::format_proc_self_fd(proc, sizeof proc, fd);
        ssize_t n = readlink(proc, hp_buf, sizeof hp_buf - 1);
        if (n > 0) { hp_buf[n] = 0; hp = hp_buf; }
      }
      // (Whether it was opened by its block or its raw name is not kept: raw.)
      uint32_t rdev;
      if (S_ISREG(st.st_mode) && host_path_is_disk(hp, &rdev)) {
        disk_stat(&st, true, rdev);
        d::stat_from_linux(st, gp<d::stat64_>(a[1]));
        gp<d::stat64_>(a[1])->rdev = static_cast<int32_t>(rdev);  // Darwin's already (iokit)
        return Sys::ok();
      }
      d::apply_guest_mode(st, hp, fd);
      d::stat_from_linux(st, gp<d::stat64_>(a[1]));
      gp<d::stat64_>(a[1])->flags = d::get_guest_flags(hp, fd);
      // Only regular files and directories keep a creation time (darwin.h set_guest_crtime):
      // nothing is looked up for a pipe's, a socket's or a terminal's.
      if (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode)) {
        if (int64_t sec, nsec; d::get_guest_crtime(hp, fd, true, &sec, &nsec))
          gp<d::stat64_>(a[1])->birthtime = {sec, nsec};
        if (hp) stat_volume(hp, gp<d::stat64_>(a[1]));
        else if (int32_t dev = volume_dev(fd); dev >= 0) gp<d::stat64_>(a[1])->dev = dev;
      }
      return Sys::ok();
    }
    case B_stat64: case B_lstat64: case B_stat64_extended: case B_lstat64_extended: {
      // _extended: (path, stat*, xsecurity*, size_t* xsecurity_size) also gives the
      // file's ACL. No file here has one: its size comes back 0.
      char hp[path::kMax];
      bool follow = n == B_stat64 || n == B_stat64_extended;
      struct stat st;
      bool have_st = false;
      if (int e = follow ? path::resolve_stat(gstr(a[0]), true, hp, &st, &have_st)
                         : path::resolve(gstr(a[0]), false, hp))
        return Sys::fail(e);
      if (sandbox::host_path_denied(hp, false)) return Sys::fail(d::EPERM_);
      Sys r = do_stat(hp, follow, a[1], have_st ? &st : nullptr);
      if (!r.err && (n == B_stat64_extended || n == B_lstat64_extended) && a[3]) memset(gp<void>(a[3]), 0, 8);
      return r;
    }
    case B_fstat64_extended: {
      uint64_t args[2] = {a[0], a[1]};
      Sys r = bsd(c, B_fstat64, args);
      if (!r.err && a[3]) memset(gp<void>(a[3]), 0, 8);
      return r;
    }
    case B_fstatat64: {
      char hp[path::kMax];
      bool follow = !(a[3] & d::AT_SYMLINK_NOFOLLOW_);
      struct stat st;
      bool have_st = false;
      if (int e = at_path(static_cast<int64_t>(a[0]), a[1], follow, hp,
                          follow ? &st : nullptr, follow ? &have_st : nullptr))
        return Sys::fail(e);
      if (sandbox::host_path_denied(hp, false)) return Sys::fail(d::EPERM_);
      return do_stat(hp, follow, a[2], have_st ? &st : nullptr);
    }
    case B_access: case B_faccessat: {
      char hp[path::kMax];
      int e = n == B_access ? path::resolve(gstr(a[0]), true, hp)
                            : at_path(static_cast<int64_t>(a[0]), a[1], true, hp);
      if (e) return Sys::fail(e);
      bool raw;
      uint32_t rdev;
      if (disk_node(hp, &raw, &rdev, nullptr)) return Sys::ok();
      int amode = static_cast<int>(n == B_access ? a[1] : a[2]) & 7;
      if (!strcmp(hp, torch::kDevice)) {
        return (amode & X_OK) ? Sys::fail(d::EACCES_) : Sys::ok();
      }
      if ((amode & W_OK) && d::is_read_only_host_path(hp)) return Sys::fail(d::EROFS_);
      if (sandbox::host_path_denied(hp, (amode & W_OK) != 0)) return Sys::fail(d::EPERM_);
      const bool use_eff = n == B_faccessat && (a[3] & d::AT_EACCESS_);
      int r = access_guest(hp, amode, use_eff);
      return r ? Sys::fail(r) : Sys::ok();
    }
    case B_access_extended: {
      // (accessx_descriptor* entries, size, int* results, uid): descriptors {name offset,
      // flags, pad[2]} then the names; an offset of 0 reuses the previous name. Each
      // result is an errno. The extended rights (delete, append, ...) map onto W_OK.
      const uint8_t* base = gp<uint8_t>(a[0]);
      uint32_t first;
      memcpy(&first, base, 4);
      uint32_t count = first / 16;
      if (!count || first > a[1]) return Sys::fail(d::EINVAL_);
      const char* name = nullptr;
      for (uint32_t i = 0; i < count; ++i) {
        uint32_t off;
        int32_t flags;
        memcpy(&off, base + i * 16, 4);
        memcpy(&flags, base + i * 16 + 4, 4);
        if (off) name = reinterpret_cast<const char*>(base + off);
        int32_t res = d::EINVAL_;
        char hp[path::kMax];
        if (name && !(res = path::resolve(name, true, hp))) {
          int mode = 0;
          if (flags & ((1 << 9) | 4)) mode |= R_OK;
          if (flags & ((1 << 11) | 1)) mode |= X_OK;
          if (flags & (0x1ff400 | 2) & ~(1 << 11)) mode |= W_OK;
          if (sandbox::host_path_denied(hp, (mode & W_OK) != 0)) res = d::EPERM_;
          else if ((mode & W_OK) && d::is_read_only_host_path(hp)) res = d::EROFS_;
          else res = access_guest(hp, mode, true);
        }
        if (a[2]) memcpy(gp<uint8_t>(a[2]) + i * 4, &res, 4);
      }
      return Sys::ok();
    }
    case B_readlink: case B_readlinkat: {
      char hp[path::kMax];
      int e = n == B_readlink ? path::resolve(gstr(a[0]), false, hp)
                              : at_path(static_cast<int64_t>(a[0]), a[1], false, hp);
      if (e) return Sys::fail(e);
      if (sandbox::host_path_denied(hp, false)) return Sys::fail(d::EPERM_);
      return n == B_readlink ? host(readlink(hp, gp<char>(a[1]), a[2]))
                             : host(readlink(hp, gp<char>(a[2]), a[3]));
    }
    case B_getdirentries64: return do_getdirentries64(a);
    case B_fcntl: case B_fcntl_nocancel: return do_fcntl(a);
    case B_ioctl: {
      // isatty(): TIOCGETA. Answer "not a tty" except for real terminals.
      const uint32_t req = static_cast<uint32_t>(a[1]);
      const int fd = static_cast<int>(a[0]);
      if (req == avc::kVideoSurface) return send_video_surface(fd, a[2]);
      if (req == 0x40487413u || req == 0x80487414u || req == 0x80487415u || req == 0x80487416u)
        return do_ioctl_termios(fd, req, a[2]);
      if (req == 0x4004741au || req == 0x8004741bu)  // TIOCGETD, TIOCSETD
        return do_ioctl_ldisc(fd, req, a[2]);
      if (req == 0x40087468u)  // TIOCGWINSZ
        return host(ioctl(fd, 0x5413, gp<void>(a[2])));
      if (req == 0x80087467u)  // TIOCSWINSZ
        return host(ioctl(fd, 0x5414, gp<void>(a[2])));
      if (req == 0x20007454u)  // TIOCPTYGRANT
        return Sys::ok();
      if (req == 0x20007452u) {  // TIOCPTYUNLK -> Linux TIOCSPTLCK(0)
        int unlock = 0;
        return host(ioctl(fd, 0x40045431u, &unlock));
      }
      if (req == 0x40807453u) {  // TIOCPTYGNAME: the slave's name, "/dev/ttysNNN"
        if (!a[2]) return Sys::fail(d::EFAULT_);
        unsigned int ptn = 0;
        if (ioctl(fd, 0x80045430u, &ptn) != 0) {  // Linux TIOCGPTN: master only
          const int ioctl_err = errno;
          // Only ENOTTY means "open, but not a master" and is worth the
          // slave recovery below. Anything else (EBADF for a closed
          // descriptor, ...) is the caller's real error; do not mask it.
          if (ioctl_err != ENOTTY) return Sys::fail(d::err(ioctl_err));
          // On the slave (ttyname(3) on stdin), Linux answers ENOTTY; the
          // number is the minor of its device (pts major is 136).
          struct stat st;
          if (fstat(fd, &st) != 0) return Sys::fail(d::err(errno));
          if (!S_ISCHR(st.st_mode) || ((st.st_rdev >> 8) & 0xfff) != 136)
            return Sys::fail(d::ENOTTY_);
          ptn = static_cast<unsigned int>((st.st_rdev & 0xff) |
                                          ((st.st_rdev >> 12) & 0xfff00));
        }
        char pty[128] = {};
        snprintf(pty, sizeof pty, "/dev/ttys%03u", ptn);
        memcpy(gp<void>(a[2]), pty, sizeof pty);
        return Sys::ok();
      }
      if (req == 0x20007461u)  // TIOCSCTTY -> Linux TIOCSCTTY
        return host(ioctl(fd, 0x540Eu, 0));
      if (req == 0x40047477u) {  // TIOCGPGRP -> Linux TIOCGPGRP (translate host -> guest pgid)
        if (!a[2]) return Sys::fail(d::EFAULT_);
        pid_t hpgrp = 0;
        if (ioctl(fd, 0x540Fu, &hpgrp) != 0) return Sys::fail(d::err(errno));
        int32_t gpgrp = proc::guest_pgid_of_host(static_cast<int32_t>(hpgrp));
        memcpy(gp<void>(a[2]), &gpgrp, 4);
        return Sys::ok();
      }
      if (req == 0x80047476u) {  // TIOCSPGRP -> Linux TIOCSPGRP (translate guest -> host pgid)
        if (!a[2]) return Sys::fail(d::EFAULT_);
        int32_t gpgrp = 0;
        memcpy(&gpgrp, gp<void>(a[2]), 4);
        if (gpgrp <= 0) return Sys::fail(d::EINVAL_);
        pid_t hpgrp = proc::host_pgid_of_guest(gpgrp);
        if (hpgrp <= 0) return Sys::fail(d::EPERM_);
        return host(ioctl(fd, 0x5410u, &hpgrp));
      }
      Sys net_res;
      if (wifi::handle_ioctl(fd, req, a[2], &net_res)) return net_res;
      if (net_ioctl(fd, req, a[2], &net_res)) return net_res;
      switch (req) {
        case 0x800c6502u: {  // SIOCSKEVFILT: the kernel event socket's filter
          if (wifi::enabled() && wifi::set_kev_filter(fd, a[2], &net_res)) return net_res;
          return Sys::ok();
        }
        case 0xc0644e03u: {  // CTLIOCGINFO (struct ctl_info: id, name[96])
          if (!a[2] || !vm::range_in_guest(a[2], 100)) return Sys::fail(d::EFAULT_);
          const char* name = gp<char>(a[2]) + 4;
          uint32_t id = !strncmp(name, "com.apple.network.statistics", 96) ? 2u : 1u;
          memcpy(gp<void>(a[2]), &id, 4);
          return Sys::ok();
        }
        case 0x80187301u: {  // FSEVENTS_CLONE: struct fsevent_clone_args { list, n, depth, int32_t *fd }
          if (!a[2]) return Sys::fail(d::EFAULT_);
          uint64_t out_fd_ptr = 0;
          memcpy(&out_fd_ptr, gp<uint8_t>(a[2]) + 16, 8);
          if (!out_fd_ptr) return Sys::fail(d::EINVAL_);
          int pfd[2];
          if (pipe2(pfd, O_CLOEXEC) != 0) return Sys::fail(d::err(errno));
          // Keep the write end open so the fsevents reader thread blocks idle instead of spinning on EOF.
          static int g_fsevents_wr[8];
          static int g_fsevents_n = 0;
          if (g_fsevents_n < 8) g_fsevents_wr[g_fsevents_n++] = pfd[1];
          int32_t rfd = pfd[0];
          memcpy(gp<uint8_t>(out_fd_ptr), &rfd, 4);
          return Sys::ok();
        }
        case 0x8004667eu: {  // FIONBIO
          int fd = static_cast<int>(a[0]), on = 0;
          memcpy(&on, gp<void>(a[2]), 4);
          shm::Hold hold(*g_status_lock);
          int fl = fcntl(fd, F_GETFL);
          if (fl < 0) return Sys::fail(d::err(errno));
          return host(fcntl(fd, F_SETFL, on ? fl | O_NONBLOCK : fl & ~O_NONBLOCK));
        }
        case 0x4004667fu:  // FIONREAD
          return host(ioctl(static_cast<int>(a[0]), 0x541B, gp<void>(a[2])));
        case 0x20006601u:  // FIOCLEX
          return host(fcntl(static_cast<int>(a[0]), F_SETFD, FD_CLOEXEC));
        case 0x20006602u:  // FIONCLEX
          return host(fcntl(static_cast<int>(a[0]), F_SETFD, 0));
        case 0x40046501u:  // SIOCGKEVID: the id of the last event
          if (a[2]) memset(gp<void>(a[2]), 0, 4);
          return Sys::ok();
      }
      if (struct stat img; (static_cast<uint32_t>(a[1]) & 0xff00) == ('d' << 8) &&
                           fd_is_disk(static_cast<int>(a[0]), &img)) {
        // <sys/disk.h>: the disk has 4096-byte blocks.
        constexpr uint32_t kBlock = 4096;
        switch (static_cast<uint32_t>(a[1])) {
          case 0x40046418u:  // DKIOCGETBLOCKSIZE
          case 0x4004644du:  // DKIOCGETPHYSICALBLOCKSIZE
            memcpy(gp<void>(a[2]), &kBlock, 4);
            return Sys::ok();
          case 0x40086419u: {  // DKIOCGETBLOCKCOUNT
            uint64_t count = static_cast<uint64_t>(img.st_size) / kBlock;
            memcpy(gp<void>(a[2]), &count, 8);
            return Sys::ok();
          }
          case 0x20006416u:  // DKIOCSYNCHRONIZECACHE
            return host(fsync(static_cast<int>(a[0])));
          case 0x4004644cu: {  // DKIOCGETFEATURES: DK_FEATURE_UNMAP
            uint32_t features = 0x10;
            memcpy(gp<void>(a[2]), &features, 4);
            return Sys::ok();
          }
          case 0x4004644fu: {  // DKIOCISSOLIDSTATE
            uint32_t yes = 1;
            memcpy(gp<void>(a[2]), &yes, 4);
            return Sys::ok();
          }
          case 0x8010641fu: {  // DKIOCUNMAP(dk_unmap_t: extents*, count): the blocks read as zeros
            uint64_t extents;
            uint32_t count;
            memcpy(&extents, gp<void>(a[2]), 8);
            memcpy(&count, gp<uint8_t>(a[2]) + 8, 4);
            for (uint32_t k = 0; k < count; ++k) {
              uint64_t ext[2];  // offset, length
              memcpy(ext, gp<uint8_t>(extents) + 16ull * k, 16);
              if (fallocate(static_cast<int>(a[0]), FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                            static_cast<off_t>(ext[0]), static_cast<off_t>(ext[1])) != 0)
                return Sys::fail(d::err(errno));
            }
            return Sys::ok();
          }
        }
      }
      ILOG(kMissing, "ioctl %#llx", (unsigned long long)a[1]);
      return Sys::fail(d::ENOTTY_);
    }

    case B_mmap: return do_mmap(a);
    case B_munmap: {
      uint64_t addr = a[0], len = vm::round_up(a[1]);
      if ((addr & (vm::kPage - 1)) || !vm::range_in_guest(addr, len)) return Sys::fail(d::EINVAL_);
      vm::release(addr, len);
      return Sys::ok();
    }
    case B_mprotect: {
      uint64_t addr = a[0], len = 0;
      if (!vm::mprotect_range(addr, a[1], &len)) return Sys::fail(d::EINVAL_);
      int prot = linux_prot(a[2]);
      if (prot & PROT_WRITE) vm::note_ro_cache_write(addr, len);
      memobj::on_protect(addr, len, prot);
      Sys r = host(mprotect(reinterpret_cast<void*>(addr), len, prot));
      memobj::bump_maps_gen();
      return r;
    }
    case B_mincore: {
      // mincore(addr, len, vec): a byte per (16 KiB) page: MINCORE_INCORE (1) when the page
      // is in memory (any of the host's pages in it: touching one faults the guest's page).
      // As XNU (tests/abi/mincore.c): no address is refused, not even one no process can
      // have; a page nothing is mapped at reads as MINCORE_ANONYMOUS (0x80) alone.
      // (libsqlite3 checks callers' function pointers this way before it calls them.)
      // A range whose end wraps, by its length or by the end's rounding to a page, is
      // EINVAL; a vector that cannot be written is EFAULT, wherever the range is.
      if (!a[1]) return Sys::ok();
      uint64_t end = a[0] + a[1];
      uint64_t lo = vm::round_down(a[0]), hi = vm::round_up(end);
      if (end < a[0] || hi < end) return Sys::fail(d::EINVAL_);
      uint64_t pages = (hi - lo) / vm::kPage;
      // The bytes go out as XNU's copyout would write them: memory of the guest's that is
      // not there, or not writable, is the caller's EFAULT and no fault of ikernel's (a
      // copy-on-write snapshot is write-protected until written: memobj::prepare_write).
      auto copy_out = [](uint64_t dst, const uint8_t* src, size_t n) {
        if (!vm::range_in_guest(dst, n)) return false;
        iovec local{const_cast<uint8_t*>(src), n}, remote{reinterpret_cast<void*>(dst), n};
        auto write = [&] { return process_vm_writev(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(n); };
        return write() || (memobj::prepare_write(dst, n) && write());
      };
      uint8_t out[256];
      size_t filled = 0;
      uint64_t written = 0;
      long host_page = sysconf(_SC_PAGESIZE);
      uint64_t per = vm::kPage / static_cast<uint64_t>(host_page);  // host pages in a guest page
      for (uint64_t i = 0; i < pages; ++i) {
        unsigned char hv[16] = {};
        bool in = false, mapped = false;
        // The allocator says whether the guest has anything there (the host has the whole of
        // the guest's address space reserved, so it knows no hole).
        // Each page by itself: a range may begin inside the guest's space and end past it.
        uint64_t page = lo + i * vm::kPage;
        if (per <= sizeof hv && vm::range_in_guest(page, vm::kPage) && !vm::is_free(page, vm::kPage)) {
          // The host refuses a range with a hole in it: one of its pages at a time.
          for (uint64_t k = 0; k < per; ++k) {
            void* at = reinterpret_cast<void*>(page + k * static_cast<uint64_t>(host_page));
            if (::mincore(at, static_cast<size_t>(host_page), hv + k) == 0) {
              mapped = true;
              in |= hv[k] & 1;
            }
          }
        }
        out[filled++] = mapped ? (in ? 1 : 0) : 0x80;
        if (filled == sizeof out || i + 1 == pages) {
          if (!copy_out(a[2] + written, out, filled)) return Sys::fail(d::EFAULT_);
          written += filled;
          filled = 0;
        }
      }
      return Sys::ok();
    }
    case B_madvise: {
      // MADV_ZERO (11): every guest page the range touches reads as zeroes afterwards, or the
      // call fails and malloc and WebKit clear the memory themselves. WebKit asks whether the
      // kernel knows this advice by giving it for a page it mapped PROT_NONE.
      if (a[2] == 11 && a[1]) {
        if (!vm::range_in_guest(a[0], a[1])) return Sys::fail(d::EINVAL_);
        const uint64_t lo = vm::round_down(a[0]);
        switch (memobj::zero(lo, vm::round_up(a[0] + a[1]) - lo)) {
          case 0: break;
          case 2: return Sys::fail(d::EPERM_);    // KERN_PROTECTION_FAILURE
          case 6: return Sys::fail(d::ENOMEM_);   // KERN_RESOURCE_SHORTAGE
          case 8: return Sys::fail(d::ENOTSUP_);  // KERN_NO_ACCESS
          default: return Sys::fail(d::EINVAL_);  // KERN_INVALID_ADDRESS
        }
      }
      // MADV_FREE (5), MADV_FREE_REUSABLE (7): the contents are not needed any more (how
      // malloc gives freed pages back). Linux's MADV_FREE is the same promise: the pages
      // are dropped when memory is short, and a write before that keeps them. It takes
      // private anonymous memory only, which is the only kind this is safe for.
      if ((a[2] == 5 || a[2] == 7) && a[1] && vm::range_in_guest(a[0], a[1])) {
        uint64_t plo = (a[0] + 4095) & ~4095ull, phi = (a[0] + a[1]) & ~4095ull;
        if (plo < phi) madvise(reinterpret_cast<void*>(plo), phi - plo, 8 /*MADV_FREE*/);
      }
      return Sys::ok();
    }
    case B_minherit: return Sys::ok();
    case B_mlock: case B_munlock: return Sys::ok();
    case B_msync: return host(msync(reinterpret_cast<void*>(a[0]), a[1], MS_SYNC));

    case B_getpid: return Sys::ok(static_cast<uint64_t>(proc::self_pid()));
    case B_getppid: return proc::getppid();
    case B_posix_spawn: return proc::posix_spawn(c, a);
    case B_execve: return proc::execve(c, a);
    case B_fork: return proc::fork();
    case B_wait4: case B_wait4_nocancel: return proc::wait4(c, a);
    case B_pid_suspend: return proc::suspend_resume(static_cast<int32_t>(a[0]), true);
    case B_pid_resume: return proc::suspend_resume(static_cast<int32_t>(a[0]), false);
    case B_getuid: return Sys::ok(proc::cred().ruid);
    case B_geteuid: return Sys::ok(proc::cred().euid);
    case B_getgid: return Sys::ok(proc::cred().rgid);
    case B_getegid: return Sys::ok(proc::cred().egid);
    case B_issetugid: return Sys::ok(proc::cred().sugid ? 1 : 0);
    case B_thread_selfid: return Sys::ok(static_cast<uint64_t>(gettid()));
    case B_getentropy: return getrandom(gp<void>(a[0]), a[1], 0) < 0 ? Sys::fail(d::EIO_) : Sys::ok();
    case B_getitimer:
    case B_setitimer: {
      // Darwin arm64 timeval has 32-bit microseconds followed by padding.
      // Linux arm64 uses the whole word. Never treat guest padding as time.
      struct Time { int64_t sec; int32_t usec; int32_t pad; };
      struct Timer { Time interval, value; };
      static_assert(sizeof(Timer) == 32);
      // XNU's selector is unsigned, so a negative one is out of range too.
      const uint32_t which = static_cast<uint32_t>(a[0]);
      if (which > ITIMER_PROF) return Sys::fail(d::EINVAL_);
      // One host process per guest process. The signal bridge maps ALRM, VTALRM and PROF.
      // XNU's order: copy the new value in, copy the old one out, then check the new one
      // and only then arm. A fault or a bad value leaves the timer as it was, and
      // setitimer(which, NULL, old) queries without disarming.
      const uint64_t in = n == B_setitimer ? a[1] : 0;
      const uint64_t out = n == B_getitimer ? a[1] : a[2];
      if (n == B_getitimer && !out) return Sys::fail(d::EFAULT_);
      Timer next{};
      if (in && !copy_in(&next, in, sizeof next)) return Sys::fail(d::EFAULT_);
      if (out) {
        itimerval old{};
        if (getitimer(static_cast<int>(which), &old) < 0) return host(-1);
        Timer t = {{old.it_interval.tv_sec, static_cast<int32_t>(old.it_interval.tv_usec), 0},
                   {old.it_value.tv_sec, static_cast<int32_t>(old.it_value.tv_usec), 0}};
        if (!copy_out(out, &t, sizeof t)) return Sys::fail(d::EFAULT_);
      }
      if (!in) return Sys::ok();
      // XNU's itimerfix: at most 100000000 seconds, microseconds below one second.
      auto valid = [](const Time& v) {
        return v.sec >= 0 && v.sec <= 100000000 && v.usec >= 0 && v.usec < 1000000;
      };
      if (!valid(next.value) || !valid(next.interval)) return Sys::fail(d::EINVAL_);
      itimerval host_next{{next.interval.sec, next.interval.usec}, {next.value.sec, next.value.usec}};
      if (setitimer(static_cast<int>(which), &host_next, nullptr) < 0) return host(-1);
      return Sys::ok();
    }
    case B_gettimeofday: {
      struct timeval tv;
      gettimeofday(&tv, nullptr);
      if (a[0]) {
        int64_t v[2] = {tv.tv_sec, tv.tv_usec};
        memcpy(gp<uint8_t>(a[0]), v, 16);
      }
      if (a[2]) {
        uint64_t t = commpage::absolute_time();
        memcpy(gp<uint8_t>(a[2]), &t, 8);
      }
      return Sys::ok(0, 0);
    }
    case B_getrlimit: case B_setrlimit: {
      int r = rlimit_resource(a[0]);
      if (r < 0) return Sys::fail(d::EINVAL_);
      struct rlimit rl;
      // Keep the host's RLIMIT_NOFILE intact: ikernel places internal descriptors (log,
      // inert control sockets, fileports) at high numbers (>= 900, 2000+), and lowering
      // the hard limit in an unprivileged process would permanently break them.
      static std::atomic<uint64_t> g_nofile_cur{~0ull}, g_nofile_max{~0ull};
      // No limit is RLIM_INFINITY on both sides, which Darwin spells INT64_MAX and Linux
      // ~0: as Linux's, a guest reads a limit of -1 (V8 CHECKs RLIMIT_DATA's is not).
      constexpr uint64_t kDarwinInfinity = 0x7fffffffffffffffull;
      if (n == B_setrlimit) {
        memcpy(&rl, gp<uint8_t>(a[1]), 16);
        if (r == RLIMIT_NOFILE) {  // kept as the guest gave them
          g_nofile_cur.store(rl.rlim_cur, std::memory_order_relaxed);
          g_nofile_max.store(rl.rlim_max, std::memory_order_relaxed);
          return Sys::ok();
        }
        if (rl.rlim_cur >= kDarwinInfinity) rl.rlim_cur = RLIM_INFINITY;
        if (rl.rlim_max >= kDarwinInfinity) rl.rlim_max = RLIM_INFINITY;
        setrlimit(r, &rl);  // best effort
        return Sys::ok();
      }
      if (r == RLIMIT_NOFILE) {
        uint64_t cur = g_nofile_cur.load(std::memory_order_relaxed);
        if (cur != ~0ull) {
          rl.rlim_cur = cur;
          rl.rlim_max = g_nofile_max.load(std::memory_order_relaxed);
          memcpy(gp<uint8_t>(a[1]), &rl, 16);
          return Sys::ok();
        }
      }
      if (getrlimit(r, &rl) != 0) return Sys::fail(d::err(errno));
      if (rl.rlim_cur >= kDarwinInfinity) rl.rlim_cur = kDarwinInfinity;
      if (rl.rlim_max >= kDarwinInfinity) rl.rlim_max = kDarwinInfinity;
      memcpy(gp<uint8_t>(a[1]), &rl, 16);
      return Sys::ok();
    }
    case B_sigsuspend: case B_sigsuspend_nocancel: {
      int err = guest_sigsuspend(c.th, static_cast<uint32_t>(a[0]));
      return err ? Sys::fail(err) : Sys::ok();
    }
    case B_sigaction: {
      int err = guest_sigaction(static_cast<int>(a[0]), a[1], a[2]);
      return err ? Sys::fail(err) : Sys::ok();
    }
    case B_sigprocmask: case B___pthread_sigmask: {
      int err = guest_sigprocmask(c.th, static_cast<int>(a[0]), a[1], a[2]);
      return err ? Sys::fail(err) : Sys::ok();
    }
    case B_sigaltstack: {
      int err = guest_sigaltstack(c.th, a[0], a[1]);
      return err ? Sys::fail(err) : Sys::ok();
    }
    case B___sigwait:
      return Sys::ok();
    case B_kill: return proc::kill(c, a);
    case B___pthread_kill:
      ILOG(kMissing, "%s(%llu, %llu)", bsd_name(n), (unsigned long long)a[0], (unsigned long long)a[1]);
      return Sys::ok();

    case B_shared_region_check_np:
      // -1 (DYLD_VM_END_MWL): dyld is done with map_with_linking_np.
      if (a[0] == ~0ull) return Sys::ok();
      if (!vm::range_in_guest(a[0], 8)) return Sys::fail(d::EFAULT_);
      memcpy(gp<uint8_t>(a[0]), &loader::g_cache.base, 8);
      return Sys::ok();
    case B_csops: return csops(c, a, false);
    case B_csops_audittoken: return csops(c, a, true);
    case B_ptrace:
      // PT_DENY_ATTACH (31): no debugger is attached; accept cleanly.
      return a[0] == 31 ? Sys::ok() : Sys::fail(d::EPERM_);
    case B___mac_syscall: {
      const char* policy = gstr(a[0]);
      uint32_t call = static_cast<uint32_t>(a[1]);
      if (policy && strcmp(policy, "AMFI") == 0 && call == 90) {
        // amfi_check_dyld_policy_self: allow everything (paths, interposing, printing).
        struct { uint64_t in; uint64_t out_ptr; } args;
        memcpy(&args, gp<uint8_t>(a[2]), 16);
        uint64_t out = 0x3FF;
        if (args.out_ptr) memcpy(gp<uint8_t>(args.out_ptr), &out, 8);
        return Sys::ok();
      }
      if (policy && strcmp(policy, "AMFI") == 0 && call == 102) {
        // amfi_launch_constraint_matches_process(audit token, lwcr, size, result): every
        // process satisfies every constraint. The result (0x404 bytes) starts with the code,
        // 0 for a match.
        uint64_t result;
        memcpy(&result, gp<uint8_t>(a[2]) + 0x30, 8);
        if (!vm::range_in_guest(result, 4)) return Sys::fail(d::EFAULT_);
        memset(gp<uint8_t>(result), 0, 4);
        return Sys::ok();
      }
      if (policy && strcmp(policy, "Sandbox") == 0 && call == 4) {
        // sandbox_container_path_for_pid / _for_audit_token: {pid, pidversion, buffer, size,
        // is_audit_token}. Real XNU returns ENOTSUP when the process has no container, and
        // writes the container path + returns 0 when it does.
        uint64_t args[4];
        if (!vm::range_in_guest(a[2], sizeof args)) return Sys::fail(d::EFAULT_);
        memcpy(args, gp<uint8_t>(a[2]), sizeof args);
        if (args[3] && !vm::range_in_guest(args[2], args[3])) return Sys::fail(d::EFAULT_);
        char cpath[512];
        if (!proc::container_of_pid(static_cast<int32_t>(args[0]), cpath, sizeof cpath))
          return Sys::fail(d::ENOTSUP_);
        size_t need = strlen(cpath) + 1;
        if (args[3] < need) return Sys::fail(d::ENOMEM_);
        memcpy(gp<char>(args[2]), cpath, need);
        return Sys::ok();
      }
      auto copy_in_str = [](uint64_t p, char* out, size_t cap) -> int {
        size_t len = 0;
        while (len < cap) {
          size_t n = std::min<size_t>(cap - len, 4096 - ((p + len) & 4095));
          if (!copy_in(out + len, p + len, n)) return d::EFAULT_;
          if (memchr(out + len, 0, n)) return 0;
          len += n;
        }
        return d::ENAMETOOLONG_;
      };
      if (policy && strcmp(policy, "Sandbox") == 0 && call == 0x42) {
        // sandbox_set_container_path_for_audit_token: {pid, pidversion, path_ptr}.
        uint64_t args[3];
        if (!copy_in(args, a[2], sizeof args)) return Sys::fail(d::EFAULT_);
        if (!sandbox::caller_may_manage_containers()) return Sys::fail(d::EPERM_);
        if (!args[2]) return Sys::fail(d::EINVAL_);
        char cpath[512];
        if (int e = copy_in_str(args[2], cpath, sizeof cpath)) return Sys::fail(e);
        if (cpath[0] && cpath[0] != '/') return Sys::fail(d::EINVAL_);
        if (!proc::set_container(static_cast<int32_t>(args[0]), cpath)) return Sys::fail(d::ESRCH_);
        return Sys::ok();
      }
      if (policy && strcmp(policy, "Sandbox") == 0 && (call == 0 || call == 1 || call == 0x1e)) {
        // sandbox_apply_bytecode, sandbox_init_with_parameters, sandbox_init_from_pid: the
        // process enters a sandbox.
        proc::set_sandboxed();
        return Sys::ok();
      }
      if (policy && strcmp(policy, "Sandbox") == 0 && call == 2) {
        // sandbox_check: {result*, pid, operation, type, filter_arg, ...}. The answer goes to
        // result (the caller presets 0): nonzero for "denied", or, with no operation, for "is
        // sandboxed".
        uint64_t args[3];
        if (!copy_in(args, a[2], sizeof args)) return Sys::fail(d::EFAULT_);
        const int32_t target_pid = static_cast<int32_t>(args[1]);
        uint64_t result = 0;
        if (!args[2]) {
          result = proc::sandboxed(target_pid) ? 1 : 0;
        } else {
          char op[64];
          if (int e = copy_in_str(args[2], op, sizeof op)) return Sys::fail(e);
          const bool is_read = strncmp(op, "file-read", 9) == 0;
          const bool is_write = strncmp(op, "file-write", 10) == 0;
          if (is_read || is_write) {
            uint64_t extra[2] = {};
            if (copy_in(extra, a[2] + sizeof args, sizeof extra) &&
                (extra[0] & 0xffu) == 1 /*SANDBOX_FILTER_PATH*/ && extra[1]) {
              char gpth[sandbox::kMaxSubjectLen];
              if (copy_in_str(extra[1], gpth, sizeof gpth) == 0 && gpth[0]) {
                char hp[path::kMax], canon[path::kMax];
                const char* target = gpth;
                if (path::resolve(gpth, true, hp, canon) == 0 && canon[0] == '/') target = canon;
                switch (sandbox::check_path_for_pid(target_pid, target, is_write)) {
                  case sandbox::CheckResult::kAllow:
                    result = 0;
                    break;
                  case sandbox::CheckResult::kDeny:
                    result = 1;
                    break;
                  case sandbox::CheckResult::kNoSuchProcess:
                    return Sys::fail(d::ESRCH_);
                  case sandbox::CheckResult::kUnsupported:
                    return Sys::fail(d::ENOTSUP_);
                }
              }
            }
          }
        }
        if (!copy_out(args[0], &result, sizeof result)) return Sys::fail(d::EFAULT_);
        return Sys::ok();
      }
      if (policy && strcmp(policy, "Sandbox") == 0 && call == 0x105) {
        // rootless_set_storage_class: {int64_t fd, const char* storage_class}. Writes the
        // com.apple.rootless extended attribute checked by rootless_check_datavault_flag.
        uint64_t args[2];
        if (!vm::range_in_guest(a[2], sizeof args)) return Sys::fail(d::EFAULT_);
        memcpy(args, gp<uint8_t>(a[2]), sizeof args);
        int fd = static_cast<int>(args[0]);
        if (!args[1]) return Sys::fail(d::EINVAL_);
        const char* sc = gstr(args[1]);
        int r = fsetxattr(fd, "user.com.apple.rootless", sc, strlen(sc), 0);
        if (r < 0 && errno != ENOTSUP && errno != EOPNOTSUPP) return Sys::fail(d::err(errno));
        return Sys::ok();
      }
      if (policy && strcmp(policy, "Sandbox") == 0 && call == 5) {
        // SYSCALL_EXTENSION_ISSUE: {ext_class, type, subject, flags, out_buf, pid, pidversion}.
        // Issues a per-boot HMAC-SHA256 authenticated token into out_buf (libsystem_sandbox
        // allocates 0x3ff0).
        uint64_t args[7];
        if (!copy_in(args, a[2], sizeof args)) return Sys::fail(d::EFAULT_);
        char cls[sandbox::kMaxClassLen] = "com.apple.app-sandbox.read-write";
        if (args[0]) {
          if (int e = copy_in_str(args[0], cls, sizeof cls)) return Sys::fail(e);
        }
        char subj[sandbox::kMaxSubjectLen] = "";
        if (args[2]) {
          if (int e = copy_in_str(args[2], subj, sizeof subj)) return Sys::fail(e);
        }
        char tok[sandbox::kMaxTokenLen];
        const int32_t target_pid = static_cast<int32_t>(args[5]);
        int e = sandbox::issue_extension(cls, static_cast<uint32_t>(args[1]), subj, args[3],
                                         target_pid, tok, sizeof tok);
        if (e) return Sys::fail(e);
        size_t len = strlen(tok) + 1;
        if (!copy_out(args[4], tok, len)) return Sys::fail(d::EFAULT_);
        if (strcmp(cls, "com.apple.sandbox.container") == 0) proc::issue_container(target_pid, subj);
        return Sys::ok();
      }
      if (policy && strcmp(policy, "Sandbox") == 0 && call == 6) {
        // SYSCALL_EXTENSION_CONSUME: {token, token_len, int64_t* handle_out}.
        uint64_t args[3];
        if (!copy_in(args, a[2], sizeof args)) return Sys::fail(d::EFAULT_);
        if (!args[0] || args[1] == 0 || args[1] > sandbox::kMaxTokenLen) return Sys::fail(d::EINVAL_);
        if (args[2] && !vm::range_in_guest(args[2], sizeof(int64_t))) return Sys::fail(d::EFAULT_);
        char tok[sandbox::kMaxTokenLen];
        if (!copy_in(tok, args[0], args[1])) return Sys::fail(d::EFAULT_);
        int64_t h = -1;
        char cpath[512] = {};
        if (int e = sandbox::consume_extension(tok, args[1], &h, cpath, sizeof cpath))
          return Sys::fail(e);
        if (args[2] && !copy_out(args[2], &h, sizeof h)) {
          sandbox::release_extension(h);
          return Sys::fail(d::EFAULT_);
        }
        if (cpath[0]) proc::consume_container(cpath);
        return Sys::ok();
      }
      if (policy && strcmp(policy, "Sandbox") == 0 && call == 7) {
        // SYSCALL_EXTENSION_RELEASE: {int64_t handle}.
        int64_t handle = 0;
        if (!copy_in(&handle, a[2], sizeof handle)) return Sys::fail(d::EFAULT_);
        if (int e = sandbox::release_extension(handle)) return Sys::fail(e);
        return Sys::ok();
      }
      if (policy && strcmp(policy, "Sandbox") == 0) return Sys::ok();
      if (policy && strcmp(policy, "Quarantine") == 0) {
        if (d::g_macos_ssv && call >= 80 && call <= 83) return quarantine_file(call, a[2]);
        if (call == 87) return Sys::ok();  // qtn_proc_apply_to_self
        if (call == 180) {
          // responsibility_get_pid_responsible_for_pid (libquarantine): {pid, u64* responsible
          // pid, u64* its unique id, 0, 0}. xpcproxy's setter (181) keeps nothing here, so
          // every process answers for itself, as an app LaunchServices started does; its
          // unique id is its pid, as proc_info's. Chromium PCHECKs the answer
          // (base/process/process_info_mac.mm): with ENOATTR, Electron apps end at launch.
          uint64_t args[3] = {};
          if (!copy_in(args, a[2], sizeof args)) return Sys::fail(d::EFAULT_);
          if (args[0] == 0 || args[0] > INT32_MAX) return Sys::fail(d::ESRCH_);
          proc::Cred cr{};
          if (!proc::cred_of_pid(static_cast<int32_t>(args[0]), &cr)) return Sys::fail(d::ESRCH_);
          if (args[1] && !copy_out(args[1], &args[0], 8)) return Sys::fail(d::EFAULT_);
          if (args[2] && !copy_out(args[2], &args[0], 8)) return Sys::fail(d::EFAULT_);
          return Sys::ok();
        }
        if (call == 182) {
          // Process responsibility query (libquarantine responsibility_get_*).
          // macOS tccd calls this on every request to resolve the responsible audit token
          // and executable path when building attribution chains (e.g. Dock's
          // kTCCServiceScreenCapture check for minimized window thumbnails). Without it,
          // ENOATTR fails every attribution lookup.
          // Arg layout (10 x uint64_t):
          //   [0] pid, [1] pidversion, [2] audit_token_t* (optional),
          //   [3] size_t* path_len_inout (optional), [4] char* path_buf (optional),
          //   [5] uint64_t* flags/id (optional),
          //   [6..7] and [8..9] optional secondary (size_t* len, char* buf) outputs.
          uint64_t args[10] = {};
          if (!copy_in(args, a[2], sizeof args)) return Sys::fail(d::EFAULT_);
          if (args[0] == 0 || args[0] > INT32_MAX) return Sys::fail(d::ESRCH_);
          int32_t pid = static_cast<int32_t>(args[0]);
          proc::Cred cr{};
          if (!proc::cred_of_pid(pid, &cr)) return Sys::fail(d::ESRCH_);
          if (args[2]) {
            auto audit = trap::audit_identity_of_pid(pid);
            int32_t tok[8] = {audit.auid, static_cast<int32_t>(cr.euid),
                              static_cast<int32_t>(cr.egid), static_cast<int32_t>(cr.ruid),
                              static_cast<int32_t>(cr.rgid), pid, audit.asid, 1};
            if (!copy_out(args[2], tok, sizeof tok)) return Sys::fail(d::EFAULT_);
          }
          if (args[3] && args[4]) {
            uint64_t cap = 0;
            if (!copy_in(&cap, args[3], sizeof cap)) return Sys::fail(d::EFAULT_);
            char path[path::kMax] = {};
            if (proc::path_of(pid, path, sizeof path)) {
              size_t len = strlen(path) + 1;
              if (cap < len) return Sys::fail(d::ERANGE_);
              if (!copy_out(args[4], path, len)) return Sys::fail(d::EFAULT_);
              uint64_t out_len = len;
              if (!copy_out(args[3], &out_len, sizeof out_len)) return Sys::fail(d::EFAULT_);
            } else {
              uint64_t zero = 0;
              if (!copy_out(args[3], &zero, sizeof zero)) return Sys::fail(d::EFAULT_);
            }
          }
          // Secondary attribute buffers are not populated; report 0 length so callers do
          // not interpret the input capacity as written bytes.
          uint64_t zero = 0;
          if (args[6] && args[7] && !copy_out(args[6], &zero, sizeof zero))
            return Sys::fail(d::EFAULT_);
          if (args[8] && args[9] && !copy_out(args[8], &zero, sizeof zero))
            return Sys::fail(d::EFAULT_);
          return Sys::ok();
        }
        // macOS xpcproxy sets up process responsibility here. Like call 87 this
        // is a setter, not a query for an existing quarantine attribute.
        if (call == 181) return Sys::ok();
        return Sys::fail(d::ENOATTR_);     // no quarantine attribute on proc/file
      }
      ILOG(kMissing, "__mac_syscall %s %u", policy ? policy : "?", call);
      return Sys::fail(d::ENOSYS_);
    }
    case B_sysctl: return sysctl(c, a);
    case B_sysctlbyname: return sysctlbyname(c, a);
    case B_bsdthread_register: {
      threads::g_reg.thread_start = a[0];
      threads::g_reg.wqthread = a[1];
      threads::g_reg.pthread_size = a[2];
      threads::g_reg.dispatchqueue_offset = a[5];
      if (a[3] && a[4] >= 16 && vm::range_in_guest(a[3], 16)) {
        memcpy(&threads::g_reg.dispatchqueue_offset, gp<uint8_t>(a[3]) + 8, 8);
      }
      set_dispatchqueue_offset(threads::g_reg.dispatchqueue_offset);
      if (a[3] && a[4] >= 56) {
        uint8_t* data = gp<uint8_t>(a[3]);
        memcpy(&threads::g_reg.tsd_offset, data + 24, 4);
        memcpy(&threads::g_reg.mach_thread_self_offset, data + 32, 4);
        // main_qos: the main thread's QoS as a pthread priority (1 << (8 + class - 1), the
        // relative priority 0xff). As XNU starts it: user-interactive (class 6) where the
        // process was spawned as an app, otherwise the legacy class (4: qos_class_main() is then
        // QOS_CLASS_DEFAULT, never unspecified).
        const bool app = proc::spawned_as_app();
        uint64_t main_qos = 1u << (8 + (app ? 6 : 4) - 1) | 0xff, hint = 0x16f000000ull;
        memcpy(data + 16, &main_qos, 8);
        memcpy(data + 40, &hint, 8);   // stack_addr_hint
        uint32_t policy = 0x100 | 0;   // ulock-based mutexes, first-fit
        memcpy(data + 48, &policy, 4);
        // An app's main thread draws its frames: the GPU's host gives it the frame's
        // performance hint (gpu.h).
        if (app) gpu::frame_thread();
      }
      // FINEPRIO | BSDTHREADCTL | SETSELF | QOS_MAINTENANCE | DISPATCHFUNC | KEVENT |
      // QOS_DEFAULT (no WORKLOOP: libdispatch then delivers events with kevent threads)
      return Sys::ok(0x400000DF);  // + WORKLOOP
    }
    case B_kqueue: return kevent::kqueue_create();
    case B_guarded_kqueue_np: return kevent::kqueue_create();  // (guard*, guardflags)
    case B_kevent: return kevent::kevent(c, 363, a);
    case B_kevent64: return kevent::kevent(c, 369, a);
    case B_kevent_qos: return kevent::kevent(c, 374, a);
    case B_kevent_id: return kevent::kevent(c, 375, a);
    case B_kqueue_workloop_ctl: return kevent::workloop_ctl(a);
    case B_bsdthread_create: return threads::bsdthread_create(c, a);
    case B_bsdthread_terminate: return threads::bsdthread_terminate(c, a);
    case B_workq_open: return Sys::ok();
    case B_workq_kernreturn: return threads::workq_kernreturn(c, a);
    case B_bsdthread_ctl: {
      // (cmd, arg1, arg2, arg3): handle BSDTHREAD_CTL_QOS_MAX_PARALLELISM (0x800) so
      // pthread_qos_max_parallelism / pthread_time_constraint_max_parallelism and
      // os_workgroup_max_parallel_threads receive non-zero core counts matching XNU.
      if (a[0] == 0x800 /*BSDTHREAD_CTL_QOS_MAX_PARALLELISM*/) {
        if (a[3] != 0) return Sys::fail(d::EINVAL_);
        int n = cpu_topo::qos_max_parallelism(cpu_topo::info(), a[1], a[2]);
        if (n == -2) return Sys::fail(d::ENOTSUP_);
        return n < 0 ? Sys::fail(d::EINVAL_) : Sys::ok(static_cast<uint64_t>(n));
      }
      return Sys::ok();
    }
    case B___semwait_signal: case B___semwait_signal_nocancel: {
      // (cond_sem, mutex_sem, timeout, relative, tv_sec, tv_nsec): nanosleep and the
      // legacy condition variables.
      uint32_t cond = static_cast<uint32_t>(a[0]), mutex = static_cast<uint32_t>(a[1]);
      if (mutex) ipc::semaphore_signal(mutex, false);
      int64_t ns = -1;
      if (a[2]) {
        int64_t sec = static_cast<int64_t>(a[4]), nsec = static_cast<int64_t>(a[5]);
        if (sec < 0) sec = 0;
        if (nsec < 0) nsec = 0;
        if (sec > INT64_MAX / 1000000000ll - 1) ns = INT64_MAX;
        else {
          int64_t s = sec * 1000000000ll;
          ns = nsec > INT64_MAX - s ? INT64_MAX : s + nsec;
        }
      }
      if (cond) {
        uint64_t kr = ipc::semaphore_wait(cond, ns);
        if (kr == 0) return Sys::ok();
        if (kr == 49) return Sys::fail(d::ETIMEDOUT_);
        // KERN_ABORTED: a signal ended the wait, which XNU reports as EINTR; a
        // destroyed semaphore is EINVAL.
        return Sys::fail(kr == 14 ? d::EINTR_ : d::EINVAL_);
      }
      if (ns > 0) {
        struct timespec ts = {static_cast<time_t>(ns / 1000000000), static_cast<long>(ns % 1000000000)};
        threads::BlockingGuard bg;
        if (nanosleep(&ts, nullptr) < 0 && errno == EINTR) return Sys::fail(d::EINTR_);
      }
      return Sys::fail(d::ETIMEDOUT_);
    }
    case B_gettid: {
      // gettid(uid*, gid*): the real ids of the identity the calling thread assumed (settid).
      // A thread that assumed none has none to give: ESRCH, and neither pointer is written, as
      // XNU's gettid (bsd/kern/kern_prot.c). Otherwise each id is copied out. An address that
      // is not the guest's is EFAULT here, on purpose: XNU's suword fails with -1, which its
      // arm64 dispatch takes as ERESTART and runs the call again, so the caller never gets
      // past it; EFAULT lets it go on.
      if (!proc::assumed_identity()) return Sys::fail(d::ESRCH_);
      const proc::Cred& cr = proc::cred();
      if (!copy_out(a[0], &cr.ruid, sizeof cr.ruid) || !copy_out(a[1], &cr.rgid, sizeof cr.rgid))
        return Sys::fail(d::EFAULT_);
      return Sys::ok();
    }
    case B_psynch_mutexwait: return psynch_mutexwait(a[0]);
    case B_psynch_mutexdrop: return psynch_mutexdrop(a[0]);
    case B_psynch_cvwait: return psynch_cvwait(a);
    case B_psynch_cvsignal: return psynch_cvsignal(a);
    case B_psynch_cvbroad: return psynch_cvwake(a[0], true);
    case B_psynch_cvclrprepost: return Sys::ok(0);
    case B_psynch_rw_rdlock: return psynch_rw_lock(0, a);
    case B_psynch_rw_wrlock: return psynch_rw_lock(1, a);
    case B_psynch_rw_unlock: return psynch_rw_unlock(a);
    case B_ulock_wait: return do_ulock_wait(static_cast<uint32_t>(a[0]), a[1], a[2], a[3] * 1000);
    case B_ulock_wait2: return do_ulock_wait(static_cast<uint32_t>(a[0]), a[1], a[2], a[3]);
    case B_ulock_wake: return do_ulock_wake(static_cast<uint32_t>(a[0]), a[1]);
    case B_mach_eventlink_signal: return eventlink_result(ipc::eventlink_signal(static_cast<uint32_t>(a[0])), 0);
    case B_mach_eventlink_wait_until: return eventlink_wait_trap(a, false);
    case B_mach_eventlink_signal_wait_until: return eventlink_wait_trap(a, true);
    case B_kdebug_trace64: case B_kdebug_trace: case B_kdebug_trace_string: return Sys::ok();
    case B_kdebug_typefilter: return Sys::fail(d::EINVAL_);
    case B_terminate_with_payload: case B_abort_with_payload: {
      // abort_with_payload(reason_namespace, reason_code, payload, size, reason_string, flags)
      uint64_t str = n == B_abort_with_payload ? a[4] : a[5];
      if (n == B_terminate_with_payload && static_cast<int32_t>(a[0]) != proc::self_pid()) {
        // terminate_with_payload(pid, namespace, code, payload, size, reason_string, flags):
        // another process (RunningBoard ending an app or extension): SIGKILL with a reason.
        ILOG(kMissing, "terminate_with_payload: pid %d ends pid %d: %s", proc::self_pid(),
             static_cast<int32_t>(a[0]), str ? gstr(str) : "");
        const uint64_t k[3] = {a[0], 9, 0};
        return proc::kill(c, k);
      }
      logf("ikernel: %s (pid %d %s) namespace %llu code %#llx: %s", bsd_name(n), proc::self_pid(), g_exe_path,
           (unsigned long long)a[n == B_abort_with_payload ? 0 : 1],
           (unsigned long long)a[n == B_abort_with_payload ? 1 : 2], str ? gstr(str) : "");
      log_guest_frames(c.x()[29]);
      log_crash_messages();
      proc::on_exit(6);
      _exit(134);
    }
    case B_openbyid_np: {
      // openbyid_np(fsid_t *fsid, uint64_t *objid, int oflags) -> fd: open what the volume's
      // (fsid, inode) names, with no path in the call at all. Foundation takes this after it
      // has an inode and wants the file again - replacing one in place, and the Files app's zip
      // of a folder, are written that way - so a call that fails here fails a rename that had
      // nothing else wrong with it.
      //
      // XNU reads the two as the separate pointers the call declares, answers the descriptor as
      // the call's own result, and leaves both inputs as the caller wrote them.
      if (!vm::range_in_guest(a[0], 8) || !vm::range_in_guest(a[1], 8)) return Sys::fail(d::EFAULT_);
      int32_t fsid;
      uint64_t ino;
      memcpy(&fsid, gp<uint8_t>(a[0]), 4);
      memcpy(&ino, gp<uint8_t>(a[1]), 8);
      int dflags = static_cast<int>(a[2]);
      // O_EVTONLY opens a descriptor to be told of changes to; only its number is used
      // afterwards (fstat, kevent, close), which a plain read-only descriptor answers.
      dflags &= ~d::O_EVTONLY_;
      // The flags are open(2)'s, with O_SYMLINK and O_NOFOLLOW_ANY already among them.
      const int lflags = d::open_flags_to_linux(dflags);
      // The descriptor is the call's result, and it is answered only if it is the file that was
      // named: the volume it is on and its number in it. A cached path that has since been
      // replaced (the same name, another file) would otherwise hand back the wrong one.
      //
      // Nothing that changes the file is asked of open: a path that has been replaced names
      // another file by now, and O_TRUNC or O_CREAT on it would empty or make that other file
      // before the identity below could say it is the wrong one. O_CREAT has nothing to make
      // here in any case - an object number is a file that already exists - so it is dropped
      // and the truncation is the descriptor's own, once the descriptor is known to be right.
      const int destructive = lflags & (O_TRUNC | O_APPEND);
      // getattrlist returns object 2 for a volume root. revisiond reopens
      // that directory by ID before it will store a document version. It
      // has no entry in the inode cache and its Linux inode need not be 2.
      const char* root = ino == 2 ? mount_point(fsid) : nullptr;
      if (ino == 2 && !root) return Sys::fail(d::ENOENT_);
      char guest[path::kMax], local[path::kMax];
      auto try_open = [&](const char* guest, int* err_out, bool* stale_out) -> int {
        *stale_out = false;
        char host[path::kMax];
        if (int e = path::resolve(guest, true, host)) {
          *err_out = e;
          *stale_out = (e == d::ENOENT_ || e == d::ENOTDIR_);
          return -1;
        }
        auto path_stale = [&]() {
          struct stat st;
          int rc = (lflags & O_NOFOLLOW) ? lstat(host, &st) : stat(host, &st);
          if (rc != 0) return errno == ENOENT || errno == ENOTDIR;
          return static_cast<uint64_t>(st.st_ino) != ino || !identity_matches(fsid, host);
        };
        const bool want_write =
            (lflags & O_ACCMODE) != O_RDONLY || (lflags & (O_CREAT | O_TRUNC | O_APPEND)) != 0;
        if (sandbox::host_path_denied(host, want_write)) {
          *err_out = d::EPERM_;
          *stale_out = path_stale();
          return -1;
        }
        if (want_write && d::is_read_only_host_path(host)) {
          *err_out = d::EROFS_;
          *stale_out = path_stale();
          return -1;
        }
        bool created = false;
        VolumeAccess opening(host);
        if (!opening) {
          *err_out = d::EBUSY_;
          *stale_out = false;
          return -1;
        }
        int fd = checked_write_open(host, (lflags & ~(O_CREAT | O_TRUNC)) | O_CLOEXEC, 0, created);
        if (fd < 0) {
          const int e = errno;
          *err_out = d::err(e);
          *stale_out = (e == ENOENT || e == ENOTDIR) || path_stale();
          return -1;
        }
        // The number must be the file's, and the volume the one asked for. A volume this kernel
        // does not mount is not answered: XNU's vnode_getfromid, given an id whose mount it
        // cannot resolve, fails too (bsd/vfs/vfs_syscalls.c), and every id a caller can have
        // come from a call that answers with one of this kernel's own (stat's st_dev,
        // getattrlist's ATTR_CMN_FSID, statfs's f_fsid).
        struct stat got;
        if (fstat(fd, &got) != 0 || (root ? volume_dev(host) != fsid : !identity_matches(fsid, host)) ||
            (root ? !S_ISDIR(got.st_mode) || !fd_guest_path(fd, local) || strcmp(local, root) != 0
                  : static_cast<uint64_t>(got.st_ino) != ino)) {
          close(fd);
          *err_out = d::ENOENT_;
          *stale_out = true;
          return -1;
        }
        return fd;
      };
      int fd = -1;
      int err = d::ENOENT_;
      bool stale = true;
      const bool cached = !root && lookup_inode_path(fsid, ino, guest, sizeof guest);
      if (root) {
        fd = try_open(root, &err, &stale);
      } else if (cached) {
        fd = try_open(guest, &err, &stale);
        if (fd < 0 && stale && lookup_local_inode_path(fsid, ino, local, sizeof local) &&
            strcmp(local, guest) != 0) {
          fd = try_open(local, &err, &stale);
        }
      }
      if (!root && fd < 0 && stale) {
        if (find_inode_path(fsid, ino, guest, sizeof guest, cached ? guest : nullptr)) {
          fd = try_open(guest, &err, &stale);
        } else {
          ILOG(kMissing, "openbyid_np dev %#x ino %llu: not seen", fsid, (unsigned long long)ino);
          err = d::ENOENT_;
        }
      }
      if (fd < 0) return Sys::fail(err);
      if ((destructive & O_TRUNC) && ftruncate(fd, 0) != 0) {
        const int e2 = errno;
        close(fd);
        return Sys::fail(d::err(e2));
      }
      if (destructive & O_APPEND) fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_APPEND);
      return Sys::ok(static_cast<uint64_t>(fd));
    }
    case B_fsgetpath:
    case B_fsgetpath_ext: {
      // fsgetpath(buf, size, fsid_t*, objid) / fsgetpath_ext(buf, size, fsid_t*, objid, flags)
      uint32_t fsid[2];
      memcpy(fsid, gp<uint8_t>(a[2]), 8);
      const int32_t dev = static_cast<int32_t>(fsid[0]);
      auto matches_live = [&](const char* candidate) {
        char hp[path::kMax];
        struct stat st;
        return path::resolve(candidate, false, hp) == 0 && lstat(hp, &st) == 0 &&
               identity_matches(dev, hp) && static_cast<uint64_t>(st.st_ino) == a[3];
      };
      char cached[path::kMax], local[path::kMax];
      // APFS object 2 names the mount itself. Don't walk its contents.
      const char* known = a[3] == 2 ? mount_point(dev) : loader::known_path(fsid[0], a[3]);
      if (!known && lookup_inode_path(dev, a[3], cached, sizeof cached)) {
        if (matches_live(cached)) {
          known = cached;
        } else if (lookup_local_inode_path(dev, a[3], local, sizeof local) &&
                   strcmp(local, cached) != 0 && matches_live(local)) {
          known = local;
        }
      }
      // A file the cache has not seen: the volume's own tree is walked for the inode, once,
      // near the bottom of the volume (the containers an app works in are three levels down).
      // Foundation asks for a path by inode before replacing a file in place, and the answer
      // decides whether the replacement happens at all.
      char walked[path::kMax];
      if (!known && find_inode_path(static_cast<int32_t>(fsid[0]), a[3], walked, sizeof walked)) {
        known = walked;
      }
      if (!known) {
        ILOG(kMissing, "fsgetpath dev %#x ino %llu", fsid[0], (unsigned long long)a[3]);
        return Sys::fail(d::ENOENT_);
      }
      if (sandbox::guest_path_denied(known, false)) return Sys::fail(d::EPERM_);
      size_t len = strlen(known) + 1;
      if (len > a[1]) return Sys::fail(d::ENOSPC_);
      memcpy(gp<char>(a[0]), known, len);
      return Sys::ok(len);
    }
    case B_crossarch_trap: return Sys::fail(d::ENOTSUP_);
    case B_proc_info: return proc_info(c, a);
    case B_proc_info_extended_id: return proc_info_extended_id(c, a);
    default: {
      Sys r;
      if (net_call(n, a, &r)) {
        switch (n) {
          case B_sendto: case B_sendto_nocancel:
            return transfer(a[0], true, r, a[4], a[5]);
          case B_sendmsg: case B_sendmsg_nocancel:
            return transfer(a[0], true, r);
          case B_recvfrom: case B_recvfrom_nocancel: {
            if (a[3] & 2) return r;  // MSG_PEEK
            uint64_t plen = (a[4] && a[5] && vm::range_in_guest(a[5], 4)) ? *gp<uint32_t>(a[5]) : 0;
            return transfer(a[0], false, r, a[4], plen);
          }
          case B_recvmsg: case B_recvmsg_nocancel:
            return (a[2] & 2) ? r : transfer(a[0], false, r);
          default: return r;
        }
      }
      if (fs_call(c, n, a, &r)) return r;
      if (misc_call(c, n, a, &r)) return r;
      static constexpr bsd_aio::Ops kAioOps{
          copy_in,
          vm::range_in_guest,
          memobj::prepare_write,
          [](int dsig) {
            int lsig = proc::darwin_signal_to_linux(dsig);
            if (lsig <= 0) return;
            proc::post_signal(proc::self_pid(), dsig);
            if (!guest_signal_is_caught(dsig)) {
              ILOG(kMissing, "aio signal %d: guest signal has no handler", dsig);
              return;
            }
            ::kill(getpid(), lsig);
          },
          kLogFd,
      };
      if (bsd_aio::call(n, a, &r, kAioOps)) return r;
      ILOG(kMissing, "bsd %s (%d)", bsd_name(n), n);
      return Sys::fail(d::ENOSYS_);
    }
  }
}

}  // namespace idroid::trap
