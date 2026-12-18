// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of the disk images' volumes (kernel/diskimage.cpp):
// - the f_mntfromname a volume gets (mount_source) is cut to the mount table's room at a whole
//   character, never inside a UTF-8 sequence or a %-escape, so statfs and
//   ATTR_VOL_MOUNTEDDEVICE give no malformed UTF-8 for a long non-ASCII name;
// - an eject moves the volume's files into a hidden folder of /Volumes before deleting them,
//   and a boot removes such a folder that an eject cut short (the guest powered off during
//   the deletion), as it does an attach's staging folder and the volumes still attached;
// - an eject leaves the mount table, moves the files and takes its volume out of the list of
//   attached volumes under the list's lock, before deleting them: an attach that reuses the
//   mount point meanwhile stays listed and is never moved away;
// - a list that cannot be written is left whole, and a boot removes a listed folder only when
//   it still carries the attachment's token: never a folder made at that place since;
// - an eject checks whether the volume is busy once it holds the list's lock: a file opened
//   while it waited keeps the volume attached;
// - an attach that fails leaves the mount point it was given as it was, empty or with a file
//   written into it (a fake fwprep unpacks the image); the slot it reserves first is read-only
//   but seen by no query until the volume is there;
// - an eject moves the volume's folder away while it is still read-only, and a folder that
//   cannot move stays mounted, read-only, with its files; the hidden folders of attaches and
//   ejects are read-only even when no volume is attached (one killed in the middle left them);
// - a reservation whose attach is gone (exited, or a zombie) is freed, by a read-only check or
//   add_volume, and never mistaken for a new attach's at the same place; one whose process
//   cannot be told about (/proc unreadable) is kept.
//   scripts/test-host.sh
#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <ctime>
#include <string>
#include <thread>
#include <vector>

#include "../../kernel/darwin.h"
#include "../../kernel/diskimage.h"
#include "../../kernel/path.h"
#include "../../kernel/proc.h"
#include "../../kernel/sandbox.h"
#include "../../kernel/shm.h"
#include "../../kernel/trap.h"

namespace idroid {
uint32_t g_log_mask = 0;
char g_exe_path[1024];
void logf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
}
[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
  abort();
}
}  // namespace idroid

// The quarantine syscall arguments below point at this test's own buffers.
namespace idroid::trap {
bool copy_in(void* dst, uint64_t src, size_t n) {
  memcpy(dst, reinterpret_cast<const void*>(src), n);
  return true;
}
bool copy_out(uint64_t dst, const void* src, size_t n) {
  memcpy(reinterpret_cast<void*>(dst), src, n);
  return true;
}
}  // namespace idroid::trap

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

// Whether s is well-formed UTF-8 (no cut sequence at its end).
static bool valid_utf8(const char* s) {
  for (const unsigned char* p = reinterpret_cast<const unsigned char*>(s); *p;) {
    size_t len = *p < 0x80 ? 1 : (*p & 0xe0) == 0xc0 ? 2 : (*p & 0xf0) == 0xe0 ? 3 : (*p & 0xf8) == 0xf0 ? 4 : 0;
    if (!len) return false;
    for (size_t i = 1; i < len; ++i)
      if ((p[i] & 0xc0) != 0x80) return false;
    p += len;
  }
  return true;
}

// Whether every '%' of s starts a whole escape.
static bool whole_escapes(const char* s) {
  for (const char* p = strchr(s, '%'); p; p = strchr(p + 1, '%'))
    if (!p[1] || !p[2]) return false;
  return true;
}

static std::string source(const std::string& name) {
  char out[diskimage::kSourceMax];
  diskimage::mount_source(name.c_str(), out, sizeof out);
  return out;
}

static void test_mount_source() {
  check(source("Firefox") == "idroid-dmg:Firefox", "an ASCII name is kept");
  check(source("My Disk/1") == "idroid-dmg:My%20Disk%2F1", "spaces and slashes are escaped");
  check(source("Caf\xc3\xa9") == "idroid-dmg:Caf\xc3\xa9", "a whole UTF-8 character is kept");
  check(source("a\xff" "b") == "idroid-dmg:a%FFb", "a byte of no character is escaped");
  check(source("a\xe4\xb8") == "idroid-dmg:a%E4%B8", "a cut character in the name is escaped");

  // 39 three-byte characters: 11 + 117 bytes, one more than the room. The last one goes whole.
  std::string han;
  for (int i = 0; i < 39; ++i) han += "\xe4\xb8\xad";  // U+4E2D
  std::string s = source(han);
  check(s.size() == 11 + 38 * 3, "39 CJK characters: 38 fit");
  check(valid_utf8(s.c_str()), "39 CJK characters: valid UTF-8");

  // Four-byte characters at each offset from the end of the room.
  for (int pad = 0; pad < 4; ++pad) {
    std::string name(static_cast<size_t>(pad), 'x');
    for (int i = 0; i < 40; ++i) name += "\xf0\x9f\x98\x80";  // U+1F600
    s = source(name);
    char what[64];
    snprintf(what, sizeof what, "four-byte characters after %d bytes: valid UTF-8, fits", pad);
    check(valid_utf8(s.c_str()) && s.size() < diskimage::kSourceMax && s.size() + 4 >= diskimage::kSourceMax - 1,
          what);
  }

  // Escapes at each offset from the end of the room.
  for (int pad = 0; pad < 3; ++pad) {
    std::string name(static_cast<size_t>(pad), 'x');
    name += std::string(60, ' ');
    s = source(name);
    char what[64];
    snprintf(what, sizeof what, "escapes after %d bytes: whole, fits", pad);
    check(whole_escapes(s.c_str()) && s.size() < diskimage::kSourceMax && s.size() + 3 >= diskimage::kSourceMax - 1,
          what);
  }

  // A name that fills the room exactly is not cut.
  std::string exact(diskimage::kSourceMax - 1 - 11, 'a');
  check(source(exact) == "idroid-dmg:" + exact, "a name that fits exactly is whole");
}

static void put_file(const std::string& p, size_t size) {
  int fd = open(p.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0) fatal("open %s: %s", p.c_str(), strerror(errno));
  std::string data(size, 'd');
  if (write(fd, data.data(), data.size()) != static_cast<ssize_t>(data.size())) fatal("write %s", p.c_str());
  close(fd);
}

static void make_tree(const std::string& dir) {
  mkdir(dir.c_str(), 0755);
  mkdir((dir + "/App.app").c_str(), 0755);
  put_file(dir + "/App.app/binary", 1 << 16);
  put_file(dir + "/readme", 100);
}

static bool exists(const std::string& p) {
  struct stat st;
  return lstat(p.c_str(), &st) == 0;
}

// The attachment token attach gives a volume's folder (diskimage.cpp: kMarkAttr).
static void mark(const std::string& dir, const char* token) {
  if (setxattr(dir.c_str(), "user.idroid.volume", token, strlen(token), 0) != 0)
    fatal("setxattr %s: %s", dir.c_str(), strerror(errno));
}

static ino_t inode(const std::string& p) {
  struct stat st;
  return lstat(p.c_str(), &st) == 0 ? st.st_ino : 0;
}

// The names in dir that start with prefix.
static int count_prefixed(const std::string& dir, const char* prefix) {
  int n = 0;
  if (DIR* d = opendir(dir.c_str())) {
    while (dirent* e = readdir(d))
      if (strncmp(e->d_name, prefix, strlen(prefix)) == 0) ++n;
    closedir(d);
  }
  return n;
}

static std::string read_file(const std::string& p) {
  std::string all;
  if (FILE* f = fopen(p.c_str(), "r")) {
    char buf[512];
    for (size_t n; (n = fread(buf, 1, sizeof buf, f)) > 0;) all.append(buf, n);
    fclose(f);
  }
  return all;
}

// The lock attaches and ejects hold (diskimage.cpp: lock_list), as another process holds it.
static int hold_list_lock(const std::string& top) {
  int fd = open((top + "/attached-volumes.lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (fd < 0 || flock(fd, LOCK_EX) != 0) fatal("attached-volumes.lock: %s", strerror(errno));
  return fd;
}

static void write_list(const std::string& top, const std::string& content) {
  FILE* l = fopen((top + "/attached-volumes").c_str(), "w");
  if (!l) fatal("attached-volumes: %s", strerror(errno));
  fputs(content.c_str(), l);
  fclose(l);
}

// While an eject deletes a large volume, another attach takes its mount point and lists it
// (as attach does: under the list's lock). The eject must not take that record out.
static void test_reuse_during_eject(const std::string& top) {
  std::string root = top + "/root", volumes = root + "/Volumes", vol = volumes + "/Big";
  std::string list = top + "/attached-volumes";
  for (int attempt = 0; attempt < 5; ++attempt) {
    mkdir(vol.c_str(), 0755);
    int files = 4000 << attempt;
    for (int d = 0; d < files / 200; ++d) {
      std::string sub = vol + "/d" + std::to_string(d);
      mkdir(sub.c_str(), 0755);
      for (int f = 0; f < 200; ++f) put_file(sub + "/f" + std::to_string(f), 0);
    }
    if (trap::add_volume("/Volumes/Big", "idroid-dmg:Big", "Big", 0x1, "/Users/u/Big.dmg", 1, 3, 1 << 20, 0) < 0)
      fatal("add_volume Big");
    write_list(top, "tbig " + vol + "\n");

    std::atomic<int> detached{-1};
    std::atomic<bool> ended{false};
    std::thread eject([&] {
      detached = diskimage::detach("/Volumes/Big", true);
      ended = true;
    });
    // The mount point free while the eject's folder is still being deleted: the window. Not
    // waited for past the eject's end, or a bound (a broken eject that never moves it).
    bool in_window = false;
    for (time_t deadline = time(nullptr) + 30; !ended && time(nullptr) < deadline;) {
      if ((in_window = !exists(vol) && count_prefixed(volumes, ".idroid-detach-") > 0)) break;
    }
    if (in_window) {
      // The replacement attach: its folder at the mount point, listed under the lock.
      int fd = hold_list_lock(top);
      mkdir(vol.c_str(), 0755);
      int lf = open(list.c_str(), O_WRONLY | O_APPEND);
      std::string line = "tnew " + vol + "\n";
      if (lf < 0 || write(lf, line.data(), line.size()) < 0) fatal("append to the list");
      close(lf);
      close(fd);
    }
    eject.join();
    check(detached == 0, "the large volume is ejected");
    if (detached != 0) return;
    if (!in_window) {
      printf("the eject was too quick to see (%d files): again with more\n", files);
      continue;
    }
    check(read_file(list).find("tnew " + vol + "\n") != std::string::npos,
          "an attach at the mount point during an eject's deletion stays listed");
    check(exists(vol), "the replacement's folder is kept");
    check(count_prefixed(volumes, ".idroid-detach-") == 0, "the eject's folder is gone");
    rmdir(vol.c_str());
    return;
  }
  check(false, "an eject's deletion was seen in progress");
}

// An eject leaves the mount table only once it holds the list's lock: while an attach holds it
// (here, about to take an empty mount point), the volume is still there, so the attach sees it
// attached and goes elsewhere, and the eject never moves the attach's volume away.
static void test_eject_waits_for_lock(const std::string& top) {
  std::string volumes = top + "/root/Volumes", vol = volumes + "/Empty";
  mkdir(vol.c_str(), 0755);  // an empty volume: an attach could rmdir it
  if (trap::add_volume("/Volumes/Empty", "idroid-dmg:Empty", "Empty", 0x1, "/Users/u/Empty.dmg", 1, 4, 1 << 20, 0) < 0)
    fatal("add_volume Empty");
  write_list(top, "tempty " + vol + "\n");
  int fd = hold_list_lock(top);
  std::atomic<int> detached{-1};
  std::thread eject([&] { detached = diskimage::detach("/Volumes/Empty", true); });
  usleep(300 * 1000);
  check(trap::is_volume("/Volumes/Empty") && exists(vol) && detached == -1,
        "an eject waits for the list's lock before it leaves the mount table");
  close(fd);
  eject.join();
  check(detached == 0 && !trap::is_volume("/Volumes/Empty") && !exists(vol), "then it ejects");
  check(read_file(top + "/attached-volumes").empty(), "and its record is gone");
}

// A list that cannot be written is left as it was (never half written), and an eject still
// ejects: the record left only names a folder for the next boot to remove.
static void test_list_write_fails(const std::string& top) {
  std::string volumes = top + "/root/Volumes", vol = volumes + "/Vol2", other = volumes + "/Other";
  make_tree(vol);
  if (trap::add_volume("/Volumes/Vol2", "idroid-dmg:Vol2", "Vol2", 0x1, "/Users/u/Vol2.dmg", 1, 5, 1 << 20, 0) < 0)
    fatal("add_volume Vol2");
  std::string before = "t3 " + other + "\nt4 " + vol + "\n";
  write_list(top, before);
  // The new list's place taken by a folder: it cannot be written.
  std::string blocker = top + "/attached-volumes.new";
  mkdir(blocker.c_str(), 0755);
  put_file(blocker + "/x", 1);
  check(diskimage::detach("/Volumes/Vol2", true) == 0 && !exists(vol), "an eject with an unwritable list ejects");
  check(read_file(top + "/attached-volumes") == before, "the list that could not be written is whole");
  unlink((blocker + "/x").c_str());
  rmdir(blocker.c_str());
  // The record left names the place: a folder of the user's made there since is not removed.
  mkdir(vol.c_str(), 0755);
  put_file(vol + "/mine", 10);
  diskimage::boot();
  check(exists(vol + "/mine"), "boot keeps a folder made where an eject's record was left");
  unlink((vol + "/mine").c_str());
  rmdir(vol.c_str());
}

namespace idroid::trap {
int clone_tree(char (&src)[path::kMax], char (&dst)[path::kMax], bool own);
}

// Pause the real clone between entries, with only directory descriptors
// open. A separate process attempts to eject before the first nested file.
static const char* clone_pause;
static bool clone_busy;
extern "C" DIR* __real_opendir(const char*);
extern "C" DIR* __wrap_opendir(const char* name) {
  if (clone_pause && !strcmp(name, clone_pause)) {
    clone_pause = nullptr;
    pid_t child = fork();
    if (!child) _exit(diskimage::detach("/Volumes/Busy", false) == darwin::EBUSY_ ? 0 : 1);
    int status = 0;
    clone_busy = child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status);
  }
  return __real_opendir(name);
}

// A file opened from another process while a non-forced eject waits for the list's lock keeps
// the volume attached: the busy check is made under the lock. The eject runs in a child (in_use
// looks at the guest's processes); this process, in the process table, opens the file.
static void test_busy_after_lock(const std::string& top) {
  std::string volumes = top + "/root/Volumes", vol = volumes + "/Busy";
  make_tree(vol);
  if (trap::add_volume("/Volumes/Busy", "idroid-dmg:Busy", "Busy", 0x1, "/Users/u/Busy.dmg", 1, 6, 1 << 20, 0) < 0)
    fatal("add_volume Busy");
  {
    trap::VolumeAccess reader((vol + "/readme").c_str());
    check(reader && diskimage::detach("/Volumes/Busy", false) == darwin::EBUSY_,
          "an open before fd publication prevents eject");
  }
  {
    // Hold exactly the reservation detach uses around in_use. An opener
    // in another process must not slip in after its /proc entry was scanned.
    trap::VolumeAccess scan(vol.c_str(), trap::VolumeAccess::Kind::Eject);
    if (!scan) fatal("begin busy scan");
    pid_t opener = fork();
    if (!opener) {
      trap::VolumeAccess during((vol + "/readme").c_str());
      trap::VolumeAccess other((vol + "2/readme").c_str());
      _exit(!during && other ? 0 : 1);
    }
    int status = 0;
    check(opener > 0 && waitpid(opener, &status, 0) == opener && WIFEXITED(status) && !WEXITSTATUS(status),
          "concurrent open during busy scan refused only on the ejecting volume");
  }
  char src[path::kMax], dst[path::kMax];
  snprintf(src, sizeof src, "%s", vol.c_str());
  snprintf(dst, sizeof dst, "%s/root/Copied", top.c_str());
  {
    trap::VolumeAccess scan(vol.c_str(), trap::VolumeAccess::Kind::Eject);
    check(scan && trap::clone_tree(src, dst, false) == darwin::EBUSY_ && !exists(dst),
          "clone during eject fails before creating its destination");
  }
  std::string pause = vol + "/App.app";
  clone_pause = pause.c_str();
  int copied = trap::clone_tree(src, dst, false);
  clone_pause = nullptr;
  check(!copied && clone_busy && trap::is_volume("/Volumes/Busy"),
        "non-forced eject between recursive clone entries fails with EBUSY");
  check(read_file(std::string(dst) + "/App.app/binary") == std::string(1 << 16, 'd') &&
            read_file(std::string(dst) + "/readme") == std::string(100, 'd'),
        "recursive copy completes with the whole bundle intact");
  int lock = hold_list_lock(top);
  pid_t child = fork();
  if (child == 0) {
    close(lock);  // the parent's hold, not this process's: flock is per open file
    int e = diskimage::detach("/Volumes/Busy", false);
    _exit(e == 16 ? 0 : 1);  // EBUSY
  }
  usleep(300 * 1000);  // the eject waits for the lock
  int open_file = open((vol + "/readme").c_str(), O_RDONLY);
  close(lock);
  int status = 0;
  waitpid(child, &status, 0);
  check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "an eject refuses a volume made busy while it waited");
  check(trap::is_volume("/Volumes/Busy") && exists(vol + "/readme"), "the busy volume stays attached");
  close(open_file);
  {
    trap::VolumeAccess retry((vol + "/readme").c_str());
    check(static_cast<bool>(retry), "busy eject restores access");
  }
  check(diskimage::detach("/Volumes/Busy", false) == 0 && !exists(vol), "once closed, it ejects");
}

// fwprep's stand-in: unpacks a volume named Fake of one file, as `fwprep dmg IMAGE DEST`.
static std::string fake_fwprep(const std::string& top) {
  const char* sh = access("/system/bin/sh", X_OK) == 0 ? "/system/bin/sh" : "/bin/sh";
  const char* mk = access("/system/bin/mkdir", X_OK) == 0 ? "/system/bin/mkdir" : "/bin/mkdir";
  std::string p = top + "/fwprep";
  FILE* f = fopen(p.c_str(), "w");
  if (!f) fatal("%s: %s", p.c_str(), strerror(errno));
  fprintf(f, "#!%s\n%s -p \"$3/App.app\" || exit 1\necho data > \"$3/App.app/file\"\n"
             "echo 'capacity 1048576 0'\necho 'volume Fake'\n", sh, mk);
  fclose(f);
  chmod(p.c_str(), 0755);
  return p;
}

// An attach given an empty mount point that fails (the list cannot be written, the mount table
// is full) leaves that folder as it was; one that succeeds takes its place, marked and listed.
// A reserved (pending) slot: read-only, but not mounted for any query until published.
static void test_pending_slot(const std::string& top) {
  std::string place = top + "/root/Volumes/Pending";
  int32_t fsid = trap::add_volume("/Volumes/Pending", "idroid-dmg:P", "P", 0x1, "/Users/u/P.dmg", 7, 77, 1 << 20, 0, true);
  check(fsid >= 0, "a slot is reserved");
  check(trap::add_volume("/Volumes/Pending", "idroid-dmg:P", "P", 0x1, "/Users/u/P2.dmg", 7, 76, 1 << 20, 0, true) == -2,
        "a live reservation's mount point is not reserved twice");
  char on[256];
  std::vector<trap::AttachedVolume> vols(16);
  int n = trap::list_volumes(vols.data(), 16);
  bool listed = false;
  for (int i = 0; i < n; ++i) listed |= strcmp(vols[i].on, "/Volumes/Pending") == 0;
  check(!trap::is_volume("/Volumes/Pending") && !trap::volume_of_image(7, 77, on, sizeof on) && !listed,
        "a reserved slot is seen by no query");
  check(darwin::is_read_only_host_path((place + "/new").c_str()), "a reserved slot's place is read-only");
  check(!trap::publish_volume(fsid + 1) && trap::publish_volume(fsid) && trap::is_volume("/Volumes/Pending") &&
            trap::volume_of_image(7, 77, on, sizeof on),
        "once published, it is mounted");
  trap::remove_volume("/Volumes/Pending");
  check(!darwin::is_read_only_host_path((place + "/new").c_str()), "a cancelled slot's place is writable again");
}

// A child that reserves a slot at on (as an attach does) and exits: its pid, not reaped.
static pid_t reserve_and_exit(const char* on, uint64_t ino) {
  pid_t child = fork();
  if (child == 0) {
    int r = trap::add_volume(on, "idroid-dmg:O", "O", 0x1, "/Users/u/O.dmg", 7, ino, 1 << 20, 0, true);
    _exit(r >= 0 ? 0 : 1);
  }
  return child;
}

static bool reaped_ok(pid_t child) {
  int status = 0;
  return waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

// /proc/PID/stat's state: a zombie's is Z.
static char proc_state(pid_t pid) {
  std::string stat = read_file("/proc/" + std::to_string(pid) + "/stat");
  size_t paren = stat.rfind(')');
  return paren != std::string::npos && paren + 2 < stat.size() ? stat[paren + 2] : 0;
}

// How many slots add_volume gives before the table is full; all given back.
static int free_slots() {
  std::vector<std::string> fillers;
  for (int i = 0; i < 64; ++i) {
    std::string on_i = "/Volumes/Room" + std::to_string(i);
    if (trap::add_volume(on_i.c_str(), "idroid-dmg:R", "R", 0x1, "/Users/u/R.dmg", 9, 200 + i, 1 << 20, 0) < 0) break;
    fillers.push_back(on_i);
  }
  for (const std::string& f : fillers) trap::remove_volume(f.c_str());
  return static_cast<int>(fillers.size());
}

// A reservation left by an attach killed before publishing it protects nothing once its
// process is gone, and its slot is free again: found so by a read-only check, or by the next
// add_volume on its own. A zombie (exited, not reaped) is gone too.
static void test_stale_pending(const std::string& top) {
  std::string place = top + "/root/Volumes/Orphan";
  check(reaped_ok(reserve_and_exit("/Volumes/Orphan", 78)), "a killed attach reserved a slot");
  check(!darwin::is_read_only_host_path((place + "/new").c_str()), "its place is writable once its process is gone");
  check(free_slots() == 8, "and its slot is free again");

  // Nothing looks at it before an add_volume: that frees it by itself.
  check(reaped_ok(reserve_and_exit("/Volumes/Orphan", 78)), "another killed attach reserved a slot");
  check(free_slots() == 8, "add_volume frees a dead process's reservation");
  check(!darwin::is_read_only_host_path((place + "/new").c_str()), "and its place is writable");

  // Exited, not reaped yet: a zombie holds nothing.
  pid_t zombie = reserve_and_exit("/Volumes/Orphan", 78);
  for (int i = 0; i < 500 && proc_state(zombie) != 'Z'; ++i) usleep(10 * 1000);
  check(proc_state(zombie) == 'Z', "the reserving child is a zombie");
  check(!darwin::is_read_only_host_path((place + "/new").c_str()), "a zombie's reservation protects nothing");
  check(reaped_ok(zombie) && free_slots() == 8, "and its slot is free");

  check(trap::add_volume("/Volumes/Mine", "idroid-dmg:M", "M", 0x1, "/Users/u/M.dmg", 7, 79, 1 << 20, 0, true) >= 0 &&
            darwin::is_read_only_host_path((top + "/root/Volumes/Mine/x").c_str()),
        "a live process's reservation stays");
  trap::remove_volume("/Volumes/Mine");
}

// An attach at the mount point a killed attach reserved: its own reservation is the one it
// publishes (its image), or the one it cancels; the dead one is never mistaken for it.
static void test_reattach_same_place(const std::string& top) {
  std::string place = top + "/root/Volumes/Same";
  check(reaped_ok(reserve_and_exit("/Volumes/Same", 80)), "a killed attach reserved /Volumes/Same");
  int32_t fsid = trap::add_volume("/Volumes/Same", "idroid-dmg:S", "S", 0x1, "/Users/u/S.dmg", 7, 81, 1 << 20, 0, true);
  check(fsid >= 0 && trap::publish_volume(fsid), "a new attach reserves and publishes the same mount point");
  char on[256];
  std::vector<trap::AttachedVolume> vols(16);
  int n = trap::list_volumes(vols.data(), 16), same = 0;
  for (int i = 0; i < n; ++i)
    if (strcmp(vols[i].on, "/Volumes/Same") == 0) same += vols[i].fsid == fsid && strcmp(vols[i].image, "/Users/u/S.dmg") == 0 ? 1 : 100;
  check(same == 1 && trap::volume_of_image(7, 81, on, sizeof on) && !trap::volume_of_image(7, 80, on, sizeof on),
        "the volume published is the new attach's");
  trap::remove_volume("/Volumes/Same");

  check(reaped_ok(reserve_and_exit("/Volumes/Same", 80)), "a killed attach reserved it again");
  fsid = trap::add_volume("/Volumes/Same", "idroid-dmg:S", "S", 0x1, "/Users/u/S.dmg", 7, 81, 1 << 20, 0, true);
  check(fsid >= 0 && darwin::is_read_only_host_path((place + "/x").c_str()), "a new attach reserves it");
  check(trap::cancel_volume(fsid) && !trap::cancel_volume(fsid), "its rollback cancels its own reservation, once");
  check(!darwin::is_read_only_host_path((place + "/x").c_str()) && !trap::volumes_attached() && free_slots() == 8,
        "and nothing is left reserved");
}

// An attach killed after moving its folder into place (before publishing it) left a volume:
// it is mounted, read-only, and ejects, never a writable folder the next boot deletes. A
// folder at the place that is not its (another token) does not count.
static void test_killed_after_placing(const std::string& top) {
  std::string volumes = top + "/root/Volumes", place = volumes + "/Placed";
  const char* token = "0123456789abcdef0123456789abcdef";
  pid_t child = fork();
  if (child == 0) {
    int r = trap::add_volume("/Volumes/Placed", "idroid-dmg:P", "P", 0x1, "/Users/u/Placed.dmg", 7, 90, 1 << 20, 0,
                             true, token);
    make_tree(place);
    lsetxattr(place.c_str(), "user.idroid.volume", token, strlen(token), 0);
    _exit(r >= 0 ? 0 : 1);
  }
  int status = 0;
  waitpid(child, &status, 0);
  check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "an attach placed its folder and was killed");
  check(darwin::is_read_only_host_path((place + "/new").c_str()), "its folder stays read-only");
  char on[256];
  check(trap::is_volume("/Volumes/Placed") && trap::volume_of_image(7, 90, on, sizeof on),
        "and is mounted as the volume it is");
  check(diskimage::detach("/Volumes/Placed", true) == 0 && !exists(place) && !trap::is_volume("/Volumes/Placed"),
        "and ejects");

  // Through a query first (hdiutil info), not a read-only check.
  child = fork();
  if (child == 0) {
    int r = trap::add_volume("/Volumes/Placed", "idroid-dmg:P", "P", 0x1, "/Users/u/Placed.dmg", 7, 91, 1 << 20, 0,
                             true, token);
    make_tree(place);
    lsetxattr(place.c_str(), "user.idroid.volume", token, strlen(token), 0);
    _exit(r >= 0 ? 0 : 1);
  }
  waitpid(child, &status, 0);
  std::vector<trap::AttachedVolume> vols(16);
  int n = trap::list_volumes(vols.data(), 16), seen = 0;
  for (int i = 0; i < n; ++i) seen += strcmp(vols[i].on, "/Volumes/Placed") == 0;
  check(seen == 1, "a query lists it too");
  check(diskimage::detach("/Volumes/Placed", true) == 0 && !exists(place), "and it ejects");

  // Killed before placing: a folder there with another token is someone else's, writable.
  child = fork();
  if (child == 0) {
    int r = trap::add_volume("/Volumes/Placed", "idroid-dmg:P", "P", 0x1, "/Users/u/Placed.dmg", 7, 92, 1 << 20, 0,
                             true, token);
    _exit(r >= 0 ? 0 : 1);
  }
  waitpid(child, &status, 0);
  mkdir(place.c_str(), 0755);
  lsetxattr(place.c_str(), "user.idroid.volume", "ffffffffffffffffffffffffffffffff", 32, 0);
  check(!darwin::is_read_only_host_path((place + "/new").c_str()) && !trap::is_volume("/Volumes/Placed") &&
            free_slots() == 8,
        "a reservation killed before placing is freed, whatever folder is there");
  rmdir(place.c_str());
}

// An attach killed after placing its folder: the first thing to look may be a filesystem
// query (statfs, getfsstat: the mount list), which finds the volume, not the root's identity.
// And one whose folder's mark cannot be read (here: /Volumes unreadable to a non-root caller,
// EACCES) stays reserved and read-only until a later check can read it.
static void test_settle_by_mount_list_and_unreadable_mark(const std::string& top) {
  std::string volumes = top + "/root/Volumes", place = volumes + "/Late";
  const char* token = "fedcba9876543210fedcba9876543210";
  auto killed_after_placing = [&](uint64_t ino) {
    pid_t child = fork();
    if (child == 0) {
      int r = trap::add_volume("/Volumes/Late", "idroid-dmg:L", "L", 0x1, "/Users/u/Late.dmg", 7, ino, 1 << 20, 0,
                               true, token);
      make_tree(place);
      lsetxattr(place.c_str(), "user.idroid.volume", token, strlen(token), 0);
      _exit(r >= 0 ? 0 : 1);
    }
    int status = 0;
    waitpid(child, &status, 0);
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
  };
  int32_t root_dev = trap::volume_dev((top + "/root/Users").c_str());
  check(killed_after_placing(95), "an attach placed /Volumes/Late and was killed");
  int32_t dev = trap::volume_dev((place + "/readme").c_str());
  check(dev >= 0x1000010 && dev != root_dev, "the mount list, asked first, has it as its own volume");
  check(trap::is_volume("/Volumes/Late") && diskimage::detach("/Volumes/Late", true) == 0 && !exists(place),
        "and it ejects");

  if (geteuid() == 0) {
    printf("skip: the unreadable mark needs a non-root caller\n");
    return;
  }
  check(killed_after_placing(96), "another attach placed /Volumes/Late and was killed");
  chmod(volumes.c_str(), 0);
  bool ro = darwin::is_read_only_host_path((place + "/new").c_str());
  bool unseen = !trap::is_volume("/Volumes/Late");
  chmod(volumes.c_str(), 0755);
  check(ro && unseen, "its mark unreadable, it stays reserved: read-only, not yet mounted");
  check(trap::is_volume("/Volumes/Late") && darwin::is_read_only_host_path((place + "/new").c_str()),
        "once the mark can be read, it is mounted");
  check(diskimage::detach("/Volumes/Late", true) == 0 && !exists(place) && free_slots() == 8, "and it ejects");
}

// A guest call that passed its read-only check and is about to make a file in an empty mount
// point, while an attach goes for that mount point: the file is made before the attach can
// reserve it (VolumePlaces), so the volume does not move in, and the file survives the
// attach, an eject and a boot.
static void test_create_during_attach(const std::string& top) {
  std::string root = top + "/root", volumes = root + "/Volumes", mp = volumes + "/Race";
  static std::string fwprep;
  fwprep = fake_fwprep(top);
  diskimage::g_fwprep = fwprep.c_str();
  mkdir((root + "/Users").c_str(), 0755);
  mkdir((root + "/Users/u").c_str(), 0755);
  put_file(root + "/Users/u/Race.dmg", 4096);
  mkdir(mp.c_str(), 0755);
  std::string file = mp + "/user-file";
  std::atomic<int> stage{0};
  bool ro = true;
  std::thread guest([&] {
    trap::VolumePlaces places(file.c_str());
    ro = darwin::is_read_only_host_path(file.c_str());
    stage = 1;
    usleep(300 * 1000);  // the attach starts meanwhile
    if (!ro) put_file(file, 10);
  });
  while (stage.load() == 0) usleep(1000);
  char on[1024] = "", msg[1024] = "";
  int e = diskimage::attach("/Users/u/Race.dmg", "/Volumes/Race", true, on, sizeof on, msg, sizeof msg);
  guest.join();
  check(!ro, "the guest call's check passed before the attach");
  check(exists(file) && !exists(mp + "/App.app"), "the volume did not move into the mount point the file is in");
  check(e != 0 || strcmp(on, "/Volumes/Race") != 0, "the attach did not take that mount point");
  if (e == 0) diskimage::detach(on, true);
  diskimage::boot();
  check(exists(file) && read_file(file).size() == 10, "the file survives the attach, an eject and a boot");
  unlink(file.c_str());
  rmdir(mp.c_str());

  // After the reservation, the same call is refused: a guest that checks while an attach
  // holds the places waits, then sees the reservation or the volume.
  mkdir(mp.c_str(), 0755);
  e = diskimage::attach("/Users/u/Race.dmg", "/Volumes/Race", true, on, sizeof on, msg, sizeof msg);
  check(e == 0 && strcmp(on, "/Volumes/Race") == 0, "an attach with no guest call in the way takes the mount point");
  {
    trap::VolumePlaces places(file.c_str());
    check(darwin::is_read_only_host_path(file.c_str()), "and a guest call after it is refused");
  }
  check(diskimage::detach("/Volumes/Race", true) == 0 && !exists(mp), "it ejects");
  diskimage::g_fwprep = nullptr;
}

// A rename whose first path is the mount point (RENAME_SWAP makes an entry there too) holds the
// places as well: an attach waits for it.
static void test_rename_swap_holds(const std::string& top) {
  std::string root = top + "/root", mp = root + "/Volumes/Swap", outside = root + "/Users/u/Work";
  static std::string fwprep;
  fwprep = fake_fwprep(top);
  diskimage::g_fwprep = fwprep.c_str();
  put_file(root + "/Users/u/Swap.dmg", 4096);
  mkdir(mp.c_str(), 0755);
  std::atomic<bool> held{false}, attached{false};
  std::thread guest([&] {
    trap::VolumePlaces places(mp.c_str(), outside.c_str());
    held = true;
    usleep(400 * 1000);
    check(!attached.load(), "an attach waits while a rename holds the mount point as its first path");
  });
  while (!held.load()) usleep(1000);
  char on[1024] = "", msg[1024] = "";
  int e = diskimage::attach("/Users/u/Swap.dmg", "/Volumes/Swap", true, on, sizeof on, msg, sizeof msg);
  attached = true;
  guest.join();
  check(e == 0 && diskimage::detach(on, true) == 0, "then it attaches, and ejects");
  diskimage::g_fwprep = nullptr;
}

// A destructive open under /Volumes: checked with its folder pinned, then opened through that
// folder with nothing held. A volume placed at the folder in between is never written: the
// folder it replaced is gone. And an open that waits (a FIFO with no reader) holds nothing:
// an attach goes ahead meanwhile.
static void test_pinned_open(const std::string& top) {
  std::string root = top + "/root", volumes = root + "/Volumes", mp = volumes + "/Pin";
  static std::string fwprep;
  fwprep = fake_fwprep(top);
  diskimage::g_fwprep = fwprep.c_str();
  put_file(root + "/Users/u/Pin.dmg", 4096);
  mkdir(mp.c_str(), 0755);
  // Pinned descriptors go past 2000 (fileport::kPrivate), as ikernel's raised limit allows.
  struct rlimit rl;
  if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur < 4096) {
    rl.rlim_cur = rl.rlim_max == RLIM_INFINITY || rl.rlim_max >= 4096 ? 4096 : rl.rlim_max;
    setrlimit(RLIMIT_NOFILE, &rl);
  }
  char name[1024] = "", name2[1024] = "", on[1024] = "", msg[1024] = "";
  int err = 0, err2 = 0;
  int dir = trap::pin_volume_path((mp + "/new-file").c_str(), name, sizeof name, &err);
  int dir2 = trap::pin_volume_path((mp + "/App.app").c_str(), name2, sizeof name2, &err2);
  check(dir >= 2000 && dir2 >= 2000, "a destructive open under /Volumes pins its folder, past the guest's numbers");
  if (dir < 0 || dir2 < 0) {  // nothing below uses a name that was not made
    printf("pinning failed (errno %d, %d): the descriptor limit is below 2000?\n", err, err2);
    if (dir >= 0) close(dir);
    if (dir2 >= 0) close(dir2);
    diskimage::g_fwprep = nullptr;
    return;
  }
  char other[1024];
  check(trap::pin_volume_path((root + "/Users/u/x").c_str(), other, sizeof other, &err) == -1,
        "a path outside /Volumes pins nothing");
  // The attach places its volume at the folder after the check.
  int e = diskimage::attach("/Users/u/Pin.dmg", "/Volumes/Pin", true, on, sizeof on, msg, sizeof msg);
  check(e == 0 && strcmp(on, "/Volumes/Pin") == 0, "an attach places a volume at the pinned folder");
  errno = 0;
  int fd = open(name, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
  check(fd < 0 && errno == ENOENT && !exists(mp + "/new-file"), "a create through the pinned folder makes nothing in it");
  errno = 0;
  fd = open(name2, O_RDONLY | O_TRUNC | O_CLOEXEC);
  check(fd < 0 && errno == ENOENT && exists(mp + "/App.app/file"), "a truncate with no O_CREAT reaches nothing in it");
  close(dir);
  close(dir2);
  check(trap::pin_volume_path((mp + "/App.app/file").c_str(), name, sizeof name, &err) == -2 && err == EROFS,
        "in a volume, the check refuses it");
  check(diskimage::detach("/Volumes/Pin", true) == 0, "the volume ejects");

  // A FIFO open that waits for a reader holds nothing.
  std::string fifo_dir = volumes + "/Fifo", fifo = fifo_dir + "/p";
  mkdir(fifo_dir.c_str(), 0755);
  mkfifo(fifo.c_str(), 0644);
  std::atomic<bool> opened{false}, pinned{false}, done{false};
  std::thread writer([&] {
    char n[1024] = "";
    int er = 0;
    int d = trap::pin_volume_path(fifo.c_str(), n, sizeof n, &er);
    pinned = d >= 0;
    int w = d >= 0 ? open(n, O_WRONLY | O_CLOEXEC) : -1;  // waits for the reader
    opened = w >= 0;
    if (w >= 0) close(w);
    if (d >= 0) close(d);
    done = true;
  });
  usleep(200 * 1000);
  mkdir(mp.c_str(), 0755);
  e = diskimage::attach("/Users/u/Pin.dmg", "/Volumes/Pin", true, on, sizeof on, msg, sizeof msg);
  check(e == 0 && !opened.load(), "an attach goes ahead while a FIFO open under /Volumes waits");
  // The reader never waits for a writer (O_NONBLOCK): a writer that failed fails the test, no hang.
  int r = open(fifo.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
  for (int i = 0; i < 500 && !done.load(); ++i) usleep(10 * 1000);
  check(done.load() && pinned.load() && opened.load(), "and the FIFO opens once it has a reader");
  if (!done.load()) fatal("timed out waiting for FIFO writer");
  writer.join();
  if (r >= 0) close(r);
  check(diskimage::detach("/Volumes/Pin", true) == 0, "the volume ejects");
  unlink(fifo.c_str());
  rmdir(fifo_dir.c_str());
  diskimage::g_fwprep = nullptr;
}

// A live attach's reservation stays when its process cannot be told about: here a checker
// that has no descriptor left to read /proc with.
static void test_indeterminate_owner(const std::string& top) {
  std::string place = top + "/root/Volumes/Live";
  int go[2];
  if (pipe(go) != 0) fatal("pipe");
  pid_t owner = fork();
  if (owner == 0) {
    close(go[1]);
    int r = trap::add_volume("/Volumes/Live", "idroid-dmg:L", "L", 0x1, "/Users/u/L.dmg", 7, 82, 1 << 20, 0, true);
    char c;
    if (read(go[0], &c, 1) < 0) {}  // until the parent is done
    _exit(r >= 0 ? 0 : 1);
  }
  close(go[0]);
  for (int i = 0; i < 500 && !darwin::is_read_only_host_path((place + "/x").c_str()); ++i) usleep(10 * 1000);
  pid_t checker = fork();
  if (checker == 0) {
    // Every descriptor taken: /proc cannot be opened (EMFILE).
    std::vector<int> fds;
    for (int fd; (fd = dup(0)) >= 0;) fds.push_back(fd);
    errno = 0;
    bool ro = darwin::is_read_only_host_path((place + "/x").c_str());
    bool kept = errno == 0;
    for (int fd : fds) close(fd);
    _exit(ro && kept && !fds.empty() ? 0 : 1);
  }
  check(reaped_ok(checker), "a live attach's reservation stays read-only when /proc cannot be read");
  check(darwin::is_read_only_host_path((place + "/x").c_str()), "and it was not freed");
  if (write(go[1], "x", 1) < 0) {}
  close(go[1]);
  check(reaped_ok(owner) && !darwin::is_read_only_host_path((place + "/x").c_str()), "once its process ends it is freed");
}

// A directory kept open in a volume follows its folder when an eject moves it away: nothing
// can be written through it while the folder waits to be deleted, nor once it is gone. What an
// eject or attach killed in the middle leaves is read-only, with no volume attached, until a
// boot removes it.
static void test_eject_open_directory(const std::string& top) {
  std::string volumes = top + "/root/Volumes", vol = volumes + "/Held";
  make_tree(vol);
  mkdir((vol + "/sub").c_str(), 0755);
  if (trap::add_volume("/Volumes/Held", "idroid-dmg:H", "H", 0x1, "/Users/u/H.dmg", 1, 9, 1 << 20, 0) < 0)
    fatal("add_volume Held");
  int dir = open((vol + "/sub").c_str(), O_RDONLY | O_DIRECTORY);
  if (dir < 0) fatal("open sub");
  // An eject killed after moving the folder, before the mount table was told (as detach does
  // it, in a child: its hidden folder never counted gone).
  pid_t child = fork();
  if (child == 0) {
    std::string gone = volumes + "/.idroid-detach-" + std::to_string(getpid()) + "-0";
    trap::hidden_folder_made();
    _exit(rename(vol.c_str(), gone.c_str()) == 0 ? 0 : 1);
  }
  check(reaped_ok(child), "an eject is killed after moving the folder away");
  check(darwin::is_read_only_fd(dir), "a directory kept open in it is read-only");
  check(darwin::is_read_only_host_path((vol + "/new").c_str()), "its mount point is still mounted, read-only");
  check(diskimage::detach("/Volumes/Held", true) == 0 && !trap::is_volume("/Volumes/Held"),
        "an eject of the volume whose folder is gone completes");
  check(!trap::volumes_attached() && !darwin::is_read_only_host_path((vol + "/new").c_str()),
        "its mount point is free");
  check(darwin::is_read_only_fd(dir), "the directory kept open is still read-only, with no volume attached");
  check(darwin::is_read_only_host_path((volumes + "/.idroid-detach-1-0/x").c_str()) &&
            darwin::is_read_only_host_path((volumes + "/.idroid-detach-1-0").c_str()) &&
            darwin::is_read_only_host_path((volumes + "/.idroid-attach-1/x").c_str()) &&
            !darwin::is_read_only_host_path((volumes + "/Plain/x").c_str()) &&
            !darwin::is_read_only_host_path((volumes + "/.other/x").c_str()),
        "hidden folders of attaches and ejects are read-only, other folders are not");
  close(dir);
  diskimage::boot();
  check(count_prefixed(volumes, ".idroid-detach-") == 0, "a boot removes the killed eject's folder");

  // A whole eject: the folder moves away (the next name taken when one is, by an earlier
  // process of this pid) and is deleted.
  make_tree(vol);
  if (trap::add_volume("/Volumes/Held", "idroid-dmg:H", "H", 0x1, "/Users/u/H.dmg", 1, 9, 1 << 20, 0) < 0)
    fatal("add_volume Held again");
  std::vector<std::string> blockers;
  for (int i = 0; i < 1000; ++i) {
    if (i % 4 == 0) continue;
    std::string b = volumes + "/.idroid-detach-" + std::to_string(getpid()) + "-" + std::to_string(i);
    mkdir(b.c_str(), 0755);
    put_file(b + "/x", 1);
    blockers.push_back(b);
  }
  check(diskimage::detach("/Volumes/Held", true) == 0 && !exists(vol) && !trap::is_volume("/Volumes/Held"),
        "an eject whose hidden folder's name is taken takes the next");
  bool kept = true;
  for (const std::string& b : blockers) {
    kept &= exists(b + "/x");
    unlink((b + "/x").c_str());
    rmdir(b.c_str());
  }
  check(kept && count_prefixed(volumes, ".idroid-detach-") == 0, "the folders in the way are untouched, and its own gone");
  check(!trap::volumes_attached(), "and no slot is left");
}

// An eject whose folder cannot move away (its hidden folder's places all taken) leaves it
// mounted and read-only with its files: nothing is unprotected while it stays.
static void test_eject_cannot_move(const std::string& top) {
  std::string volumes = top + "/root/Volumes", vol = volumes + "/Stuck";
  make_tree(vol);
  if (trap::add_volume("/Volumes/Stuck", "idroid-dmg:S", "S", 0x1, "/Users/u/S.dmg", 1, 8, 1 << 20, 0) < 0)
    fatal("add_volume Stuck");
  std::vector<std::string> blockers;
  for (int i = 0; i < 1000; ++i) {
    std::string b = volumes + "/.idroid-detach-" + std::to_string(getpid()) + "-" + std::to_string(i);
    mkdir(b.c_str(), 0755);
    put_file(b + "/x", 1);
    blockers.push_back(b);
  }
  int e = diskimage::detach("/Volumes/Stuck", true);
  check(e == 5 && trap::is_volume("/Volumes/Stuck") && exists(vol + "/readme"),
        "an eject that cannot move the folder away leaves the volume mounted");
  check(darwin::is_read_only_host_path((vol + "/readme").c_str()), "and still read-only");
  for (const std::string& b : blockers) {
    unlink((b + "/x").c_str());
    rmdir(b.c_str());
  }
  check(diskimage::detach("/Volumes/Stuck", true) == 0 && !exists(vol), "then it ejects");
}

static void test_attach_mount_point(const std::string& top) {
  std::string root = top + "/root", volumes = root + "/Volumes", mp = volumes + "/MP";
  static std::string fwprep;
  fwprep = fake_fwprep(top);
  diskimage::g_fwprep = fwprep.c_str();
  mkdir((root + "/Users").c_str(), 0755);
  mkdir((root + "/Users/u").c_str(), 0755);
  put_file(root + "/Users/u/Fake.dmg", 4096);
  mkdir(mp.c_str(), 0700);
  ino_t was = inode(mp);
  char on[1024], msg[1024];

  // The list cannot be written.
  std::string blocker = top + "/attached-volumes.new";
  mkdir(blocker.c_str(), 0755);
  put_file(blocker + "/x", 1);
  int e = diskimage::attach("/Users/u/Fake.dmg", "/Volumes/MP", true, on, sizeof on, msg, sizeof msg);
  check(e != 0 && !trap::is_volume("/Volumes/MP"), "an attach whose volume cannot be listed fails");
  check(inode(mp) == was && !exists(mp + "/App.app"), "the empty mount point it was given is as it was");
  check(count_prefixed(volumes, ".idroid-attach-") == 0, "and its unpacked volume is gone");
  unlink((blocker + "/x").c_str());
  rmdir(blocker.c_str());

  // The mount table is full.
  std::vector<std::string> fillers;
  for (int i = 0; i < 64; ++i) {
    std::string on_i = "/Volumes/Filler" + std::to_string(i);
    if (trap::add_volume(on_i.c_str(), "idroid-dmg:F", "F", 0x1, "/Users/u/F.dmg", 9, 100 + i, 1 << 20, 0) < 0) break;
    fillers.push_back(on_i);
  }
  e = diskimage::attach("/Users/u/Fake.dmg", "/Volumes/MP", true, on, sizeof on, msg, sizeof msg);
  check(e != 0 && !trap::is_volume("/Volumes/MP"), "an attach with the mount table full fails");
  check(inode(mp) == was && !exists(mp + "/App.app"), "the empty mount point is put back as it was");
  check(read_file(top + "/attached-volumes").find(mp) == std::string::npos, "and it is not listed");
  for (const std::string& f : fillers) trap::remove_volume(f.c_str());

  // A mount point that is not empty (a file written into it): not taken, and the file is kept,
  // by the attach and by a boot after it (nothing of it is in a folder a boot removes).
  put_file(mp + "/user-file", 10);
  e = diskimage::attach("/Users/u/Fake.dmg", "/Volumes/MP", true, on, sizeof on, msg, sizeof msg);
  check(e != 0 && !trap::is_volume("/Volumes/MP"), "an attach at a mount point with a file in it fails");
  diskimage::boot();
  check(inode(mp) == was && exists(mp + "/user-file") && !exists(mp + "/App.app"),
        "the file in the mount point survives the attach and a boot");
  unlink((mp + "/user-file").c_str());

  // It succeeds: the volume in the mount point's place, marked with the token it is listed with.
  e = diskimage::attach("/Users/u/Fake.dmg", "/Volumes/MP", true, on, sizeof on, msg, sizeof msg);
  check(e == 0 && strcmp(on, "/Volumes/MP") == 0 && trap::is_volume("/Volumes/MP"), "an attach at an empty mount point");
  check(exists(mp + "/App.app/file") && count_prefixed(volumes, ".idroid-attach-") == 0, "the volume is in its place");
  char token[64] = "";
  ssize_t n = getxattr(mp.c_str(), "user.idroid.volume", token, sizeof token - 1);
  if (n > 0) token[n] = 0;
  check(n == 32 && read_file(top + "/attached-volumes").find(std::string(token) + " " + mp + "\n") != std::string::npos,
        "it is marked and listed with the same token");
  check(diskimage::detach("/Volumes/MP", true) == 0 && !exists(mp), "and ejects");
  // The suspended spawn path may select /bin/sh but must leave the mount table
  // alone until the second phase runs after resume.
  bool was_mac = darwin::g_macos_ssv;
  darwin::g_macos_ssv = true;
  const char* attach[] = {"hdiutil", "attach", "-mountpoint", "/Volumes/MP", "/Users/u/Fake.dmg", nullptr};
  const char* eject[] = {"hdiutil", "detach", "/Volumes/MP", nullptr};
  auto suspended = [](const char* const* args, bool mounted) {
    diskimage::ExecRequest request;
    if (!diskimage::plan_exec("/usr/bin/hdiutil", args, request)) fatal("plan hdiutil");
    check(trap::is_volume("/Volumes/MP") == mounted, "suspended hdiutil leaves the mount table alone");
    char** reply = diskimage::run_exec(request);
    check(!strcmp(reply[6], "0") && trap::is_volume("/Volumes/MP") != mounted, "hdiutil acts after resume");
    for (int i = 0; reply[i]; ++i) free(reply[i]);
    free(reply);
  };
  suspended(attach, false);
  suspended(eject, true);
  darwin::g_macos_ssv = was_mac;
  diskimage::g_fwprep = nullptr;
}

static void test_eject_and_boot(const std::string& top) {
  std::string root = top + "/root", volumes = root + "/Volumes";
  mkdir(root.c_str(), 0755);
  mkdir(volumes.c_str(), 0755);
  path::set_root(root.c_str());
  trap::init_ino_cache();

  // An eject: the volume's files go, and nothing of them is left anywhere.
  make_tree(volumes + "/Vol");
  // Quarantine calls 81 and 83 set the same attribute by path and descriptor (macOS 26B131).
  // Seed it before the attach, then try to change it through both interfaces.
  const bool was_mac = darwin::g_macos_ssv;
  darwin::g_macos_ssv = true;
  char file[1024] = "/Volumes/Vol/readme";
  char wire[] = "q/0081;00000000;;";
  uint64_t args[] = {reinterpret_cast<uint64_t>(file), sizeof wire, reinterpret_cast<uint64_t>(wire)};
  auto quarantine = [&](uint32_t call) { return trap::quarantine_file(call, reinterpret_cast<uint64_t>(args)).err; };
  check(!quarantine(81), "set quarantine metadata before attaching the volume");
  check(trap::add_volume("/Volumes/Vol", "idroid-dmg:Vol", "Vol", 0x1, "/Users/u/Vol.dmg", 1, 2, 1 << 20, 0) >= 0,
        "a volume is attached");
  check(trap::is_volume("/Volumes/Vol"), "the volume is in the mount table");
  wire[5] = '2';
  check(quarantine(81) == darwin::EROFS_, "quarantine path writes respect a read-only volume");
  int fd = open((root + file).c_str(), O_RDONLY);
  if (fd < 0) fatal("open %s: %s", file, strerror(errno));
  args[0] = fd;
  check(quarantine(83) == darwin::EROFS_, "quarantine descriptor writes respect a read-only volume");
  uint64_t size = sizeof wire;
  args[1] = reinterpret_cast<uint64_t>(&size);
  check(!quarantine(82) && size == sizeof wire && !strcmp(wire, "q/0081;00000000;;"),
        "the original quarantine metadata remains readable");
  close(fd);
  darwin::g_macos_ssv = was_mac;
  check(diskimage::detach("/Volumes/Vol", true) == 0, "the volume is ejected");
  check(!trap::is_volume("/Volumes/Vol"), "the volume is out of the mount table");
  check(!exists(volumes + "/Vol"), "the volume's files are gone");
  check(count_prefixed(volumes, ".idroid-detach-") == 0, "no eject folder is left in /Volumes");
  check(count_prefixed(top, ".detached") == 0, "nothing is left beside the root");

  // What a guest powered off in the middle left: an eject's folder (after its rename, before
  // its deletion ended), an attach's staging folder, and a volume still attached (its list).
  make_tree(volumes + "/.idroid-detach-4242-0");
  make_tree(volumes + "/.idroid-attach-4243");
  make_tree(volumes + "/Old");
  mark(volumes + "/Old", "t0ld");
  make_tree(volumes + "/Kept");
  make_tree(volumes + "/Remade");  // listed, but a folder made there since: no token
  make_tree(volumes + "/Other");   // listed with another token
  mark(volumes + "/Other", "t0ther");
  FILE* list = fopen((top + "/attached-volumes").c_str(), "w");
  if (!list) fatal("attached-volumes: %s", strerror(errno));
  fprintf(list, "t0ld %s/Volumes/Old\nt1 %s/Volumes/Remade\nt2 %s/Volumes/Other\n", root.c_str(), root.c_str(),
          root.c_str());
  fclose(list);
  diskimage::boot();
  check(exists(volumes + "/Remade/readme"), "boot leaves a listed place's folder without the token");
  check(exists(volumes + "/Other/readme"), "boot leaves a listed place's folder with another token");
  check(!exists(volumes + "/.idroid-detach-4242-0"), "boot removes an eject that was cut short");
  check(!exists(volumes + "/.idroid-attach-4243"), "boot removes an attach that was cut short");
  check(!exists(volumes + "/Old"), "boot removes a volume left attached");
  check(exists(volumes + "/Kept/readme"), "boot leaves other folders of /Volumes alone");

  // An eject cut short with no volume ever listed (the first one): still removed.
  make_tree(volumes + "/.idroid-detach-4244-3");
  diskimage::boot();
  check(!exists(volumes + "/.idroid-detach-4244-3"), "boot removes an eject cut short with no list");
}

// Two Mac apps with the same guest UID. Only the first owns the download.
static void test_quarantine_container(const std::string& top) {
  const std::string root = top + "/root";
  path::set_root(root.c_str());
  std::string dir = root;
  for (const char* part : {"/Users", "/u", "/Library", "/Containers", "/app.one", "/Data"}) {
    dir += part;
    if (mkdir(dir.c_str(), 0755) && errno != EEXIST) fatal("mkdir %s: %s", dir.c_str(), strerror(errno));
  }
  put_file(dir + "/download", 1);
  sandbox::init();
  const bool was_mac = darwin::g_macos_ssv;
  darwin::g_macos_ssv = true;
  const auto uid = proc::cred().euid;
  proc::cred().euid = 501;
  if (!proc::set_container(0, "/Users/u/Library/Containers/app.one/Data")) fatal("set first container");

  char file[1024] = "/Users/u/Library/Containers/app.one/Data/download";
  char wire[] = "q/0081;00000000;;";
  auto write_record = [&] {
    uint64_t args[] = {reinterpret_cast<uint64_t>(file), sizeof wire, reinterpret_cast<uint64_t>(wire)};
    return trap::quarantine_file(81, reinterpret_cast<uint64_t>(args)).err;
  };
  auto read_record = [&] {
    uint64_t size = sizeof wire;
    char data[sizeof wire] = {};
    uint64_t args[] = {reinterpret_cast<uint64_t>(file), reinterpret_cast<uint64_t>(&size),
                       reinterpret_cast<uint64_t>(data)};
    int e = trap::quarantine_file(80, reinterpret_cast<uint64_t>(args)).err;
    if (!e) check(size == sizeof data && !memcmp(data, "q/0081;00000000;;", sizeof data),
                  "quarantine read returns the original download record");
    return e;
  };
  check(!write_record() && !read_record(), "quarantine read and write in the app's own container");
  char token[sandbox::kMaxTokenLen] = {};
  check(!sandbox::issue_extension("com.apple.app-sandbox.read", 0, file, 0, proc::self_pid(), token, sizeof token),
        "issue a read-only extension for the download");
  if (!proc::set_container(0, "/Users/u/Library/Containers/app.two/Data")) fatal("set second container");
  wire[5] = '2';
  check(read_record() == darwin::EPERM_, "deny quarantine read in a sibling container");
  check(write_record() == darwin::EPERM_, "deny quarantine write in a sibling container");
  int64_t handle = -1;
  check(!sandbox::consume_extension(token, strlen(token), &handle) && !read_record(),
        "a read-only extension permits quarantine reads");
  check(write_record() == darwin::EPERM_, "a read-only extension does not permit quarantine writes");
  check(!sandbox::release_extension(handle) && read_record() == darwin::EPERM_,
        "releasing the extension revokes quarantine reads");
  proc::set_container(0, nullptr);
  proc::cred().euid = uid;
  darwin::g_macos_ssv = was_mac;
}

int main() {
  shm::init();
  proc::init_first(getpid());  // the guest's process table: in_use looks at it
  test_mount_source();

  const char* dir = getenv("TMPDIR");
  if (!dir || !*dir) dir = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  char top[512];
  snprintf(top, sizeof top, "%s/diskimagetest-XXXXXX", dir);
  if (!mkdtemp(top)) fatal("mkdtemp %s: %s", top, strerror(errno));
  test_eject_and_boot(top);
  test_reuse_during_eject(top);
  test_eject_waits_for_lock(top);
  test_list_write_fails(top);
  test_busy_after_lock(top);
  test_attach_mount_point(top);
  test_pending_slot(top);
  test_eject_cannot_move(top);
  test_stale_pending(top);
  test_reattach_same_place(top);
  test_killed_after_placing(top);
  test_settle_by_mount_list_and_unreadable_mark(top);
  test_create_during_attach(top);
  test_rename_swap_holds(top);
  test_pinned_open(top);
  test_indeterminate_owner(top);
  test_eject_open_directory(top);
  test_quarantine_container(top);
  std::string rm = std::string("rm -rf '") + top + "'";
  if (system(rm.c_str()) != 0) {}

  if (failures) {
    fprintf(stderr, "%d failed\n", failures);
    return 1;
  }
  printf("diskimagetest: all passed\n");
  return 0;
}
