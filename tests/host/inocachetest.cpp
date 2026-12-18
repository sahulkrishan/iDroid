// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of the shared shm fsgetpath/openbyid inode cache (kernel/bsd_fs.cpp):
// cross-process fork visibility, >256-byte container paths, fsid isolation,
// object/listed slot separation, fallback walk priority, and renamed sibling recovery.
//   scripts/test-host.sh
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "../../kernel/darwin.h"
#include "../../kernel/path.h"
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

static bool mkdir_p(const std::string& p) {
  for (size_t i = 1; i <= p.size(); ++i) {
    if (i == p.size() || p[i] == '/') {
      std::string sub = p.substr(0, i);
      if (!sub.empty() && mkdir(sub.c_str(), 0755) != 0 && errno != EEXIST) return false;
    }
  }
  return true;
}

static void rm_rf(const std::string& p) {
  struct stat st;
  if (lstat(p.c_str(), &st) != 0) return;
  if (S_ISDIR(st.st_mode)) {
    if (DIR* d = opendir(p.c_str())) {
      while (dirent* de = readdir(d)) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        rm_rf(p + "/" + de->d_name);
      }
      closedir(d);
    }
    rmdir(p.c_str());
  } else {
    unlink(p.c_str());
  }
}

// Fail exactly one of the descriptor-pinned metadata writes. Stick to
// the real filesystem for all other writes, including rollback.
static int fail_write, fail_read, kill_write, stop_write;
extern "C" ssize_t __wrap_getxattr(const char* path, const char* key, void* data, size_t size) {
  if (fail_read && !strncmp(path, "/proc/self/fd/", 14) && !--fail_read) {
    errno = EIO;
    return -1;
  }
  return syscall(SYS_getxattr, path, key, data, size);
}
extern "C" int __wrap_setxattr(const char* path, const char* key, const void* data, size_t size, int flags) {
  if (fail_write && !strncmp(path, "/proc/self/fd/", 14) && !--fail_write) {
    errno = ENOSPC;
    return -1;
  }
  int r = syscall(SYS_setxattr, path, key, data, size, flags);
  if (!r && !strncmp(path, "/proc/self/fd/", 14)) {
    if (kill_write && !--kill_write) kill(getpid(), SIGKILL);
    if (stop_write && !--stop_write) raise(SIGSTOP);
  }
  return r;
}

static void save_checks(const std::string& dir) {
  const auto a = dir + "/staged", b = dir + "/saved";
  mode_t mask = umask(0444);
  int fd = open(a.c_str(), O_CREAT | O_WRONLY | O_EXCL, 0600);
  umask(mask);
  struct stat wo;
  check(fd >= 0 && !fstat(fd, &wo) && (wo.st_mode & 0600) == 0200 && !close(fd),
        "umask creates a genuinely write-only Mac file");
  fd = open(a.c_str(), O_WRONLY);
  check(fd >= 0 && !close(fd) && !trap::unlink_file(a.c_str()).err,
        "unlink a write-only file without pending metadata");
  int src = open(a.c_str(), O_CREAT | O_EXCL | O_RDWR, 0600);
  int dst = open(b.c_str(), O_CREAT | O_EXCL | O_RDWR, 0600);
  auto id = [](int fd) {
    uint32_t value;
    darwin::get_guest_flags(nullptr, fd, true, &value);
    return value;
  };
  auto at = [](int fd, const std::string& path) {
    struct stat st{}, named{};
    return !fstat(fd, &st) && !stat(path.c_str(), &named) && st.st_ino == named.st_ino;
  };
  check(src >= 0 && dst >= 0 && !darwin::set_guest_flags(nullptr, dst, darwin::UF_TRACKED_),
        "prepare a tracked destination and untracked replacement");
  uint32_t original = id(dst);
  if (geteuid() != 0) {
    const auto temp = dir + "/write-only", moved = dir + "/renamed";
    const auto saved = dir + "/tracked";
    int tracked = open(saved.c_str(), O_CREAT | O_EXCL | O_RDWR, 0600);
    check(tracked >= 0 && !darwin::set_guest_flags(nullptr, tracked, darwin::UF_TRACKED_),
          "prepare the tracked document for the write-only save");
    uint32_t saved_id = id(tracked);
    mask = umask(0444);
    int replacement = open(temp.c_str(), O_CREAT | O_EXCL | O_WRONLY, 0600);
    umask(mask);
    check(replacement >= 0 && !trap::rename_files(temp.c_str(), moved.c_str(), 0).err &&
              at(replacement, moved), "move a write-only file without staging metadata");
    fail_write = 1;
    auto exchange = trap::rename_files(saved.c_str(), moved.c_str(), 2);
    check(exchange.err == darwin::EACCES_ && fail_write == 1 && at(tracked, saved) && at(replacement, moved),
          "check both exchange participants before writing either record");
    fail_write = 0;
    auto save = trap::rename_files(moved.c_str(), saved.c_str(), 0);
    check(save.err == darwin::EACCES_ && at(replacement, moved) && at(tracked, saved) && saved_id &&
              id(tracked) == saved_id,
          "reject a write-only replacement and preserve the tracked document");
    check(!trap::unlink_file(moved.c_str()).err, "the rejected replacement can still be removed");
    close(replacement);
    close(tracked);
  }
  for (int read : {1, 2}) {
    fail_read = read;
    auto result = trap::rename_files(a.c_str(), b.c_str(), 0);
    fail_read = 0;
    check(result.err == darwin::EIO_ && at(src, a) && at(dst, b) && !id(src) && id(dst) == original,
          "failed pinned metadata read cannot silently untrack a document");
  }
  for (int write : {1, 2}) {
    fail_write = write;
    auto result = trap::rename_files(a.c_str(), b.c_str(), 0);
    fail_write = 0;
    check(result.err == darwin::ENOSPC_ && at(src, a) && at(dst, b) && !id(src) && id(dst) == original,
          "a failed metadata write leaves both names and revision IDs intact");
  }
  auto interrupt = [&](int flags, int write) {
    pid_t pid = fork();
    if (!pid) {
      kill_write = write;
      trap::rename_files(a.c_str(), b.c_str(), flags);
      _exit(1);
    }
    int status;
    return pid > 0 && waitpid(pid, &status, 0) == pid && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL;
  };
  check(interrupt(0, 2) && at(src, a) && at(dst, b) && !id(src) && id(dst) == original,
        "death before replacement preserves both original IDs");
  auto moved = dir + "/moved";
  check(!trap::rename_files(a.c_str(), moved.c_str(), 0).err && !id(src) &&
            !trap::rename_files(moved.c_str(), a.c_str(), 0).err && !id(src),
        "a later move cannot commit an aborted replacement");
  check(!darwin::set_guest_flags(nullptr, src, darwin::UF_TRACKED_), "track both sides of exchange");
  uint32_t other = id(src);
  // Clear the outstanding destination record left by the interrupted save.
  uint32_t old_flags, old_id;
  check(!darwin::read_guest_flags(nullptr, dst, true, &old_flags, &old_id, true) && old_id == original,
        "compact an interrupted destination");
  fail_write = 2;
  auto result = trap::rename_files(a.c_str(), b.c_str(), 2);
  fail_write = 0;
  check(result.err == darwin::ENOSPC_ && other && other != original && id(src) == other && id(dst) == original &&
            at(src, a) && at(dst, b), "second exchange write failure rolls back the first");
  check(trap::rename_files(a.c_str(), b.c_str(), 2 | 4).err && at(src, a) && at(dst, b) &&
            id(src) == other && id(dst) == original, "host rename failure rolls back both IDs");
  check(interrupt(2, 2) && at(src, a) && at(dst, b) && id(src) == other && id(dst) == original,
        "death before exchange preserves both original IDs");
  check(!darwin::read_guest_flags(nullptr, src, true, &old_flags, &old_id, true) &&
            !darwin::read_guest_flags(nullptr, dst, true, &old_flags, &old_id, true),
        "recover both exchange participants");
  check(interrupt(2, 3) && at(src, b) && at(dst, a) && id(src) == original && id(dst) == other,
        "death during cleanup commits both exchanged IDs at the original names");
  const uint32_t tracked = darwin::UF_TRACKED_;
  check(!syscall(SYS_fsetxattr, dst, "user.idroid.flags", &tracked, sizeof tracked, 0) &&
            !syscall(SYS_fsetxattr, dst, "user.idroid.docid", &other, sizeof other, 0), "prepare legacy ID");
  fail_read = 3;
  result = trap::rename_files(b.c_str(), a.c_str(), 0);
  fail_read = 0;
  check(result.err == darwin::EIO_ && at(src, b) && at(dst, a) && id(dst) == other,
        "failed legacy ID read must not allocate a new ID");
  check(!syscall(SYS_fsetxattr, dst, "user.idroid.docid", &other, 1, 0) &&
            trap::rename_files(b.c_str(), a.c_str(), 0).err == darwin::EIO_ && at(dst, a),
        "reject a short document ID instead of repairing it");
  check(!syscall(SYS_fremovexattr, dst, "user.idroid.docid") && !id(dst) &&
            !trap::rename_files(b.c_str(), a.c_str(), 0).err && id(src) && id(src) != original && !id(dst),
        "replacement repairs a legacy tracked file with no ID");
  close(dst);
  dst = src;
  check(!trap::rename_files(a.c_str(), b.c_str(), 0).err && at(dst, b), "return tracked file to saved name");
  original = id(dst);
  src = open(a.c_str(), O_CREAT | O_EXCL | O_RDWR, 0600);
  check(src >= 0 && interrupt(0, 2), "interrupt a second staged replacement");
  if (geteuid() != 0) {
    check(!fchmod(src, 0200) && trap::unlink_file(a.c_str()).err == darwin::EACCES_ &&
              at(src, a) && !fchmod(src, 0600), "unreadable pending metadata prevents removal");
  }
  check(!trap::unlink_file(a.c_str()).err && !id(src) && id(dst) == original,
        "an open abandoned temporary stays untracked after unlink");
  close(src);
  src = open(a.c_str(), O_CREAT | O_EXCL | O_RDWR, 0600);
  check(src >= 0 && !darwin::read_guest_flags(nullptr, dst, true, &old_flags, &old_id, true),
        "prepare concurrent save and unlink");
  pid_t saver = fork();
  if (!saver) {
    stop_write = 2;
    _exit(trap::rename_files(a.c_str(), b.c_str(), 0).err ? 1 : 0);
  }
  int status = 0;
  bool paused = saver > 0 && waitpid(saver, &status, WUNTRACED) == saver && WIFSTOPPED(status);
  check(paused, "stop after staging both names");
  if (paused) {
    int ready[2];
    if (pipe(ready)) abort();
    pid_t remover = fork();
    if (!remover) {
      close(ready[0]);
      if (write(ready[1], "!", 1) != 1) _exit(1);
      auto removed = trap::unlink_file(a.c_str());
      int fresh = open(a.c_str(), O_CREAT | O_EXCL | O_RDWR, 0600);
      _exit(removed.err == darwin::ENOENT_ && fresh >= 0 ? 0 : 1);
    }
    close(ready[1]);
    char c;
    bool started = read(ready[0], &c, 1) == 1;
    close(ready[0]);
    usleep(20000);
    bool blocked = started && waitpid(remover, &status, WNOHANG) == 0;
    kill(saver, SIGCONT);
    check(waitpid(saver, &status, 0) == saver && WIFEXITED(status) && !WEXITSTATUS(status),
          "resume the staged replacement");
    check(blocked && waitpid(remover, &status, 0) == remover && WIFEXITED(status) && !WEXITSTATUS(status) &&
              at(src, b) && !at(src, a) && id(src) == original && !id(dst),
          "concurrent unlink and recreation cannot substitute the staged file");
  }
  darwin::g_macos_ssv = false;
  int ios = open(a.c_str(), O_RDWR);
  char proc[32];
  path::format_proc_self_fd(proc, sizeof proc, ios);
  check(ios >= 0 && !darwin::set_guest_flags(nullptr, ios, 0x20), "prepare iOS flags");
  fail_read = 1;
  int e = darwin::compare_guest_flags(proc, 0, 0, 0, 0x10, &old_flags);
  fail_read = 0;
  check(e == darwin::EIO_ && darwin::get_guest_flags(nullptr, ios) == 0x20,
        "failed iOS flag comparison cannot match zero or overwrite existing flags");
  darwin::g_macos_ssv = true;
  close(ios);
  close(src);
  close(dst);
  unlink(a.c_str());
  unlink(b.c_str());
}

int main() {
  constexpr int32_t kVarFsid = 0x1000002;
  constexpr int32_t kDevFsid = 0x2000002;
  char out[path::kMax];

  // 1. Safe no-op before trap::init_ino_cache().
  trap::record_inode_path(kVarFsid, 100, "/private/var/mobile/before-init");
  check(!trap::lookup_inode_path(kVarFsid, 100, out, sizeof out),
        "lookup before init_ino_cache returns false");

  shm::init();
  trap::init_ino_cache();

  // 2. Cross-process visibility across fork().
  const char* child_obj = "/private/var/mobile/Containers/Shared/AppGroup/UUID-1/Downloads/book.epub";
  const char* child_listed = "/private/var/mobile/Containers/Data/Application/UUID-2/Documents/listed.txt";
  const char* child_renamed = "/private/var/mobile/Containers/Shared/AppGroup/UUID-1/Downloads/book-renamed.epub";
  constexpr uint64_t kChildObjIno = 123456;
  constexpr uint64_t kChildListedIno = 234567;

  pid_t pid = fork();
  if (pid < 0) {
    perror("fork");
    return 2;
  }
  if (pid == 0) {
    trap::record_inode_path(kVarFsid, kChildObjIno, child_obj);
    trap::note_inode_path(kVarFsid, kChildListedIno, child_listed);
    _exit(0);
  }
  int status = 0;
  waitpid(pid, &status, 0);
  check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "child process exited cleanly");
  check(trap::lookup_inode_path(kVarFsid, kChildObjIno, out, sizeof out) && strcmp(out, child_obj) == 0,
        "parent resolves object path recorded by child");
  check(trap::lookup_inode_path(kVarFsid, kChildListedIno, out, sizeof out) && strcmp(out, child_listed) == 0,
        "parent resolves listed path recorded by child");

  // Cross-process update (rename refresh).
  pid = fork();
  if (pid < 0) {
    perror("fork");
    return 2;
  }
  if (pid == 0) {
    trap::record_inode_path(kVarFsid, kChildObjIno, child_renamed);
    _exit(0);
  }
  waitpid(pid, &status, 0);
  check(trap::lookup_inode_path(kVarFsid, kChildObjIno, out, sizeof out) && strcmp(out, child_renamed) == 0,
        "parent sees updated path after child refresh");

  // 3. Paths longer than 256 bytes (up to 511 bytes) are cached; >=512 bytes safely ignored.
  std::string long_path = "/private/var/mobile/Containers/Shared/AppGroup/11111111-2222-3333-4444-555555555555/"
                          "File Provider Storage/Downloads/";
  long_path.append(220, 'a');
  long_path += ".epub";
  check(long_path.size() > 256 && long_path.size() < 512, "long_path length in (256, 512)");
  trap::record_inode_path(kVarFsid, 345678, long_path.c_str());
  check(trap::lookup_inode_path(kVarFsid, 345678, out, sizeof out) && long_path == out,
        "caches container paths longer than 256 bytes");

  std::string too_long = "/";
  too_long.append(520, 'b');
  trap::record_inode_path(kVarFsid, 345679, too_long.c_str());
  check(!trap::lookup_inode_path(kVarFsid, 345679, out, sizeof out),
        "ignores oversized paths without truncation");

  // 4. Full fsid isolation (distinct fsids sharing low 16 bits must never match each other).
  constexpr uint64_t kSharedIno = 456789;
  trap::record_inode_path(kVarFsid, kSharedIno, "/private/var/mobile/var-file");
  check(!trap::lookup_inode_path(kDevFsid, kSharedIno, out, sizeof out),
        "distinct fsid sharing low 16 bits does not false-match");
  trap::record_inode_path(kDevFsid, kSharedIno, "/dev/dev-file");
  check(trap::lookup_inode_path(kDevFsid, kSharedIno, out, sizeof out) && strcmp(out, "/dev/dev-file") == 0,
        "resolves second fsid accurately");

  // 5. Object entries survive directory listing floods, and rename updates listed hints too.
  constexpr uint64_t kKeepIno = 500001;
  trap::record_inode_path(kVarFsid, kKeepIno, "/private/var/mobile/keep-object");
  for (uint64_t i = 0; i < 4096; ++i) {
    trap::note_inode_path(kVarFsid, 600000 + i, "/private/var/mobile/listed-flood");
  }
  check(trap::lookup_inode_path(kVarFsid, kKeepIno, out, sizeof out) &&
            strcmp(out, "/private/var/mobile/keep-object") == 0,
        "directory listing flood does not evict object entry");

  constexpr uint64_t kRenameIno = 700001;
  constexpr uint64_t kCollideIno = kRenameIno + 2048;  // guaranteed same slot mod 2048
  trap::note_inode_path(kVarFsid, kRenameIno, "/private/tmp/old-name");
  trap::record_inode_path(kVarFsid, kRenameIno, "/private/tmp/new-name");
  trap::record_inode_path(kVarFsid, kCollideIno, "/private/tmp/evictor");
  check(trap::lookup_inode_path(kVarFsid, kRenameIno, out, sizeof out) &&
            strcmp(out, "/private/tmp/new-name") == 0,
        "renamed object updates listed slot so evicting object does not expose stale hint");

  // 5b. Cross-process colliding objects must not evict parent's process-local bookmark fallback,
  //     and a stale shared listed hint still leaves parent's local entry available.
  constexpr uint64_t kDeepIno = 750001;
  constexpr uint64_t kDeepCollideIno = kDeepIno + 2048;  // guaranteed same shm slot mod 2048
  const char* deep_bookmark = "/private/var/mobile/a/b/c/d/e/f/g/h/i/j/deep-bookmark.epub";
  trap::record_inode_path(kVarFsid, kDeepIno, deep_bookmark);
  pid = fork();
  if (pid < 0) {
    perror("fork");
    return 2;
  }
  if (pid == 0) {
    trap::record_inode_path(kVarFsid, kDeepCollideIno, "/private/tmp/child-colliding-object");
    _exit(0);
  }
  waitpid(pid, &status, 0);
  check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "colliding child exited cleanly");
  check(trap::lookup_inode_path(kVarFsid, kDeepIno, out, sizeof out) &&
            strcmp(out, deep_bookmark) == 0,
        "parent resolves deep bookmark via local fallback after child evicts shared slot");

  pid = fork();
  if (pid < 0) {
    perror("fork");
    return 2;
  }
  if (pid == 0) {
    trap::note_inode_path(kVarFsid, kDeepIno, "/private/tmp/stale-shared-listed");
    _exit(0);
  }
  waitpid(pid, &status, 0);
  check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "stale-hint child exited cleanly");
  check(trap::lookup_local_inode_path(kVarFsid, kDeepIno, out, sizeof out) &&
            strcmp(out, deep_bookmark) == 0,
        "parent local fallback preserves deep bookmark alongside stale shared hint");

  // 5c. Directory-only (listed) hints also keep process-local protection when another
  //     process overwrites the shared listed slot with a colliding inode.
  constexpr uint64_t kDeepListedIno = 760001;
  constexpr uint64_t kDeepListedCollideIno = kDeepListedIno + 2048;  // guaranteed same shm slot mod 2048
  const char* deep_listed = "/private/var/mobile/a/b/c/d/e/f/g/h/i/j/deep-listed.txt";
  const char* child_colliding_listed = "/private/tmp/child-colliding-listed";
  trap::note_inode_path(kVarFsid, kDeepListedIno, deep_listed);
  pid = fork();
  if (pid < 0) {
    perror("fork");
    return 2;
  }
  if (pid == 0) {
    trap::note_inode_path(kVarFsid, kDeepListedCollideIno, child_colliding_listed);
    _exit(0);
  }
  waitpid(pid, &status, 0);
  check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "colliding-listed child exited cleanly");
  check(trap::lookup_inode_path(kVarFsid, kDeepListedCollideIno, out, sizeof out) &&
            strcmp(out, child_colliding_listed) == 0,
        "child colliding listing overwrote shared listed slot");
  check(trap::lookup_inode_path(kVarFsid, kDeepListedIno, out, sizeof out) &&
            strcmp(out, deep_listed) == 0,
        "parent resolves directory-only deep hint via local fallback after shared listed eviction");

  // 6. Fallback walk prioritizes AppGroup and Data/Application ahead of /private/var/mobile/Library,
  //    and a miss does not evict existing object entries.
  const char* tmp = getenv("TMPDIR");
  if (!tmp || !*tmp) tmp = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  char root[path::kMax];
  snprintf(root, sizeof root, "%s/inocachetest.XXXXXX", tmp);
  if (!mkdtemp(root)) {
    perror("mkdtemp");
    return 2;
  }
  std::string root_s(root);
  std::string lib_junk = root_s + "/private/var/mobile/Library/Caches/junk";
  std::string appgroup_dir = root_s + "/private/var/mobile/Containers/Shared/AppGroup/TEST-UUID/File Provider Storage/Downloads";
  std::string appdata_dir = root_s + "/private/var/mobile/Containers/Data/Application/APP-UUID/Documents";
  bool tree_ok = mkdir_p(lib_junk) && mkdir_p(appgroup_dir) && mkdir_p(appdata_dir);
  for (int i = 0; tree_ok && i < 8500; ++i) {
    char fn[64];
    snprintf(fn, sizeof fn, "/f%05d", i);
    int fd = open((lib_junk + fn).c_str(), O_CREAT | O_WRONLY | O_CLOEXEC, 0644);
    if (fd < 0) {
      tree_ok = false;
      break;
    }
    close(fd);
  }
  std::string epub_host = appgroup_dir + "/sample.epub";
  std::string doc_host = appdata_dir + "/note.txt";
  if (tree_ok) {
    int fd1 = open(epub_host.c_str(), O_CREAT | O_WRONLY | O_CLOEXEC, 0644);
    int fd2 = open(doc_host.c_str(), O_CREAT | O_WRONLY | O_CLOEXEC, 0644);
    tree_ok = fd1 >= 0 && fd2 >= 0;
    if (fd1 >= 0) close(fd1);
    if (fd2 >= 0) close(fd2);
  }
  check(tree_ok, "created temporary container tree");

  if (tree_ok) {
    path::set_root(root);
    struct stat st_epub{}, st_doc{};
    check(lstat(epub_host.c_str(), &st_epub) == 0 && lstat(doc_host.c_str(), &st_doc) == 0,
          "lstat container test files");

    const char* want_epub = "/private/var/mobile/Containers/Shared/AppGroup/TEST-UUID/File Provider Storage/Downloads/sample.epub";
    const char* want_doc = "/private/var/mobile/Containers/Data/Application/APP-UUID/Documents/note.txt";
    check(trap::find_inode_path(kVarFsid, static_cast<uint64_t>(st_epub.st_ino), out, sizeof out) &&
              strcmp(out, want_epub) == 0,
          "find_inode_path locates AppGroup file despite Library entry flood");
    check(trap::lookup_inode_path(kVarFsid, static_cast<uint64_t>(st_epub.st_ino), out, sizeof out) &&
              strcmp(out, want_epub) == 0,
          "find_inode_path hit populates shared cache for AppGroup file");
    check(trap::find_inode_path(kVarFsid, static_cast<uint64_t>(st_doc.st_ino), out, sizeof out) &&
              strcmp(out, want_doc) == 0,
          "find_inode_path locates Data/Application file despite Library entry flood");
    check(trap::lookup_inode_path(kVarFsid, static_cast<uint64_t>(st_doc.st_ino), out, sizeof out) &&
              strcmp(out, want_doc) == 0,
          "find_inode_path hit populates shared cache for Data/Application file");

    // A miss must not evict cached object entries.
    constexpr uint64_t kPreserveIno = 800001;
    trap::record_inode_path(kVarFsid, kPreserveIno, "/private/var/mobile/preserve-across-miss");
    check(!trap::find_inode_path(kVarFsid, UINT64_MAX, out, sizeof out),
          "find_inode_path returns false on missing inode");
    check(trap::lookup_inode_path(kVarFsid, kPreserveIno, out, sizeof out) &&
              strcmp(out, "/private/var/mobile/preserve-across-miss") == 0,
          "failed fallback walk preserves existing cached object entries");
  }

  rm_rf(root_s);

  // 7. A large or overly deep AppGroup tree cannot starve Data/Application or the
  //    base /private/var/mobile traversal (e.g. Containers/Shared and /private/var/tmp).
  char root2[path::kMax];
  snprintf(root2, sizeof root2, "%s/inocachetest2.XXXXXX", tmp);
  if (!mkdtemp(root2)) {
    perror("mkdtemp");
    return 2;
  }
  std::string root2_s(root2);
  std::string ag_flood = root2_s + "/private/var/mobile/Containers/Shared/AppGroup/FLOOD-UUID";
  std::string ag_deep = root2_s + "/private/var/mobile/Containers/Shared/AppGroup/DEEP-UUID/d5/d6/d7/d8/d9";
  std::string app2_dir = root2_s + "/private/var/mobile/Containers/Data/Application/APP-UUID/Documents";
  std::string var_tmp = root2_s + "/private/var/tmp";
  bool tree2_ok = mkdir_p(ag_flood) && mkdir_p(ag_deep) && mkdir_p(app2_dir) && mkdir_p(var_tmp);
  for (int i = 0; tree2_ok && i < 2500; ++i) {
    char fn[64];
    snprintf(fn, sizeof fn, "/g%05d", i);
    int fd = open((ag_flood + fn).c_str(), O_CREAT | O_WRONLY | O_CLOEXEC, 0644);
    if (fd < 0) {
      tree2_ok = false;
      break;
    }
    close(fd);
  }
  for (int i = 0; tree2_ok && i < 2500; ++i) {
    char fn[64];
    snprintf(fn, sizeof fn, "/z%05d", i);
    int fd = open((ag_deep + fn).c_str(), O_CREAT | O_WRONLY | O_CLOEXEC, 0644);
    if (fd < 0) {
      tree2_ok = false;
      break;
    }
    close(fd);
  }
  std::string app2_file = app2_dir + "/doc.txt";
  std::string tmp_file = var_tmp + "/outside.txt";
  if (tree2_ok) {
    int fd1 = open(app2_file.c_str(), O_CREAT | O_WRONLY | O_CLOEXEC, 0644);
    int fd2 = open(tmp_file.c_str(), O_CREAT | O_WRONLY | O_CLOEXEC, 0644);
    tree2_ok = fd1 >= 0 && fd2 >= 0;
    if (fd1 >= 0) close(fd1);
    if (fd2 >= 0) close(fd2);
  }
  check(tree2_ok, "created large AppGroup budget-isolation tree");
  if (tree2_ok) {
    path::set_root(root2);
    struct stat st_shared{}, st_app2{}, st_tmp{};
    std::string shared_host = root2_s + "/private/var/mobile/Containers/Shared";
    check(lstat(shared_host.c_str(), &st_shared) == 0 && lstat(app2_file.c_str(), &st_app2) == 0 &&
              lstat(tmp_file.c_str(), &st_tmp) == 0,
          "lstat budget-isolation targets");
    check(trap::find_inode_path(kVarFsid, static_cast<uint64_t>(st_app2.st_ino), out, sizeof out) &&
              strcmp(out, "/private/var/mobile/Containers/Data/Application/APP-UUID/Documents/doc.txt") == 0,
          "large AppGroup does not starve Data/Application");
    check(trap::find_inode_path(kVarFsid, static_cast<uint64_t>(st_shared.st_ino), out, sizeof out) &&
              strcmp(out, "/private/var/mobile/Containers/Shared") == 0,
          "large AppGroup does not starve Containers/Shared ancestor");
    check(trap::find_inode_path(kVarFsid, static_cast<uint64_t>(st_tmp.st_ino), out, sizeof out) &&
              strcmp(out, "/private/var/tmp/outside.txt") == 0,
          "large AppGroup does not starve /private/var/tmp outside container");
  }
  rm_rf(root2_s);

  // 8. A stale name may belong to a parent none of the fixed roots reaches. Recover
  // only an immediate sibling on the same volume, even if another file took the name.
  char root3[path::kMax];
  snprintf(root3, sizeof root3, "%s/inocachetest-hint.XXXXXX", tmp);
  if (!mkdtemp(root3)) {
    perror("mkdtemp");
    return 2;
  }
  std::string root3_s(root3);
  const char* old_guest = "/private/var/bookmarks/a/b/c/d/e/f/g/h/i/j/old.txt";
  const char* new_guest = "/private/var/bookmarks/a/b/c/d/e/f/g/h/i/j/renamed.txt";
  const std::string parent = root3_s + "/private/var/bookmarks/a/b/c/d/e/f/g/h/i/j";
  bool hint_ok = mkdir_p(parent + "/nested") && mkdir_p(root3_s + "/private/var/tmp");
  auto touch = [&](const std::string& p) {
    int fd = open(p.c_str(), O_CREAT | O_WRONLY | O_CLOEXEC, 0644);
    if (fd < 0) return false;
    close(fd);
    return true;
  };
  hint_ok = hint_ok && touch(root3_s + old_guest);
  struct stat original{}, nested{}, fallback{};
  hint_ok = hint_ok && lstat((root3_s + old_guest).c_str(), &original) == 0 &&
            rename((root3_s + old_guest).c_str(), (root3_s + new_guest).c_str()) == 0 &&
            touch(root3_s + old_guest) && touch(parent + "/nested/deeper.txt") &&
            lstat((parent + "/nested/deeper.txt").c_str(), &nested) == 0 &&
            touch(root3_s + "/private/var/tmp/fallback.txt") &&
            lstat((root3_s + "/private/var/tmp/fallback.txt").c_str(), &fallback) == 0;
  check(hint_ok, "created renamed sibling and replacement under an unsearched parent");
  if (hint_ok) {
    path::set_root(root3);
    uint64_t ino = static_cast<uint64_t>(original.st_ino);
    check(!trap::find_inode_path(kVarFsid, ino, out, sizeof out),
          "ordinary fallback does not reach renamed file outside fixed roots");
    trap::record_inode_path(kVarFsid, ino, old_guest);
    check(trap::lookup_inode_path(kVarFsid, ino, out, sizeof out) && !strcmp(out, old_guest),
          "cached hint still names the replaced path");
    check(trap::find_inode_path(kVarFsid, ino, out, sizeof out, out) && !strcmp(out, new_guest),
          "stale hint recovers the renamed inode with aliased input and output");
    check(trap::lookup_inode_path(kVarFsid, ino, out, sizeof out) && !strcmp(out, new_guest),
          "renamed sibling refreshes the inode cache");
    check(!trap::find_inode_path(kDevFsid, ino, out, sizeof out, old_guest),
          "stale parent does not resolve an inode on another guest volume");
    check(!trap::find_inode_path(kVarFsid, static_cast<uint64_t>(nested.st_ino), out,
                                 sizeof out, old_guest),
          "stale parent lookup does not recurse into its subdirectories");
    check(!trap::find_inode_path(kVarFsid, ino, out, 2, old_guest),
          "renamed sibling lookup rejects an undersized output buffer");
    check(trap::find_inode_path(kVarFsid, static_cast<uint64_t>(fallback.st_ino), out,
                                sizeof out, "/private/var/missing/old.txt") &&
              !strcmp(out, "/private/var/tmp/fallback.txt"),
          "missing hinted parent preserves the ordinary fallback");
  }
  // 9. File references retained by a Mac application survive the kernel cache.
  // A large Resources directory must not hide the next bundle's executable.
  path::set_root(root3);
  constexpr int32_t kSystem = 0x1000001, kData = 0x1000002, kPreboot = 0x1000003;
  const char* download = "/Users/darwin/Downloads/Books/note.txt";
  const char* editor = "/System/Applications/Utilities/Editor.app";
  const char* browser = "/System/Volumes/Preboot/Cryptexes/App/System/Applications/Browser.app";
  const char* preboot = "/System/Volumes/Preboot";
  const std::string service = std::string(preboot) +
      "/Cryptexes/App/System/Library/CoreServices/Web.app/Contents/MacOS/Web";
  const std::string deep = std::string(preboot) +
      "/Cryptexes/OS/System/Library/Frameworks/Media.framework/Versions/A/Resources/en.lproj/Info.strings";
  const char* extra = "/System/Applications/Extra.app/Contents/Resources/strings.txt";
  bool mac_ok = mkdir_p(root3_s + "/Users/darwin/Downloads/Books") && touch(root3_s + download) &&
                mkdir_p(root3_s + editor + "/Contents/MacOS") &&
                touch(root3_s + editor + "/Contents/MacOS/Editor") &&
                mkdir_p(root3_s + browser + "/Contents/MacOS") &&
                touch(root3_s + browser + "/Contents/MacOS/Browser") &&
                mkdir_p(root3_s + service.substr(0, service.rfind('/'))) && touch(root3_s + service) &&
                mkdir_p(root3_s + deep.substr(0, deep.rfind('/'))) && touch(root3_s + deep) &&
                !symlink((root3_s + "/Users/darwin/Downloads").c_str(), (root3_s + preboot + "/link").c_str()) &&
                mkdir_p(root3_s + "/System/Applications/Extra.app/Contents/Resources") &&
                touch(root3_s + extra);
  check(mac_ok, "created Mac downloads, app and cryptex fixtures");
  if (mac_ok) {
    auto recover = [&](int32_t fsid, const std::string& guest) {
      struct stat st{};
      return lstat((root3_s + guest).c_str(), &st) == 0 &&
             trap::find_inode_path(fsid, st.st_ino, out, sizeof out) && guest == out;
    };
    check(!recover(kSystem, download), "Mac home is not an iOS search root");
    darwin::g_macos_ssv = true;
    save_checks(root3_s + "/Users/darwin/Downloads");
    check(recover(kSystem, download), "cold Mac Downloads bookmark on the device of /");
    // Its physical identity, the Data volume's own fsid (statfs, ATTR_CMNEXT_REALFSID), names
    // it too, cold and from the cache; a System volume file is not reached that way.
    check(recover(kData, download), "cold Mac Downloads bookmark by the Data volume's fsid");
    {
      struct stat dst{};
      char cached[512];
      check(lstat((root3_s + download).c_str(), &dst) == 0 &&
                trap::lookup_inode_path(kData, dst.st_ino, cached, sizeof cached) && std::string(download) == cached &&
                trap::lookup_inode_path(kSystem, dst.st_ino, cached, sizeof cached) && std::string(download) == cached,
            "the cache answers a firmlinked file by either fsid");
      check(trap::identity_matches(kData, (root3_s + download).c_str()) &&
                trap::identity_matches(kSystem, (root3_s + download).c_str()) &&
                !trap::identity_matches(kData, (root3_s + "/System/Library").c_str()),
            "Data's fsid matches firmlinked files only");
    }
    {
      // A stale shared hint under the device of "/" (another process cached and dropped a
      // second name) leaves this process's own entry reachable by the Data volume's fsid.
      constexpr uint64_t kLibIno = 860001;
      const char* lib = "/Users/darwin/Library/Containers/a/b/deep-note.txt";
      trap::record_inode_path(kSystem, kLibIno, lib);
      pid_t hint = fork();
      if (hint == 0) {
        trap::note_inode_path(kSystem, kLibIno, "/Users/darwin/Library/gone-second-link");
        _exit(0);
      }
      int hint_status = 0;
      check(hint > 0 && waitpid(hint, &hint_status, 0) == hint && WIFEXITED(hint_status) &&
                WEXITSTATUS(hint_status) == 0,
            "stale Mac hint child exited cleanly");
      char local[512];
      check(trap::lookup_local_inode_path(kData, kLibIno, local, sizeof local) && strcmp(local, lib) == 0,
            "the local fallback answers the Data volume's fsid beside a stale shared hint");
      trap::record_inode_path(kSystem, kLibIno + 1, "/System/Library/not-firmlinked");
      check(!trap::lookup_local_inode_path(kData, kLibIno + 1, local, sizeof local),
            "the local fallback keeps Data's fsid to firmlinked paths");
      // Another process moves the file within ~/Library and records the new name: a lookup by
      // Data's fsid takes that shared entry over this process's own older one.
      constexpr uint64_t kMovedIno = 860101;
      const char* before = "/Users/darwin/Library/Containers/a/before.txt";
      const char* after = "/Users/darwin/Library/Containers/b/after.txt";
      trap::record_inode_path(kSystem, kMovedIno, before);
      pid_t mover = fork();
      if (mover == 0) {
        trap::record_inode_path(kSystem, kMovedIno, after);
        _exit(0);
      }
      int mover_status = 0;
      check(mover > 0 && waitpid(mover, &mover_status, 0) == mover && WIFEXITED(mover_status) &&
                WEXITSTATUS(mover_status) == 0,
            "moving child exited cleanly");
      check(trap::lookup_inode_path(kData, kMovedIno, local, sizeof local) && strcmp(local, after) == 0,
            "a lookup by Data's fsid takes the shared moved name over the local older one");
    }
    // macOS joins the System and Data volumes into one tree: "/" and the firmlinked trees on
    // Data report one device, and /Users has its parent at that device's object 2, "/".
    // Finder walks up to it from the home folder; on Data's own device, object 2 would be
    // /System/Volumes/Data, which has no darwin in it. statfs still names Data (mount_of).
    check(trap::volume_dev((root3_s + "/private/var/folders").c_str()) == kSystem &&
              trap::volume_dev((root3_s + "/Users/darwin").c_str()) == kSystem &&
              trap::volume_dev((root3_s + "/Users").c_str()) == trap::volume_dev(root3_s.c_str()),
          "the Mac home folder shares the device of /");
    check(trap::volume_dev((root3_s + "/System/Volumes/Data").c_str()) == kData &&
              trap::volume_dev((root3_s + "/Users2").c_str()) == kSystem &&
              trap::volume_dev((root3_s + "/System/Library").c_str()) == kSystem,
          "the Data mount stays its own volume, lookalikes and system paths stay on /");
    check(recover(kSystem, editor) && recover(kSystem, std::string(editor) + "/Contents/MacOS/Editor"),
          "cold references to a Mac utility and its executable");
    check(!recover(kData, std::string(editor) + "/Contents/MacOS/Editor"),
          "a System volume file is not found by the Data volume's fsid");
    // Allow the root directory to open, but not its children. An interrupted
    // scan must not poison the shared index for a caller with more descriptors.
    auto limited_child = [&](bool expected) {
      pid_t child = fork();
      if (child == 0) {
        int fd = open("/dev/null", O_RDONLY);
        struct rlimit limit{};
        if (fd < 0 || getrlimit(RLIMIT_NOFILE, &limit)) _exit(2);
        close(fd);
        limit.rlim_cur = static_cast<rlim_t>(fd + 1);
        if (setrlimit(RLIMIT_NOFILE, &limit)) _exit(2);
        _exit(recover(kPreboot, deep) == expected ? 0 : 1);
      }
      int st;
      return child > 0 && waitpid(child, &st, 0) == child && WIFEXITED(st) && !WEXITSTATUS(st);
    };
    check(limited_child(false), "short of descriptors during a cold Preboot scan");
    check(recover(kPreboot, browser) && recover(kPreboot, std::string(browser) + "/Contents/MacOS/Browser"),
          "cold references to an app on the Preboot volume");
    check(limited_child(true), "the next child can use the complete Preboot index without scanning");
    check(!recover(kSystem, browser) && !recover(kPreboot, download), "Mac lookup stays on the requested volume");
    check(!recover(kSystem, extra), "bundle walk skips Resources");
    check(recover(kPreboot, std::string(preboot) + "/Cryptexes/App/System") && recover(kPreboot, service),
          "cold Preboot ancestors and apps outside Applications");
    check(recover(kPreboot, deep), "cold reference deep in an OS cryptex bundle");
    struct stat target{};
    check(recover(kPreboot, std::string(preboot) + "/link") &&
              !lstat((root3_s + download).c_str(), &target) &&
              !trap::find_inode_path(kPreboot, target.st_ino, out, sizeof out),
          "the Preboot index names symlinks without following them");
    struct stat prior{};
    check(!lstat((root3_s + deep).c_str(), &prior) &&
              !trap::find_inode_path(kPreboot, prior.st_ino, out, deep.size()),
          "Preboot lookup rejects a buffer without space for the terminator");
    check(!rename((root3_s + deep).c_str(), (root3_s + deep + ".old").c_str()) && touch(root3_s + deep) &&
              !trap::find_inode_path(kPreboot, prior.st_ino, out, sizeof out),
          "the Preboot index never returns a replacement under a stale name");
    darwin::g_macos_ssv = false;
  }
  rm_rf(root3_s);
  if (failures) {
    fprintf(stderr, "%d failure(s)\n", failures);
    return 1;
  }
  printf("inocachetest: ok\n");
  return 0;
}
