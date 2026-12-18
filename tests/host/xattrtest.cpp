// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of set_owner and set_guest_flags (kernel/darwin.cpp) on special files, and of
// where and how the creation time is kept (set_guest_crtime/get_guest_crtime) and moved
// back (lower_guest_crtime). Linux forbids user.* extended attributes (EPERM) on anything
// other than regular files and directories (Unix domain sockets, FIFOs, symbolic links). Callers that forward helper
// errors (such as setattrlist() with ATTR_CMN_OWNERID/GRPID/FLAGS and chflags()/fchflags())
// otherwise fail with EPERM on special files.
//   scripts/test-host.sh
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <sys/un.h>
#include <sys/xattr.h>
#include <unistd.h>

#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../../kernel/darwin.h"
#include "../../kernel/path.h"

namespace idroid {
uint32_t g_log_mask = 0;
void logf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc(10, stderr);
}
[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc(10, stderr);
  abort();
}
}  // namespace idroid

using namespace idroid;

static int failures;

static void check(bool ok, const char* what) {
  if (!ok) {
    fprintf(stderr, "FAIL %s\n", what);
    ++failures;
  } else {
    printf("ok %s\n", what);
  }
}

int main() {
  const char* tmp = getenv("TMPDIR");
  if (!tmp || !*tmp) tmp = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  char dir[256];
  snprintf(dir, sizeof dir, "%s/xattrtest.XXXXXX", tmp);
  if (!mkdtemp(dir)) {
    perror("mkdtemp");
    return 2;
  }
  path::set_root(dir);

  char reg[512], sock[512], fifo[512], lnk[512], missing[512];
  snprintf(reg, sizeof reg, "%s/reg", dir);
  snprintf(sock, sizeof sock, "%s/s.sock", dir);
  snprintf(fifo, sizeof fifo, "%s/p.fifo", dir);
  snprintf(lnk, sizeof lnk, "%s/lnk", dir);
  snprintf(missing, sizeof missing, "%s/does-not-exist", dir);

  int rfd = open(reg, O_CREAT | O_RDWR, 0644);
  check(rfd >= 0, "create regular file");
  if (rfd >= 0) {
    check(darwin::set_owner(reg, -1, 0, 1, false) == 0, "set_owner on regular file");
    check(darwin::set_owner(reg, -1, 0, 0, false) == 0, "reset set_owner on regular file");
    check(darwin::set_guest_flags(reg, -1, 0x20, false) == 0, "set_guest_flags on regular file");
    check(darwin::set_guest_flags(reg, -1, 0, false) == 0, "clear set_guest_flags on regular file");
    close(rfd);
  }

  // Unix domain socket (fd checks always run; path checks skip only if host SELinux denies bind).
  int sfd = socket(AF_UNIX, SOCK_STREAM, 0);
  check(sfd >= 0, "create Unix socket");
  if (sfd >= 0) {
    check(darwin::set_owner(nullptr, sfd, 0, 1) == 0, "set_owner(fd) on Unix socket");
    check(darwin::set_guest_flags(nullptr, sfd, 0x20) == 0, "set_guest_flags(fd) on Unix socket");
    struct sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof addr.sun_path, "%s", sock);
    if (bind(sfd, reinterpret_cast<struct sockaddr*>(&addr), sizeof addr) == 0) {
      printf("ok bind Unix socket\n");
      check(darwin::set_owner(sock, -1, 0, 1, false) == 0, "set_owner(nofollow) on Unix socket");
      check(darwin::set_owner(sock, -1, 0, 1, true) == 0, "set_owner(follow) on Unix socket");
      check(darwin::set_owner(sock, -1, 0, 0, false) == 0, "reset set_owner on Unix socket");
      check(darwin::set_guest_flags(sock, -1, 0x20, false) == 0, "set_guest_flags on Unix socket");
    } else if (errno == EACCES) {
      printf("skip bound Unix socket path checks (EACCES in %s)\n", dir);
    } else {
      check(false, "bind Unix socket");
    }
    close(sfd);
  }

  if (mkfifo(fifo, 0644) == 0) {
    printf("ok create FIFO\n");
    check(darwin::set_owner(fifo, -1, 0, 1, false) == 0, "set_owner on FIFO");
    check(darwin::set_guest_flags(fifo, -1, 0x20, false) == 0, "set_guest_flags on FIFO");
  } else if (errno == EACCES) {
    printf("skip FIFO checks (EACCES in %s)\n", dir);
  } else {
    check(false, "create FIFO");
  }

  check(symlink("reg", lnk) == 0, "create symlink");
  int flags = darwin::O_SYMLINK_ | darwin::O_NONBLOCK_;
  int fd = open(reg, darwin::open_flags_to_linux(flags, reg));
  check(fd >= 0 && fsetxattr(fd, "user.probe", "1", 1, 0) == 0 && fremovexattr(fd, "user.probe") == 0,
        "O_SYMLINK allows descriptor xattrs on a regular file");
  if (fd >= 0) close(fd);
  fd = open(lnk, darwin::open_flags_to_linux(flags, lnk));
  struct stat st;
  check(fd >= 0 && fstat(fd, &st) == 0 && S_ISLNK(st.st_mode), "O_SYMLINK opens the link itself");
  if (fd >= 0) close(fd);
  check(darwin::set_owner(lnk, -1, 0, 1, false) == 0, "set_owner(nofollow) on symlink");
  check(darwin::set_guest_flags(lnk, -1, 0x20, false) == 0, "set_guest_flags(nofollow) on symlink");

  // Restrictive guest modes (e.g. 0440 read-only package files) keep host files owner-writable,
  // allowing subsequent set_owner xattr updates and persisting 0440 across stat/apply_guest_mode.
  check(darwin::set_guest_mode(reg, -1, 0440) == 0, "set_guest_mode 0440");
  check(stat(reg, &st) == 0 && (st.st_mode & 0600) == 0600,
        "host inode keeps 0600 owner-writable");
  check(darwin::set_owner(reg, -1, 0, 0) == 0 && darwin::set_owner(reg, -1, 501, 501) == 0,
        "set_owner xattr succeeds on 0440 guest-mode file");
  check(stat(reg, &st) == 0, "stat 0440 file");
  darwin::apply_guest_mode(st, reg, -1);
  check((st.st_mode & 07777) == 0440 && st.st_uid == 501 && st.st_gid == 501,
        "apply_guest_mode restores 0440 and uid 501");

  check(darwin::default_owner("/root/private/var/jb/usr/bin/dpkg", -1) == 0,
        "/private/var/jb defaults to root (0)");
  check(darwin::default_owner("/root/private/var/jb/var/mobile/Library", -1) == 501,
        "/private/var/jb/var/mobile defaults to mobile (501)");

  // Error handling for missing paths and invalid descriptors is preserved.
  check(darwin::set_owner(missing, -1, 0, 1, false) == darwin::ENOENT_, "set_owner ENOENT on missing path");
  check(darwin::set_owner(nullptr, 9999, 0, 1) == darwin::EBADF_, "set_owner EBADF on bad fd");
  check(darwin::set_guest_flags(missing, -1, 0x20, false) == darwin::ENOENT_, "set_guest_flags ENOENT on missing path");

  // The creation time (set_guest_crtime/get_guest_crtime): kept on a macOS guest's writable
  // /Applications and /System/Volumes/Data, refused on its sealed System volume, and read
  // through a descriptor after the file is unlinked or opened with O_PATH.
  darwin::g_macos_ssv = true;
  char apps[512], app[512], sys[512], data[512], datafile[512], sealed[512];
  snprintf(apps, sizeof apps, "%s/Applications", dir);
  snprintf(app, sizeof app, "%s/Applications/a", dir);
  snprintf(sys, sizeof sys, "%s/System", dir);
  snprintf(sealed, sizeof sealed, "%s/System/s", dir);
  snprintf(data, sizeof data, "%s/System/Volumes", dir);
  mkdir(apps, 0755);
  mkdir(sys, 0755);
  mkdir(data, 0755);
  snprintf(data, sizeof data, "%s/System/Volumes/Data", dir);
  mkdir(data, 0755);
  snprintf(datafile, sizeof datafile, "%s/System/Volumes/Data/d", dir);
  close(open(app, O_CREAT | O_RDWR, 0644));
  close(open(datafile, O_CREAT | O_RDWR, 0644));
  close(open(sealed, O_CREAT | O_RDWR, 0644));
  int64_t sec = 0, nsec = 0;
  check(darwin::set_guest_crtime(app, -1, 1600000000, 5) == 0 && darwin::get_guest_crtime(app, -1, true, &sec, &nsec) &&
            sec == 1600000000 && nsec == 5,
        "creation time round trip under /Applications on macOS");
  check(darwin::set_guest_crtime(datafile, -1, 1600000001, 6) == 0 &&
            darwin::get_guest_crtime(datafile, -1, true, &sec, &nsec) && sec == 1600000001 && nsec == 6,
        "creation time round trip under /System/Volumes/Data on macOS");
  check(darwin::set_guest_crtime(sealed, -1, 1, 0) == darwin::EROFS_, "creation time refused on the sealed System volume");
  char hardware[512];
  snprintf(hardware, sizeof hardware, "%s/System/Volumes/Hardware", dir);
  mkdir(hardware, 0755);
  check(!darwin::is_macos_sealed_guest_path("/System/Volumes/Hardware/config") &&
            darwin::is_macos_sealed_guest_path("/System/Volumes/HardwareOther") &&
            darwin::is_macos_sealed_guest_path("/System/Volumes"),
        "the Hardware volume, but not its parent or a similar name, is writable");
  int hfd = open(hardware, O_RDONLY | O_DIRECTORY);
  check(hfd >= 0 && !darwin::is_macos_sealed_fd(hfd) &&
            darwin::set_guest_flags(hardware, -1, 0x20, false) == 0 &&
            darwin::get_guest_flags(hardware, -1, false) == 0x20,
        "Hardware flags survive a round trip and agree with descriptor policy");
  if (hfd >= 0) close(hfd);
  rmdir(hardware);
  check(darwin::set_guest_flags(datafile, -1, 0x20, false) == 0 &&
            darwin::get_guest_flags(datafile, -1, false) == 0x20,
        "writable Mac Data files keep guest flags");
  uint32_t first = 0, again = 0;
  int doc = open(datafile, O_RDWR);
  const uint32_t tracked = darwin::UF_TRACKED_;
  check(doc >= 0 && !darwin::set_guest_flags(nullptr, doc, tracked) &&
            darwin::get_guest_flags(datafile, -1, false, &first) == tracked && first,
        "enabling Mac document tracking allocates a nonzero ID");
  check(!darwin::set_guest_flags(datafile, -1, tracked | 0x20) &&
            darwin::get_guest_flags(nullptr, doc, true, &again) == (tracked | 0x20) && first == again,
        "changing unrelated flags keeps the ID across paths and descriptors");
  int pinned = open(datafile, O_PATH);
  check(pinned >= 0 && darwin::get_guest_flags(nullptr, pinned, false, &again) == (tracked | 0x20) && first == again,
        "O_PATH reports the same document ID");
  if (pinned >= 0) close(pinned);
  check(!darwin::set_guest_flags(datafile, -1, 0) &&
            !darwin::get_guest_flags(nullptr, doc, true, &again) && !again &&
            !darwin::set_guest_flags(datafile, -1, tracked) &&
            darwin::get_guest_flags(nullptr, doc, true, &again) == tracked && again && first != again,
        "turning tracking off and back on cannot revive earlier revisions");
  if (doc >= 0) close(doc);
  check(darwin::set_owner(app, -1, 501, 20, false) == 0, "record the owner of an installed Mac application");
  struct stat app_st{};
  bool have_app = lstat(app, &app_st) == 0;
  if (have_app) darwin::apply_guest_mode(app_st, app, -1, false);
  check(have_app && app_st.st_uid == 501 && app_st.st_gid == 20, "installed Mac application retains its recorded owner");
  int afd = open(app, O_RDONLY);
  check(afd >= 0 && darwin::get_guest_crtime(nullptr, afd, true, &sec, &nsec) && sec == 1600000000,
        "creation time by descriptor alone under /Applications on macOS");
  if (afd >= 0) close(afd);
  darwin::g_macos_ssv = false;
  check(!darwin::get_guest_crtime(app, -1, true, &sec, &nsec), "no creation time lookup under /Applications on iOS");

  int cfd = open(reg, O_CREAT | O_RDWR, 0644);
  int pfd = open(reg, O_PATH);
  check(cfd >= 0 && pfd >= 0 && darwin::set_guest_crtime(nullptr, cfd, 1500000000, 7) == 0, "set creation time by descriptor");
  unlink(reg);
  char gone[600];
  snprintf(gone, sizeof gone, "%s (deleted)", reg);
  sec = nsec = 0;
  check(darwin::get_guest_crtime(gone, cfd, true, &sec, &nsec) && sec == 1500000000 && nsec == 7,
        "creation time through the descriptor of an unlinked file");
  sec = nsec = 0;
  check(darwin::get_guest_crtime(gone, pfd, true, &sec, &nsec) && sec == 1500000000 && nsec == 7,
        "creation time through an O_PATH descriptor of an unlinked file");
  if (cfd >= 0) close(cfd);
  if (pfd >= 0) close(pfd);

  // A directory opened with O_SYMLINK is an O_PATH descriptor; read without following
  // (getattrlist's FSOPT_NOFOLLOW), it is still no link and keeps its creation time.
  char bdir[512];
  snprintf(bdir, sizeof bdir, "%s/born", dir);
  mkdir(bdir, 0755);
  int dfd = open(bdir, darwin::open_flags_to_linux(darwin::O_SYMLINK_, bdir));
  sec = nsec = 0;
  check(dfd >= 0 && fcntl(dfd, F_GETFL) & O_PATH, "O_SYMLINK opens a directory as O_PATH");
  check(darwin::set_guest_crtime(bdir, -1, 1500000001, 8) == 0 &&
            darwin::get_guest_crtime(nullptr, dfd, false, &sec, &nsec) && sec == 1500000001 && nsec == 8,
        "creation time through a directory's O_PATH descriptor, not followed");
  if (dfd >= 0) close(dfd);
  rmdir(bdir);

  // iOS's immutable trees: no creation time is written where none is read, by name or by
  // setattrlist's /proc/self/fd/N name of the file.
  char app2[512];
  snprintf(app2, sizeof app2, "%s/Applications/b", dir);
  close(open(app2, O_CREAT | O_RDWR, 0644));
  int64_t raw[2];
  check(darwin::set_guest_crtime(app2, -1, 1600000002, 0) == 0 &&
            getxattr(app2, "user.idroid.crtime", raw, sizeof raw) < 0,
        "no creation time written under /Applications on iOS");
  int a2fd = open(app2, O_PATH);
  char a2proc[64];
  snprintf(a2proc, sizeof a2proc, "/proc/self/fd/%d", a2fd);
  check(a2fd >= 0 && darwin::set_guest_crtime(a2proc, -1, 1600000003, 0) == 0 &&
            getxattr(app2, "user.idroid.crtime", raw, sizeof raw) < 0,
        "no creation time written under /Applications on iOS through /proc/self/fd");
  if (a2fd >= 0) close(a2fd);
  unlink(app2);

  // A modification time set before the creation time takes it back with it (XNU, APFS); a
  // later one leaves it. With none recorded, the change time from before is the creation time.
  char early[512];
  snprintf(early, sizeof early, "%s/early", dir);
  close(open(early, O_CREAT | O_RDWR, 0644));
  struct stat before;
  auto set_mtime = [&](int64_t s, long ns) {
    stat(early, &before);
    struct timespec t[2] = {{0, UTIME_OMIT}, {static_cast<time_t>(s), ns}};
    utimensat(AT_FDCWD, early, t, 0);
    darwin::lower_guest_crtime(early, -1, before.st_ctim);
  };
  darwin::set_guest_crtime(early, -1, 1600000000, 0);
  set_mtime(1500000000, 4);
  sec = nsec = 0;
  check(darwin::get_guest_crtime(early, -1, true, &sec, &nsec) && sec == 1500000000 && nsec == 4,
        "an earlier modification time moves the creation time back");
  set_mtime(1700000000, 0);
  check(darwin::get_guest_crtime(early, -1, true, &sec, &nsec) && sec == 1500000000 && nsec == 4,
        "a later modification time leaves the creation time");
  darwin::set_guest_crtime(early, -1, 4000000000, 0);
  int efd = open(early, O_RDWR);
  stat(early, &before);
  futimens(efd, nullptr);
  darwin::lower_guest_crtime(nullptr, efd, before.st_ctim);
  struct stat now_st;
  fstat(efd, &now_st);
  check(darwin::get_guest_crtime(nullptr, efd, true, &sec, &nsec) && sec == now_st.st_mtim.tv_sec &&
            nsec == now_st.st_mtim.tv_nsec,
        "the current time moves a creation time ahead of it back, by descriptor");
  if (efd >= 0) close(efd);
  unlink(early);
  close(open(early, O_CREAT | O_RDWR, 0644));
  set_mtime(1500000000, 5);
  check(darwin::get_guest_crtime(early, -1, true, &sec, &nsec) && sec == 1500000000 && nsec == 5,
        "an earlier modification time of a file with no creation time recorded");
  unlink(early);

  unlink(app);
  unlink(datafile);
  unlink(sealed);
  rmdir(data);
  snprintf(data, sizeof data, "%s/System/Volumes", dir);
  rmdir(data);
  rmdir(sys);
  rmdir(apps);

  unlink(reg);
  unlink(sock);
  unlink(fifo);
  unlink(lnk);
  rmdir(dir);

  if (failures) {
    fprintf(stderr, "xattrtest: %d failed\n", failures);
    return 1;
  }
  printf("xattrtest: all ok\n");
  return 0;
}
