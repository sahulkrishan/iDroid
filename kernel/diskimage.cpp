// SPDX-License-Identifier: GPL-3.0-or-later

#include "diskimage.h"

#include <dirent.h>
#include <fcntl.h>
#include <ftw.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include "darwin.h"
#include "log.h"
#include "path.h"
#include "proc.h"
#include "trap.h"

namespace idroid { extern char g_exe_path[1024]; }

namespace idroid::diskimage {
namespace {

namespace d = idroid::darwin;

// MNT_RDONLY, NOSUID, NODEV, LOCAL, DOVOLFS, IGNORE_OWNERSHIP: as a disk image's volume is
// mounted (owners ignored: its files are the user's). MNT_DONTBROWSE for -nobrowse.
constexpr uint32_t kVolumeFlags = 0x1 | 0x8 | 0x10 | 0x1000 | 0x8000 | 0x200000;
constexpr uint32_t kDontBrowse = 0x100000;
constexpr int kMaxListed = 16;  // hdiutil info's and detach's look at the volumes attached

bool make_token(char* out, size_t cap) {
  unsigned char raw[kTokenBytes];
  if (cap < 2 * kTokenBytes + 1 || getrandom(raw, sizeof raw, 0) != static_cast<ssize_t>(sizeof raw)) return false;
  for (size_t i = 0; i < kTokenBytes; ++i) snprintf(out + 2 * i, 3, "%02x", raw[i]);
  return true;
}

// The list of attached volumes' host paths, one a line, for the next boot to remove
// (attached-volumes beside the root), and suffix's files beside it. On the heap: this runs on
// the signal stack.
std::string list_path(const char* suffix) { return std::string(path::root()) + "/../attached-volumes" + suffix; }

// The list's lock (flock of attached-volumes.lock: every process's attaches and ejects), held
// while a volume enters or leaves the mount table and its folder comes to or leaves its mount
// point, and the list is changed to match: an eject never takes out the record of, or moves
// away, a volume attached at the same place meanwhile. -1: it cannot be had.
int lock_list() {
  int fd = open(list_path(".lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (fd < 0) return -1;
  int r;
  while ((r = flock(fd, LOCK_EX)) != 0 && errno == EINTR) {}
  if (r != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

void unlock_list(int fd) {
  if (fd >= 0) close(fd);
}

// Adds `host` with its attachment's token to the list (its lock held), or with remove takes
// it out: true when done. A line is "TOKEN PATH". The list is replaced whole (a new one
// renamed over it), so it is never seen half written, and on a failure the one before stays.
bool update_list(int lock, const char* token, const char* host, bool remove) {
  if (lock < 0) return false;
  std::string lf = list_path(""), tmp = list_path(".new"), all, out;
  int fd = open(lf.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd >= 0) {
    std::string buf(4096, '\0');
    for (;;) {
      ssize_t n = read(fd, buf.data(), buf.size());
      if (n > 0) {
        all.append(buf.data(), static_cast<size_t>(n));
      } else if (n == 0) {
        break;
      } else if (errno != EINTR) {
        close(fd);
        return false;
      }
    }
    close(fd);
  } else if (errno != ENOENT) {
    return false;
  }
  size_t pos = 0;
  while (pos < all.size()) {
    size_t nl = all.find('\n', pos);
    if (nl == std::string::npos) nl = all.size();
    std::string_view line(all.data() + pos, nl - pos);
    size_t sp = line.find(' ');
    if (sp != std::string_view::npos && line.substr(sp + 1) != host) out.append(line).push_back('\n');
    pos = nl + 1;
  }
  if (!remove) out.append(token).append(" ").append(host).push_back('\n');
  fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  if (fd < 0) return false;
  size_t done = 0;
  while (done < out.size()) {
    ssize_t n = write(fd, out.data() + done, out.size() - done);
    if (n > 0) done += static_cast<size_t>(n);
    else if (n < 0 && errno == EINTR) continue;
    else break;
  }
  bool ok = done == out.size() && fsync(fd) == 0;
  if (close(fd) != 0) ok = false;
  if (!ok || rename(tmp.c_str(), lf.c_str()) != 0) {
    unlink(tmp.c_str());
    return false;
  }
  return true;
}

int remove_one(const char* p, const struct stat*, int type, struct FTW*) {
  if (type == FTW_DP) rmdir(p);
  else unlink(p);
  return 0;
}

void remove_tree(const char* host) { nftw(host, remove_one, 32, FTW_DEPTH | FTW_PHYS); }

// An attach's or eject's hidden folder of /Volumes (host), counted while it may be there
// (trap::hidden_folder_made): until it is gone at the end, or for good if it could not all be
// removed (a boot removes it) or this process is killed first.
struct HiddenFolder {
  const char* host;
  explicit HiddenFolder(const char* h) : host(h) { trap::hidden_folder_made(); }
  ~HiddenFolder() {
    struct stat st;
    if (lstat(host, &st) != 0 && errno == ENOENT) trap::hidden_folder_gone();
  }
};

// What is at a volume's place: 0 nothing, 1 an empty folder (a mount point made for it), -1
// anything else (not to be taken).
int place_kind(const char* host) {
  struct stat st;
  if (lstat(host, &st) != 0) return errno == ENOENT ? 0 : -1;
  if (!S_ISDIR(st.st_mode)) return -1;
  DIR* dir = opendir(host);
  if (!dir) return -1;
  int kind = 1;
  while (dirent* e = readdir(dir))
    if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0) kind = -1;
  closedir(dir);
  return kind;
}

// fwprep beside ikernel: the app's libfwprep.so (its native libraries are ikernel's
// directory), or a host build's fwprep.
bool fwprep_path(char* out, size_t cap) {
  if (g_fwprep) {
    snprintf(out, cap, "%s", g_fwprep);
    return access(out, X_OK) == 0;
  }
  char exe[path::kMax];
  ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
  if (n <= 0) return false;
  exe[n] = 0;
  char* slash = strrchr(exe, '/');
  if (!slash) return false;
  *slash = 0;
  for (const char* name : {"libfwprep.so", "fwprep"}) {
    snprintf(out, cap, "%s/%s", exe, name);
    if (access(out, X_OK) == 0) return true;
  }
  return false;
}

// Runs `fwprep dmg image dest`: 0, the volume's name and its size and free space, or an errno
// and fwprep's message.
int unpack(const char* image, const char* dest, std::string* name, uint64_t* size, uint64_t* free,
           std::string* error) {
  char prog[path::kMax];
  if (!fwprep_path(prog, sizeof prog)) {
    *error = "no fwprep to read disk images with";
    return d::ENXIO_;
  }
  int pfd[2];
  if (pipe2(pfd, O_CLOEXEC) != 0) return d::err(errno);
  posix_spawn_file_actions_t fa;
  posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
  posix_spawn_file_actions_adddup2(&fa, pfd[1], 1);
  posix_spawn_file_actions_adddup2(&fa, pfd[1], 2);
  posix_spawnattr_t at;
  posix_spawnattr_init(&at);
  sigset_t none, all;
  sigemptyset(&none);
  sigfillset(&all);
  sigdelset(&all, SIGKILL);
  sigdelset(&all, SIGSTOP);
  posix_spawnattr_setsigmask(&at, &none);  // not the trap handler's blocked signals
  posix_spawnattr_setsigdefault(&at, &all);
  posix_spawnattr_setflags(&at, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);
  char* argv[] = {const_cast<char*>("fwprep"), const_cast<char*>("dmg"), const_cast<char*>(image),
                  const_cast<char*>(dest), nullptr};
  // FWPREP_PARENT: fwprep ends with this thread (parent_linux.go), so an extraction does not
  // go on after the guest is powered off or the program asking is killed.
  char parent[32];
  snprintf(parent, sizeof parent, "FWPREP_PARENT=%d", static_cast<int>(getpid()));
  char* envp[] = {const_cast<char*>("PATH=/system/bin"), parent, nullptr};
  pid_t pid = -1;
  int r = posix_spawn(&pid, prog, &fa, &at, argv, envp);
  posix_spawn_file_actions_destroy(&fa);
  posix_spawnattr_destroy(&at);
  close(pfd[1]);
  if (r != 0) {
    close(pfd[0]);
    *error = std::string("cannot run fwprep: ") + strerror(r);
    return d::err(r);
  }
  // Its output until it ends. A guest process forked meanwhile holds the pipe too, so its
  // end is also looked for (the kernel's reaper may have collected it: ECHILD).
  std::string out;
  int status = -1;
  bool ended = false;
  for (;;) {
    struct pollfd p{pfd[0], POLLIN, 0};
    int pr = poll(&p, 1, ended ? 0 : 500);
    if (pr > 0) {
      char buf[4096];
      ssize_t n = read(pfd[0], buf, sizeof buf);
      if (n > 0) {
        if (out.size() < 65536) out.append(buf, static_cast<size_t>(n));
        continue;
      }
      if (n == 0) break;
      if (errno == EINTR) continue;
      break;
    }
    if (pr < 0 && errno == EINTR) continue;
    if (ended) break;
    int st;
    pid_t w = waitpid(pid, &st, WNOHANG);
    if (w == pid) {
      status = st;
      ended = true;
    } else if (w < 0 && errno != EINTR && kill(pid, 0) != 0) {
      ended = true;
    }
  }
  close(pfd[0]);
  if (!ended) {
    int st;
    if (waitpid(pid, &st, 0) == pid) status = st;
  }
  // Its records, a line each: "capacity TOTAL FREE", "volume NAME" (the rest of the line).
  bool named = false;
  for (size_t pos = 0; pos < out.size();) {
    size_t nl = out.find('\n', pos);
    std::string line = out.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
    pos = nl == std::string::npos ? out.size() : nl + 1;
    unsigned long long s = 0, f = 0;
    if (line.compare(0, 9, "capacity ") == 0 && sscanf(line.c_str() + 9, "%llu %llu", &s, &f) == 2) {
      *size = s;
      *free = f;
    } else if (line.compare(0, 7, "volume ") == 0 && line.size() > 7) {
      *name = line.substr(7);
      named = true;
    }
  }
  if (named && status <= 0) return 0;  // -1: ended, collected by the reaper
  // The message: its last line ("error ..." from main.go).
  while (!out.empty() && out.back() == '\n') out.pop_back();
  size_t nl = out.rfind('\n');
  *error = nl == std::string::npos ? out : out.substr(nl + 1);
  if (error->compare(0, 6, "error ") == 0) error->erase(0, 6);
  if (error->empty()) *error = "the image could not be read";
  if (error->find("not enough space") != std::string::npos) return d::ENOSPC_;
  return d::EINVAL_;
}

bool ends_with(std::string_view s, std::string_view t) { return s.size() >= t.size() && s.substr(s.size() - t.size()) == t; }

bool image_name(std::string_view p) {
  size_t dot = p.rfind('.');
  if (dot == std::string_view::npos) return false;
  std::string ext(p.substr(dot + 1));
  for (char& c : ext) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
  return ext == "dmg" || ext == "cdr" || ext == "iso" || ext == "img" || ext == "toast" || ext == "udif" ||
         ext == "sparseimage" || ext == "sparsebundle";
}

std::string xml_escape(const std::string& s) {
  std::string r;
  for (char c : s) {
    if (c == '&') r += "&amp;";
    else if (c == '<') r += "&lt;";
    else if (c == '>') r += "&gt;";
    else r += c;
  }
  return r;
}

char** make_argv(std::initializer_list<std::string> args) {
  char** v = static_cast<char**>(calloc(args.size() + 1, sizeof(char*)));
  size_t i = 0;
  for (const std::string& a : args) v[i++] = strdup(a.c_str());
  return v;
}

// The device the volume pretends to be on (hdiutil prints one): disk4 onwards, by its slot.
int disk_number(const char* on) {
  char host[path::kMax];
  struct stat st;
  if (path::resolve(on, true, host) != 0 || stat(host, &st) != 0) return 4;
  int32_t fsid = trap::volume_dev(host);
  return fsid >= 0x1000010 ? 4 + (fsid - 0x1000010) : 4;
}

// Whether a process has a file of the volume at host path `host` open or mapped (a program
// running from it, a document open): a guest process is a host one, so /proc tells. Folders
// open (a Finder window, a watcher) do not count.
bool in_use(const char* host) {
  size_t n = strlen(host);
  auto under = [&](const char* p) { return strncmp(p, host, n) == 0 && (p[n] == '/' || p[n] == 0); };
  // The guest's processes only (proc::host_pids): the whole of /proc is slow to look at as
  // the app's user, and no other process has the volume's files.
  std::vector<int32_t> pids(proc::kMaxProcs);
  int count = proc::host_pids(pids.data(), proc::kMaxProcs);
  for (int i = 0; i < count; ++i) {
    long pid = pids[i];
    if (pid <= 0) continue;
    char dir[64];
    snprintf(dir, sizeof dir, "/proc/%ld/fd", pid);
    bool busy = false;
    if (DIR* fds = opendir(dir)) {
      while (dirent* f = readdir(fds)) {
        if (f->d_name[0] == '.') continue;
        char link[96], target[path::kMax];
        snprintf(link, sizeof link, "%s/%s", dir, f->d_name);
        ssize_t len = readlink(link, target, sizeof target - 1);
        if (len <= 0) continue;
        target[len] = 0;
        struct stat st;
        if (under(target) && stat(target, &st) == 0 && !S_ISDIR(st.st_mode)) {
          busy = true;
          break;
        }
      }
      closedir(fds);
    }
    if (busy) return true;
    snprintf(dir, sizeof dir, "/proc/%ld/maps", pid);
    if (FILE* maps = fopen(dir, "re")) {
      char line[path::kMax + 128];
      while (!busy && fgets(line, sizeof line, maps)) {
        char* slash = strchr(line, '/');
        if (!slash) continue;
        slash[strcspn(slash, "\n")] = 0;
        busy = under(slash);
      }
      fclose(maps);
    }
    if (busy) return true;
  }
  return false;
}

// Whether a guest path is a mount point this attaches at: /Volumes/NAME, one level below.
bool volumes_child(const char* guest) {
  return strncmp(guest, "/Volumes/", 9) == 0 && guest[9] && guest[9] != '.' && !strchr(guest + 9, '/');
}

}  // namespace

const char* g_fwprep = nullptr;

[[gnu::noinline]] int attach(const char* image, const char* mount_point, bool browse, char* on, size_t on_cap, char* error,
           size_t error_cap) {
  char img_host[path::kMax], img_guest[path::kMax];
  error[0] = 0;
  if (int e = path::resolve(image, true, img_host, img_guest)) {
    snprintf(error, error_cap, "%s: %s", image, strerror(e == d::ENOENT_ ? ENOENT : EINVAL));
    return e;
  }
  struct stat st;
  if (stat(img_host, &st) != 0) {
    int e = errno;
    snprintf(error, error_cap, "%s: %s", image, strerror(e));
    return d::err(e);
  }
  if (!S_ISREG(st.st_mode) && !(S_ISDIR(st.st_mode) && ends_with(img_guest, ".sparsebundle"))) {
    snprintf(error, error_cap, "%s: not a disk image", image);
    return d::EINVAL_;
  }
  if (trap::volume_of_image(st.st_dev, st.st_ino, on, on_cap)) return 0;
  if (mount_point) {
    // Only in /Volumes (a reboot's cleanup knows no other place): refused before unpacking.
    char mp_host[path::kMax], mp_guest[path::kMax];
    if (path::resolve(mount_point, false, mp_host, mp_guest) != 0 || !volumes_child(mp_guest)) {
      snprintf(error, error_cap, "%s: disk images attach in /Volumes only", mount_point);
      return d::EINVAL_;
    }
  }

  char volumes[path::kMax];
  if (path::resolve("/Volumes", true, volumes) != 0) {
    snprintf(error, error_cap, "no /Volumes");
    return d::ENOENT_;
  }
  if (mkdir(volumes, 0755) == 0) {
    chmod(volumes, 0755);
    d::set_guest_mode(volumes, -1, 0755);
  }
  char staging[path::kMax];
  snprintf(staging, sizeof staging, "%s/%s%d", volumes, kAttachPrefix, static_cast<int>(getpid()));
  HiddenFolder hidden(staging);
  remove_tree(staging);
  std::string name, msg;
  uint64_t size = 0, free = 0;
  logf("ikernel: disk image %s: unpacking", img_guest);
  int e = unpack(img_host, staging, &name, &size, &free, &msg);
  if (e) {
    remove_tree(staging);
    logf("ikernel: disk image %s: %s", img_guest, msg.c_str());
    snprintf(error, error_cap, "%s", msg.c_str());
    return e;
  }
  for (char& c : name)
    if (c == '/') c = ':';
  // The volume's folder marked as this attachment's (kMarkAttr), for a boot to know it.
  char token[2 * kTokenBytes + 1];
  if (!make_token(token, sizeof token) || lsetxattr(staging, kMarkAttr, token, strlen(token), 0) != 0) {
    remove_tree(staging);
    snprintf(error, error_cap, "the volume cannot be marked for its removal at the next boot");
    return d::EIO_;
  }

  // f_mntfromname: the name %-escaped, cut at a whole character (mount_source). On the heap:
  // this runs on the signal stack.
  std::string from(kSourceMax, '\0');
  mount_source(name.c_str(), from.data(), from.size());

  // Where: the mount point asked for (made, or an empty folder), or /Volumes/NAME, NAME 1, ...
  // All under the list's lock (lock_list). A place is listed (a boot removes it if this is cut
  // short), then taken in the mount table, which makes it read-only (no guest writes into an
  // empty mount point from then on) but not yet seen as mounted (pending: no getfsstat, hdiutil
  // info or attach of the same image finds it), and only then does the volume's folder move there:
  // rename(2) replaces an empty folder, and refuses one that is not, or anything else. Nothing
  // can fail after the move, so a mount point given is never lost: a failure before it leaves
  // the folder as it was.
  int list = lock_list();
  if (list < 0) {
    remove_tree(staging);
    snprintf(error, error_cap, "the list of attached volumes cannot be locked");
    return d::EIO_;
  }
  char target_guest[path::kMax], target_host[path::kMax];
  bool placed = false;
  const char* failure = nullptr;  // why no place was tried further
  int failure_code = 0;
  for (int i = 0; i < 100 && !placed && !failure; ++i) {
    if (mount_point) {
      if (i) break;
      snprintf(target_guest, sizeof target_guest, "%s", mount_point);
    } else if (i == 0) {
      snprintf(target_guest, sizeof target_guest, "/Volumes/%s", name.c_str());
    } else {
      snprintf(target_guest, sizeof target_guest, "/Volumes/%s %d", name.c_str(), i);
    }
    char canonical[path::kMax];
    if (path::resolve(target_guest, false, target_host, canonical) != 0) continue;
    // Only in /Volumes: what is mounted elsewhere would be left behind by a reboot's cleanup.
    if (!volumes_child(canonical)) break;
    if (trap::is_volume(canonical)) continue;
    if (strlen(canonical) >= kMountPointMax) {
      failure = "the volume's name is too long";
      failure_code = d::ENAMETOOLONG_;
      break;
    }
    if (place_kind(target_host) < 0) continue;  // something else is there (an eject leaving, a folder)
    // Not attached unless a boot would remove it.
    if (!update_list(list, token, target_host, false)) {
      failure = "the volume cannot be listed for its removal at the next boot";
      failure_code = d::EIO_;
      break;
    }
    // Typed apfs, as every other volume here, whatever the image's file system: with "hfs",
    // LaunchServices refuses its apps ("executable is missing", lsregister -10813: Finder
    // shows them crossed out), and Finder takes no volume whose getattrlist says HFS+.
    // Reserved (pending): read-only from here, but not seen as mounted until it is there.
    // The reservation is this attach's own (its fsid): publishing or cancelling it touches no
    // other slot.
    // Reserved with no guest call between its read-only check and its making something here
    // (trap::VolumePlaces): one made before keeps the mount point from taking the volume (the
    // rename below fails, not empty), one after is refused.
    int32_t fsid;
    {
      trap::VolumePlaces places;
      fsid = trap::add_volume(canonical, from.c_str(), name.c_str(), kVolumeFlags | (browse ? 0 : kDontBrowse),
                              img_guest, st.st_dev, st.st_ino, size, free, true, token);
    }
    if (fsid == -2) {  // taken meanwhile: another place
      update_list(list, nullptr, target_host, true);
      continue;
    }
    if (fsid < 0) {
      update_list(list, nullptr, target_host, true);
      failure = "too many disk images attached";
      failure_code = d::EBUSY_;
      break;
    }
    if (rename(staging, target_host) == 0) {
      trap::publish_volume(fsid);
      snprintf(target_guest, sizeof target_guest, "%s", canonical);
      placed = true;
    } else {
      trap::cancel_volume(fsid);
      update_list(list, nullptr, target_host, true);
    }
  }
  if (!placed) {
    unlock_list(list);
    remove_tree(staging);
    if (failure) {
      snprintf(error, error_cap, "%s", failure);
      return failure_code;
    }
    snprintf(error, error_cap, "%s: mount point not available (disk images attach in /Volumes)",
             mount_point ? mount_point : name.c_str());
    return d::EBUSY_;
  }
  unlock_list(list);
  logf("ikernel: disk image %s attached at %s", img_guest, target_guest);
  snprintf(on, on_cap, "%s", target_guest);
  return 0;
}

[[gnu::noinline]] int detach(const char* on, bool force) {
  char host[path::kMax];
  if (path::resolve(on, false, host) != 0) return d::EINVAL_;
  // All under the list's lock (lock_list): what is mounted at `on`, whether it is busy, its
  // leaving its mount point and the mount table, and the list changed to match. No attach
  // takes the mount point in the middle, and nothing opened while this waited for the lock
  // is missed. Then its files are deleted: in a hidden folder of /Volumes beside it (the
  // guest's root: a system's deletion takes it too), which the next boot removes if this is
  // cut short (the guest powered off).
  int list = lock_list();
  if (list < 0) return d::EIO_;
  if (!trap::is_volume(on)) {
    unlock_list(list);
    return d::EINVAL_;
  }
  // Busy, as a mounted volume is: its files would go from under the programs using them.
  // The list lock serializes ejects but not guest opens. Close admission
  // before taking the process snapshot, and reopen on every failed eject.
  trap::VolumeAccess eject(force ? nullptr : host, trap::VolumeAccess::Kind::Eject);
  if (!force && (!eject || in_use(host))) {
    unlock_list(list);
    logf("ikernel: disk image volume %s busy: not detached", on);
    return d::EBUSY_;
  }
  // Its folder moves away first, while the mount table still makes it read-only: no guest
  // write or rename lands in it in the meantime to be deleted with it. Where it goes, a hidden
  // folder of /Volumes, is read-only as well (diskimage::in_hidden_folder), before the move
  // and after it, also if this is killed before it is deleted: a descriptor a program keeps
  // into the folder (a directory open in it) follows it there, and nothing written through it
  // would survive the deletion. A folder that cannot move stays mounted.
  static std::atomic<unsigned> detaches;
  char gone[path::kMax];
  snprintf(gone, sizeof gone, "%s", host);
  char* slash = strrchr(gone, '/');
  if (!slash) {
    unlock_list(list);
    return d::EINVAL_;
  }
  size_t room = sizeof gone - static_cast<size_t>(slash + 1 - gone);
  HiddenFolder hidden(gone);
  int e = 0;
  // A name of this process's taken by an eject an earlier process of this pid left (killed
  // before it deleted its folder): the next one.
  for (int tries = 0; tries < 64; ++tries) {
    snprintf(slash + 1, room, "%s%d-%u", kDetachPrefix, static_cast<int>(getpid()),
             detaches.fetch_add(1, std::memory_order_relaxed));
    e = rename(host, gone) == 0 ? 0 : errno;
    if (e != EEXIST && e != ENOTEMPTY && e != ENOTDIR) break;
  }
  struct stat st;
  if (e == ENOENT && lstat(host, &st) != 0 && errno == ENOENT) {
    // Its folder is gone already: an eject killed after moving it, before the mount table
    // was told. What is left of it is read-only (in_hidden_folder) until a boot removes it.
    trap::remove_volume(on);
    update_list(list, nullptr, host, true);
    unlock_list(list);
    logf("ikernel: disk image volume %s detached (its folder was gone)", on);
    return 0;
  }
  if (e) {
    unlock_list(list);
    logf("ikernel: disk image volume %s: cannot move it away (%s): not detached", on, strerror(e));
    return d::EIO_;
  }
  trap::remove_volume(on);
  // A record left (the list could not be written) is harmless: a boot removes only a folder
  // that still carries the record's token (kMarkAttr), and this one is gone.
  update_list(list, nullptr, host, true);
  unlock_list(list);
  remove_tree(gone);
  logf("ikernel: disk image volume %s detached", on);
  return 0;
}

// The exec becomes /bin/sh printing out and err, exiting with code, after posting notice
// (notifyutil: root_exec) if there is one.
char** answer(const std::string& out, const std::string& err, int code, const char* notice) {
  // sh -c SCRIPT sh OUT ERR CODE NOTICE
  const char* script =
      "[ -n \"$4\" ] && /usr/bin/notifyutil -p \"$4\" >/dev/null 2>&1; "
      "printf '%s' \"$1\"; printf '%s' \"$2\" >&2; exit \"$3\"";
  return make_argv({"sh", "-c", script, "sh", out, err, std::to_string(code), notice ? notice : ""});
}

// hdiutil info: the images attached, as hdiutil lists them (text, or -plist).
std::string info(bool plist) {
  std::vector<trap::AttachedVolume> vols(kMaxListed);  // not on the signal stack: 1.3 KB each
  int n = trap::list_volumes(vols.data(), kMaxListed);
  std::string out;
  if (plist) {
    out = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
          "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
          "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
          "<plist version=\"1.0\">\n<dict>\n\t<key>framework</key>\n\t<string>idroid</string>\n"
          "\t<key>images</key>\n\t<array>\n";
  } else {
    out = "framework       : idroid (ikernel disk images: unpacked, read-only)\n";
  }
  for (int i = 0; i < n; ++i) {
    const trap::AttachedVolume& v = vols[i];
    int disk = 4 + (v.fsid - 0x1000010);
    std::string d = "/dev/disk" + std::to_string(disk);
    if (plist) {
      out += "\t\t<dict>\n\t\t\t<key>image-path</key>\n\t\t\t<string>" + xml_escape(v.image) +
             "</string>\n\t\t\t<key>image-type</key>\n\t\t\t<string>read-only disk image</string>\n"
             "\t\t\t<key>writeable</key>\n\t\t\t<false/>\n\t\t\t<key>removable</key>\n\t\t\t<true/>\n"
             "\t\t\t<key>system-entities</key>\n\t\t\t<array>\n\t\t\t\t<dict>\n"
             "\t\t\t\t\t<key>content-hint</key>\n\t\t\t\t\t<string>Apple_HFS</string>\n"
             "\t\t\t\t\t<key>dev-entry</key>\n\t\t\t\t\t<string>" + d + "s1</string>\n"
             "\t\t\t\t\t<key>mount-point</key>\n\t\t\t\t\t<string>" + xml_escape(v.on) + "</string>\n"
             "\t\t\t\t</dict>\n\t\t\t</array>\n\t\t</dict>\n";
    } else {
      out += "================================================\n"
             "image-path      : " + std::string(v.image) + "\n"
             "image-type      : read-only disk image\n"
             "blockcount      : " + std::to_string(v.size / 512) + "\n"
             "blocksize       : 512\n"
             "writeable       : FALSE\n"
             "removable       : TRUE\n"
             "image-encrypted : false\n" +
             d + "          \tApple_partition_scheme         \t\n" +
             d + "s1        \tApple_HFS                      \t" + v.on + "\n";
    }
  }
  if (plist) out += "\t</array>\n</dict>\n</plist>\n";
  return out;
}

[[gnu::noinline]] bool plan_exec(const char* exe, const char* const* argv, ExecRequest& request) {
  if (!d::g_macos_ssv || strcmp(exe, "/usr/bin/hdiutil") != 0) return false;
  if (!argv[0] || !argv[1]) return false;
  std::string verb = argv[1];
  bool attaching = verb == "attach" || verb == "mount";
  bool detaching = verb == "detach" || verb == "eject" || verb == "unmount";
  if (verb == "info") {
    bool plist = false;
    for (int i = 2; argv[i]; ++i) plist |= strcmp(argv[i], "-plist") == 0;
    request.verb = argv[1];
    request.plist = plist;
    return true;
  }
  if (!attaching && !detaching) return false;

  bool plist = false, quiet = false, browse = true, force = false;
  const char* mount_point = nullptr;
  const char* mount_root = nullptr;
  const char* target = nullptr;
  for (int i = 2; argv[i]; ++i) {
    std::string a = argv[i];
    if (a.size() > 1 && a[0] == '-') {
      while (a.size() > 1 && a[0] == '-') a.erase(0, 1);
      if (a == "plist") plist = true;
      else if (a == "quiet") quiet = true;
      else if (a == "force") force = true;
      else if (a == "nobrowse") browse = false;
      else if (a == "mountpoint" && argv[i + 1]) mount_point = argv[++i];
      else if (a == "mountroot" && argv[i + 1]) mount_root = argv[++i];
      else if ((a == "shadow" || a == "drivekey" || a == "section" || a == "owners" || a == "imagekey" ||
                a == "recover" || a == "cacert" || a == "encryption" || a == "certificate" || a == "pubkey") &&
               argv[i + 1] && argv[i + 1][0] != '-')
        ++i;
    } else if (!target) {
      target = argv[i];
    }
  }
  if (!target) return false;

  request = {argv[1], target, mount_point, mount_root, attaching, plist, quiet, browse, force};
  return true;
}

[[gnu::noinline]] char** run_exec(const ExecRequest& request) {
  auto [verb, target, mount_point, mount_root, attaching, plist, quiet, browse, force] = request;
  if (strcmp(verb, "info") == 0) return answer(info(plist), "", 0, nullptr);
  std::string out, err;
  int code = 0;
  const char* notice = nullptr;
  if (attaching) {
    char on[path::kMax], msg[1024];
    std::string mp;
    if (!mount_point && mount_root) {
      // NAME under the root: the volume's name is not known yet; the image's is near it.
      std::string base = target;
      size_t s = base.rfind('/');
      if (s != std::string::npos) base.erase(0, s + 1);
      size_t dot = base.rfind('.');
      if (dot != std::string::npos && dot > 0) base.erase(dot);
      mp = std::string(mount_root) + "/" + base;
      mount_point = mp.c_str();
    }
    int e = attach(target, mount_point, browse, on, sizeof on, msg, sizeof msg);
    if (e) {
      err = std::string("hdiutil: attach failed - ") + msg + "\n";
      code = 1;
    } else {
      notice = "com.apple.system.kernel.mount";
      int n = disk_number(on);
      if (plist) {
        out = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
              "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
              "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
              "<plist version=\"1.0\">\n<dict>\n\t<key>system-entities</key>\n\t<array>\n\t\t<dict>\n"
              "\t\t\t<key>content-hint</key>\n\t\t\t<string>Apple_HFS</string>\n"
              "\t\t\t<key>dev-entry</key>\n\t\t\t<string>/dev/disk" + std::to_string(n) + "s1</string>\n"
              "\t\t\t<key>mount-point</key>\n\t\t\t<string>" + xml_escape(on) + "</string>\n"
              "\t\t\t<key>potentially-mountable</key>\n\t\t\t<true/>\n"
              "\t\t\t<key>volume-kind</key>\n\t\t\t<string>hfs</string>\n"
              "\t\t</dict>\n\t</array>\n</dict>\n</plist>\n";
      } else if (!quiet) {
        char line[path::kMax + 128];
        snprintf(line, sizeof line, "/dev/disk%d          \tApple_partition_scheme         \t\n"
                 "/dev/disk%ds1        \tApple_HFS                      \t%s\n", n, n, on);
        out = line;
      }
    }
  } else {
    char host[path::kMax], canonical[path::kMax] = "";
    // By device (/dev/disk4, disk4s1: what attach printed) or by mount point.
    int dn = -1;
    if (sscanf(target, "/dev/disk%d", &dn) == 1 || sscanf(target, "disk%d", &dn) == 1) {
      std::vector<trap::AttachedVolume> vols(kMaxListed);
      int count = trap::list_volumes(vols.data(), kMaxListed);
      for (int i = 0; i < count; ++i)
        if (4 + (vols[i].fsid - 0x1000010) == dn) snprintf(canonical, sizeof canonical, "%s", vols[i].on);
    } else if (path::resolve(target, false, host, canonical) != 0) {
      canonical[0] = 0;
    }
    if (!canonical[0] || !trap::is_volume(canonical))
      return answer("", std::string("hdiutil: ") + verb + " failed - No such volume\n", 1, nullptr);
    int n = disk_number(canonical);
    if (int e = detach(canonical, force)) {
      err = std::string("hdiutil: ") + verb + " failed - " +
            (e == d::EBUSY_ ? "Resource busy" : canonical) + "\n";
      code = 1;
    } else {
      notice = "com.apple.system.kernel.unmount";
      if (!quiet) out = "\"disk" + std::to_string(n) + "\" ejected.\n";
    }
  }
  return answer(out, err, code, notice);
}

[[gnu::noinline]] void opening(const char* host_path, int linux_flags) {
  if (!d::g_macos_ssv || (linux_flags & O_ACCMODE) != O_RDONLY ||
      !ends_with(g_exe_path, "/CoreServices/DiskImageMounter.app/Contents/MacOS/DiskImageMounter"))
    return;
  // A sparse bundle is a folder: its open, or that of a file in it, is the bundle's.
  char bundle[path::kMax];
  if (const char* b = strstr(host_path, ".sparsebundle"); b && (b[13] == 0 || b[13] == '/')) {
    snprintf(bundle, sizeof bundle, "%.*s", static_cast<int>(b + 13 - host_path), host_path);
    host_path = bundle;
  }
  if (!image_name(host_path)) return;
  size_t rl = path::root_len();
  if (strncmp(host_path, path::root(), rl) != 0 || host_path[rl] != '/') return;
  struct stat st;
  if (stat(host_path, &st) != 0 || !(S_ISREG(st.st_mode) || S_ISDIR(st.st_mode))) return;
  const char* guest = host_path + rl;
  char on[path::kMax], msg[1024];
  if (!trap::begin_open_exec()) return;
  if (attach(guest, nullptr, true, on, sizeof on, msg, sizeof msg)) {
    trap::end_open_exec();
    return;  // DiskImageMounter reports the error.
  }
  // DiskImageMounter's work is done: it becomes what tells diskarbitrationd (and so Finder)
  // of the volume, and opens it, as Finder does an image's that asks to be opened.
  const char* argv[] = {"sh", "-c",
                        "/usr/bin/notifyutil -p com.apple.system.kernel.mount >/dev/null 2>&1; "
                        "sleep 1; exec /usr/bin/open \"$1\"",
                        "sh", on, nullptr};
  proc::exec_replace("/bin/sh", argv);
}

[[gnu::noinline]] bool root_exec(const char* exe, char* const* argv) {
  if (!d::g_macos_ssv || strcmp(exe, "/usr/bin/notifyutil") != 0 || !argv[0] || !argv[1] || !argv[2] || argv[3]) return false;
  return strcmp(argv[1], "-p") == 0 && (strcmp(argv[2], "com.apple.system.kernel.mount") == 0 ||
                                        strcmp(argv[2], "com.apple.system.kernel.unmount") == 0);
}

void boot() {
  size_t rl = path::root_len();
  std::string lf = list_path("");
  unlink(list_path(".new").c_str());  // a list change cut short: the list before it stands
  if (FILE* f = fopen(lf.c_str(), "re")) {
    char* line = nullptr;
    size_t cap = 0;
    while (getline(&line, &cap, f) > 0) {
      line[strcspn(line, "\n")] = 0;
      // "TOKEN PATH": only what is in the guest's /Volumes, and only the folder that still
      // carries the token (kMarkAttr), not one made at that place since.
      char* sp = strchr(line, ' ');
      if (!sp) continue;
      *sp = 0;
      const char* token = line;
      const char* p = sp + 1;
      if (strncmp(p, path::root(), rl) != 0 || !volumes_child(p + rl) || strstr(p, "/../")) continue;
      char mark[2 * kTokenBytes + 1];
      ssize_t n = lgetxattr(p, kMarkAttr, mark, sizeof mark - 1);
      if (n > 0 && static_cast<size_t>(n) == strlen(token) && memcmp(mark, token, static_cast<size_t>(n)) == 0)
        remove_tree(p);
      else if (n >= 0 || errno != ENOENT)
        logf("ikernel: %s: not the disk image volume attached there: left", p);
    }
    free(line);
    fclose(f);
    unlink(lf.c_str());
  }
  // An attach (the first one included: no list yet) or an eject that a reboot cut short.
  char volumes[path::kMax];
  if (path::resolve("/Volumes", true, volumes) == 0) {
    if (DIR* dir = opendir(volumes)) {
      while (dirent* e = readdir(dir)) {
        if (strncmp(e->d_name, kAttachPrefix, strlen(kAttachPrefix)) != 0 &&
            strncmp(e->d_name, kDetachPrefix, strlen(kDetachPrefix)) != 0)
          continue;
        char p[path::kMax + 256];
        snprintf(p, sizeof p, "%s/%s", volumes, e->d_name);
        remove_tree(p);
      }
      closedir(dir);
    }
  }
}

}  // namespace idroid::diskimage
