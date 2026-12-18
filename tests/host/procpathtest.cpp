// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of canonical executable path storage in the process table (proc::record_exec_image,
// proc::path_of, proc::image_of, proc::info_of_pid): symlinks such as /var -> private/var and
// relative paths must resolve to the same canonical guest path that dyld receives.
//   scripts/test-host.sh
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#include "../../kernel/darwin.h"
#include "../../kernel/path.h"
#include "../../kernel/proc.h"
#include "../../kernel/shm.h"
#include "../../kernel/vm.h"

namespace idroid {
uint32_t g_log_mask = 0;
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

namespace idroid::trap {
bool copy_in(void* dst, uint64_t src, size_t n) {
  if (!vm::range_in_guest(src, n)) return false;
  iovec local{dst, n}, remote{reinterpret_cast<void*>(src), n};
  return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(n);
}
}  // namespace idroid::trap

using namespace idroid;

static int failures = 0;

static void check_str(const char* what, const char* got, const char* want) {
  if (strcmp(got, want) != 0) {
    printf("FAIL %s: got '%s', want '%s'\n", what, got, want);
    ++failures;
  } else {
    printf("ok   %s\n", what);
  }
}

static void check(const char* what, bool ok) {
  if (!ok) {
    printf("FAIL %s\n", what);
    ++failures;
  } else {
    printf("ok   %s\n", what);
  }
}

int main() {
  const char* tmp = getenv("TMPDIR");
  if (!tmp || !*tmp) tmp = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  char root[path::kMax];
  snprintf(root, sizeof root, "%s/procpathtest.XXXXXX", tmp);
  if (!mkdtemp(root)) {
    perror("mkdtemp");
    return 2;
  }

  auto mk = [&](const char* rel) {
    std::string p = std::string(root) + rel;
    if (mkdir(p.c_str(), 0755) != 0) {
      perror(p.c_str());
      exit(2);
    }
  };
  mk("/private");
  mk("/private/var");
  mk("/private/var/containers");
  mk("/private/var/containers/Bundle");
  mk("/private/var/containers/Bundle/Application");
  mk("/private/var/containers/Bundle/Application/UUID-1");
  mk("/private/var/containers/Bundle/Application/UUID-1/Demo.app");
  mk("/usr");
  mk("/usr/bin");

  const std::string bin_host =
      std::string(root) + "/private/var/containers/Bundle/Application/UUID-1/Demo.app/Demo";
  int fd = open(bin_host.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0755);
  if (fd < 0 || write(fd, "bin", 3) != 3) {
    perror("create demo binary");
    return 2;
  }
  close(fd);

  const std::string var_link = std::string(root) + "/var";
  const std::string alias_link = std::string(root) + "/usr/bin/demo-alias";
  const std::string loop_a = std::string(root) + "/loop_a";
  const std::string loop_b = std::string(root) + "/loop_b";
  if (symlink("private/var", var_link.c_str()) != 0 ||
      symlink("/var/containers/Bundle/Application/UUID-1/Demo.app/Demo", alias_link.c_str()) != 0 ||
      symlink("loop_b", loop_a.c_str()) != 0 || symlink("loop_a", loop_b.c_str()) != 0) {
    perror("symlink");
    return 2;
  }

  struct rlimit rl{};
  bool have_private_fd = false;
  if (getrlimit(RLIMIT_NOFILE, &rl) == 0) {
    if (rl.rlim_cur <= 2048 && (rl.rlim_max == RLIM_INFINITY || rl.rlim_max > 2048)) {
      rl.rlim_cur = 4096;
      if (rl.rlim_max != RLIM_INFINITY && rl.rlim_cur > rl.rlim_max) rl.rlim_cur = rl.rlim_max;
      setrlimit(RLIMIT_NOFILE, &rl);
    }
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0)
      have_private_fd = (rl.rlim_cur == RLIM_INFINITY || rl.rlim_cur > 2048);
  }

  shm::init();
  path::set_root(root);
  proc::init_first(100);

  const char* want = "/private/var/containers/Bundle/Application/UUID-1/Demo.app/Demo";
  char canonical[path::kMax] = {};
  char got_path[path::kMax] = {};
  char img_path[path::kMax] = {};
  proc::ExecImage img{};
  proc::Info info{};

  // 1. /var symlink prefix resolves to /private/var (matching dyld executable_path and XNU vn_getpath).
  proc::record_exec_image("/var/containers/Bundle/Application/UUID-1/Demo.app/Demo", canonical, sizeof canonical);
  check_str("var symlink canonical_out", canonical, want);
  check("path_of after /var exec", proc::path_of(100, got_path, sizeof got_path));
  check_str("path_of returns /private/var", got_path, want);
  check("info_of_pid after /var exec", proc::info_of_pid(100, &info));
  check_str("comm after /var exec", info.comm, "Demo");
  check("image_of after /var exec", proc::image_of(100, img_path, sizeof img_path, &img));
  check_str("image_of path returns /private/var", img_path, want);
  check("image_of records executable inode", img.ino != 0);
  if (have_private_fd)
    check("image_of holds open executable fd", img.fd >= 0 && proc::is_image_fd(img.fd));

  // 2. Chained symlink whose basename differs from target resolves both path and comm to target.
  canonical[0] = 0;
  proc::record_exec_image("/usr/bin/demo-alias", canonical, sizeof canonical);
  check_str("chained symlink canonical_out", canonical, want);
  check("path_of after alias exec", proc::path_of(100, got_path, sizeof got_path));
  check_str("path_of resolves alias target", got_path, want);
  check("info_of_pid after alias exec", proc::info_of_pid(100, &info));
  check_str("comm matches resolved target basename", info.comm, "Demo");

  // 3. Relative path with .. and . resolves against cwd to canonical absolute path.
  check("chdir into /var bundle dir", path::chdir("/var/containers/Bundle/Application/UUID-1/Demo.app") == 0);
  canonical[0] = 0;
  proc::record_exec_image("../Demo.app/./Demo", canonical, sizeof canonical);
  check_str("relative path canonical_out", canonical, want);
  check("path_of after relative exec", proc::path_of(100, got_path, sizeof got_path));
  check_str("path_of resolves relative path", got_path, want);

  // 4. Missing leaf under a symlinked prefix still canonicalizes the prefix and leaves no open image fd.
  proc::record_exec_image("/var/missing/tool", canonical, sizeof canonical);
  check_str("missing leaf canonicalizes prefix", canonical, "/private/var/missing/tool");
  check("image_of missing leaf", proc::image_of(100, img_path, sizeof img_path, &img));
  check_str("path_of missing leaf", img_path, "/private/var/missing/tool");
  check("missing leaf leaves no image fd", img.fd == -1 && img.ino == 0);

  // 5. Symlink loop (path::resolve error) falls back cleanly to the caller path without crashing.
  proc::record_exec_image("/loop_a", canonical, sizeof canonical);
  check_str("ELOOP fallback canonical_out", canonical, "/loop_a");
  check("path_of ELOOP fallback", proc::path_of(100, got_path, sizeof got_path));
  check_str("path_of preserves caller path on ELOOP", got_path, "/loop_a");

  // 6. Canonical expansion crossing the 512-byte boundary (/var -> /private/var) must not truncate.
  std::string long_rel = "/private/var";
  std::string long_dirs[10];
  for (int i = 0; i < 10; ++i) {
    char seg[64];
    snprintf(seg, sizeof seg, "/seg%d_0123456789abcdef0123456789abcdef0123456789", i);
    long_rel += seg;
    long_dirs[i] = long_rel;
    mk(long_rel.c_str());
  }
  const std::string long_leaf = "/long_exec_target_01234";
  const std::string long_want = long_rel + long_leaf;
  const std::string long_var = "/var" + long_want.substr(12);  // strip "/private/var"
  const std::string long_host = std::string(root) + long_want;
  fd = open(long_host.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0755);
  if (fd < 0 || write(fd, "bin", 3) != 3) {
    perror("create long binary");
    return 2;
  }
  close(fd);
  check("long /var path fits under 512 while canonical exceeds 512",
        long_var.size() < 512 && long_want.size() > 512);
  proc::record_exec_image(long_var.c_str(), canonical, sizeof canonical);
  check_str("long path canonical_out untruncated", canonical, long_want.c_str());
  check("path_of long canonical path", proc::path_of(100, got_path, sizeof got_path));
  check_str("path_of long canonical path untruncated", got_path, long_want.c_str());
  check("image_of long canonical path", proc::image_of(100, img_path, sizeof img_path, &img));
  check_str("image_of long canonical path untruncated", img_path, long_want.c_str());
  check("image_of long canonical path records inode", img.ino != 0);

  // Concurrent container reassignment: every snapshot from proc::self_container() must be a
  // complete published path (never a torn intermediate buffer).
  {
    const char* path_a =
        "/private/var/mobile/Containers/Data/Application/11111111-1111-1111-1111-111111111111";
    const char* path_b =
        "/private/var/mobile/Containers/Data/Application/22222222-2222-2222-2222-222222222222";
    check("set_container initial path_a", proc::set_container(0, path_a));
    std::atomic<bool> stop{false};
    std::atomic<int> torn{0};
    std::thread writer([&] {
      for (int i = 0; i < 20000; ++i) {
        proc::set_container(0, (i & 1) ? path_b : path_a);
      }
      stop.store(true, std::memory_order_release);
    });
    char snap[512];
    int reads = 0;
    while (!stop.load(std::memory_order_acquire) || reads < 1000) {
      if (!proc::self_container(snap, sizeof snap) ||
          (strcmp(snap, path_a) != 0 && strcmp(snap, path_b) != 0)) {
        torn.fetch_add(1, std::memory_order_relaxed);
      }
      ++reads;
    }
    writer.join();
    check("concurrent self_container snapshots never observe torn paths", torn.load() == 0);
    check("clearing container resets has_container",
          proc::set_container(0, "") && !proc::has_container() &&
              !proc::self_container(snap, sizeof snap));

    // Shared sandbox_bypass state reflects exec-time policy and stays independent of disk edits.
    check("sandbox_bypass defaults false", !proc::sandbox_bypass_of_pid(100));
    proc::set_sandbox_bypass(true);
    check("sandbox_bypass reflects published true state", proc::sandbox_bypass_of_pid(100));
    proc::set_sandbox_bypass(false);
    check("sandbox_bypass reflects updated false state", !proc::sandbox_bypass_of_pid(100));
    check("sandbox_bypass_of_pid returns false for unknown pid", !proc::sandbox_bypass_of_pid(99999));
  }

  // 7. posix_spawn path resolution with PSFA_CHDIR and guest bounds checks.
  {
    char hpath[path::kMax] = {};
    char spath[path::kMax] = {};
    check("chdir back to / for spawn tests", path::chdir("/") == 0);

    // _posix_spawnattr size, guest-range, and copy_in checks.
    uint8_t attr_buf[16] = {};
    uint32_t proc_type = 0x100;
    check("attr_size 0 ignores attr pointer",
          proc::read_spawn_attr(0x1000, 0, attr_buf, proc_type) == 0 && proc_type == 0);
    check("attr_size below 16 returns EINVAL",
          proc::read_spawn_attr(vm::kGuestLo, 8, attr_buf, proc_type) == darwin::EINVAL_);
    check("null attr with nonzero size returns EFAULT",
          proc::read_spawn_attr(0, 16, attr_buf, proc_type) == darwin::EFAULT_);
    check("out-of-guest attr returns EFAULT",
          proc::read_spawn_attr(0x1000, 16, attr_buf, proc_type) == darwin::EFAULT_);

    // Out-of-guest-range and malformed file_actions fail cleanly without dereferencing.
    check("out-of-guest fa returns EFAULT",
          proc::resolve_spawn_path("./Demo", 0x1000, 1048, hpath, spath) == darwin::EFAULT_);
    check("null fa with nonzero size returns EFAULT",
          proc::resolve_spawn_path("./Demo", 0, 1048, hpath, spath) == darwin::EFAULT_);
    check("fa_size below header returns EINVAL",
          proc::resolve_spawn_path("./Demo", vm::kGuestLo, 4, hpath, spath) == darwin::EINVAL_);
    check("fa_size 0 ignores fa pointer",
          proc::resolve_spawn_path("/var/containers/Bundle/Application/UUID-1/Demo.app/Demo",
                                   0x1000, 0, hpath, spath) == 0 &&
              strcmp(spath, want) == 0);

    // Allocate 2 pages inside guest reservation: first readable, second PROT_NONE guard page.
    void* fa_mem = nullptr;
    const size_t fa_map_len = 2 * vm::kPage;
    const uint64_t hints[] = {vm::kGuestLo, 0x200000000ull, 0x300000000ull, 0x400000000ull};
    for (uint64_t hint : hints) {
      void* p = mmap(reinterpret_cast<void*>(hint), fa_map_len, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      if (p == MAP_FAILED) continue;
      if (vm::range_in_guest(reinterpret_cast<uint64_t>(p), fa_map_len)) {
        fa_mem = p;
        break;
      }
      munmap(p, fa_map_len);
    }
    check("allocate guest-range file_actions buffer", fa_mem != nullptr);
    if (fa_mem) {
      auto* fa_bytes = static_cast<uint8_t*>(fa_mem);
      const uint64_t fa_addr = reinterpret_cast<uint64_t>(fa_mem);
      const uint64_t guard_addr = fa_addr + vm::kPage;
      check("protect adjacent guard page PROT_NONE",
            mprotect(reinterpret_cast<void*>(guard_addr), vm::kPage, PROT_NONE) == 0);

      // PROT_NONE pages inside the guest address range fail with EFAULT rather than crashing.
      check("PROT_NONE attr returns EFAULT",
            proc::read_spawn_attr(guard_addr, 16, attr_buf, proc_type) == darwin::EFAULT_);
      check("short spawn attr does not read across the guard page",
            proc::read_spawn_attr(guard_addr - 16, 16, attr_buf, proc_type) == 0 && proc_type == 0);
      check("spawn type crossing the guard page returns EFAULT",
            proc::read_spawn_attr(guard_addr - 38, 40, attr_buf, proc_type) == darwin::EFAULT_);
      check("PROT_NONE fa header returns EFAULT",
            proc::resolve_spawn_path("./Demo", guard_addr, 8 + 1040, hpath, spath) == darwin::EFAULT_);
      {
        const uint64_t edge_fa = guard_addr - 8;
        int one = 1;
        memcpy(reinterpret_cast<void*>(edge_fa), &one, 4);
        memcpy(reinterpret_cast<void*>(edge_fa + 4), &one, 4);
        check("fa actions spilling into PROT_NONE page return EFAULT",
              proc::resolve_spawn_path("./Demo", edge_fa, 8 + 1040, hpath, spath) == darwin::EFAULT_);
      }

      memset(fa_bytes, 0, 16);
      short want_flags = 0x40;
      memcpy(fa_bytes, &want_flags, 2);
      check("valid guest attr copies prefix",
            proc::read_spawn_attr(fa_addr, 16, attr_buf, proc_type) == 0 &&
                memcmp(attr_buf, &want_flags, 2) == 0);
      uint32_t app_type = 0x1201;
      memcpy(fa_bytes + 36, &app_type, sizeof app_type);
      check("spawn attr masks psa_apptype and retains flags",
            proc::read_spawn_attr(fa_addr, 40, attr_buf, proc_type) == 0 && proc_type == 0x200 &&
                memcmp(attr_buf, &want_flags, 2) == 0);
      check("an incomplete psa_apptype leaves the inherited type alone",
            proc::read_spawn_attr(fa_addr, 39, attr_buf, proc_type) == 0 && proc_type == 0);
      auto set_hdr = [&](int count) {
        memset(fa_bytes, 0, vm::kPage);
        memcpy(fa_bytes, &count, 4);
        memcpy(fa_bytes + 4, &count, 4);
      };
      auto set_chdir = [&](int idx, const char* dir) {
        uint8_t* act = fa_bytes + 8 + static_cast<size_t>(idx) * 1040;
        int type = 5;
        memcpy(act, &type, 4);
        snprintf(reinterpret_cast<char*>(act + 8), 1024, "%s", dir);
      };

      // Corrupt counts and partial guest-range overlap fail safely.
      set_hdr(2);
      check("count exceeding fa_size returns EINVAL",
            proc::resolve_spawn_path("./Demo", fa_addr, 8 + 1040, hpath, spath) == darwin::EINVAL_);
      set_hdr(-1);
      check("negative count returns EINVAL",
            proc::resolve_spawn_path("./Demo", fa_addr, 8 + 1040, hpath, spath) == darwin::EINVAL_);
      set_hdr(1);
      set_chdir(0, "/var/containers/Bundle/Application/UUID-1/Demo.app");
      const uint64_t saved_hi = vm::g_guest_hi;
      vm::g_guest_hi = fa_addr + 16;
      check("action crossing guest_hi returns EFAULT",
            proc::resolve_spawn_path("./Demo", fa_addr, 8 + 1040, hpath, spath) == darwin::EFAULT_);
      vm::g_guest_hi = saved_hi;

      // Action counts above the 256-action limit fail explicitly rather than skipping tail actions.
      {
        const size_t big_sz = 8 + 257 * 1040;
        const size_t big_map = (big_sz + vm::kPage - 1) & ~(vm::kPage - 1);
        void* big = nullptr;
        for (uint64_t hint : {0x280000000ull, 0x380000000ull, 0x480000000ull}) {
          void* p = mmap(reinterpret_cast<void*>(hint), big_map, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
          if (p == MAP_FAILED) continue;
          if (vm::range_in_guest(reinterpret_cast<uint64_t>(p), big_map)) {
            big = p;
            break;
          }
          munmap(p, big_map);
        }
        check("allocate >256-action buffer", big != nullptr);
        if (big) {
          auto* b = static_cast<uint8_t*>(big);
          int count = 257;
          memcpy(b, &count, 4);
          memcpy(b + 4, &count, 4);
          int fchdir_type = 6;
          memcpy(b + 8 + 256 * 1040, &fchdir_type, 4);
          check("257 actions with tail FCHDIR returns EINVAL",
                proc::resolve_spawn_path("./Demo", reinterpret_cast<uint64_t>(big), big_sz,
                                         hpath, spath) == darwin::EINVAL_);
          munmap(big, big_map);
        }
      }

      // Relative gpath with PSFA_CHDIR resolves in the child's target directory even when absent in parent cwd.
      set_hdr(1);
      set_chdir(0, "/var/containers/Bundle/Application/UUID-1/Demo.app");
      std::vector<uint8_t> snap;
      check("relative spawn with CHDIR resolves target",
            proc::resolve_spawn_path("./Demo", fa_addr, 8 + 1040, hpath, spath, &snap) == 0);
      check("relative spawn with CHDIR returns action snapshot", snap.size() == 1040);
      check_str("relative spawn with CHDIR canonical path", spath, want);
      check("relative spawn with CHDIR host binary is executable", access(hpath, X_OK) == 0);

      // Chained relative PSFA_CHDIR actions resolve sequentially against the prior cwd,
      // and a later absolute PSFA_CHDIR overrides an earlier relative one alongside non-CHDIR actions.
      check("chdir into /var for chained CHDIR test", path::chdir("/var") == 0);
      set_hdr(2);
      set_chdir(0, "containers/Bundle");
      set_chdir(1, "Application/UUID-1/Demo.app");
      check("chained relative CHDIR resolves target",
            proc::resolve_spawn_path("Demo", fa_addr, 8 + 2 * 1040, hpath, spath) == 0);
      check_str("chained relative CHDIR canonical path", spath, want);
      set_hdr(3);
      {
        int close_type = 1;
        memcpy(fa_bytes + 8, &close_type, 4);
      }
      set_chdir(1, "containers");
      set_chdir(2, "/var/containers/Bundle/Application/UUID-1/Demo.app");
      check("mixed actions with absolute CHDIR override resolve target",
            proc::resolve_spawn_path("./Demo", fa_addr, 8 + 3 * 1040, hpath, spath) == 0);
      check_str("mixed actions absolute CHDIR canonical path", spath, want);
      check("chdir back to / after chained CHDIR test", path::chdir("/") == 0);

      // Per-thread __pthread_chdir is used as the initial base for relative PSFA_CHDIR.
      check("per-thread chdir into /var/containers/Bundle",
            path::chdir("/var/containers/Bundle", true) == 0);
      set_hdr(1);
      set_chdir(0, "Application/UUID-1/Demo.app");
      check("per-thread cwd + relative CHDIR resolves target",
            proc::resolve_spawn_path("./Demo", fa_addr, 8 + 1040, hpath, spath) == 0);
      check_str("per-thread cwd + relative CHDIR canonical path", spath, want);
      path::thread_cwd_clear();

      // Unsupported PSFA_FCHDIR fails explicitly instead of resolving in the wrong directory.
      set_hdr(1);
      {
        int fchdir_type = 6;
        memcpy(fa_bytes + 8, &fchdir_type, 4);
      }
      check("PSFA_FCHDIR returns ENOTSUP",
            proc::resolve_spawn_path("./Demo", fa_addr, 8 + 1040, hpath, spath) == darwin::ENOTSUP_);

      // Invalid PSFA_CHDIR targets fail with matching Darwin errnos before resolving gpath.
      set_hdr(1);
      set_chdir(0, "");
      check("empty CHDIR path returns ENOENT",
            proc::resolve_spawn_path("./Demo", fa_addr, 8 + 1040, hpath, spath) == darwin::ENOENT_);
      set_hdr(1);
      set_chdir(0, "/no/such/dir");
      check("CHDIR to missing dir returns ENOENT",
            proc::resolve_spawn_path("./Demo", fa_addr, 8 + 1040, hpath, spath) == darwin::ENOENT_);
      check("absolute spawn with missing CHDIR also returns ENOENT",
            proc::resolve_spawn_path("/var/containers/Bundle/Application/UUID-1/Demo.app/Demo",
                                     fa_addr, 8 + 1040, hpath, spath) == darwin::ENOENT_);
      set_hdr(1);
      set_chdir(0, "/var/containers/Bundle/Application/UUID-1/Demo.app/Demo");
      check("CHDIR to regular file returns ENOTDIR",
            proc::resolve_spawn_path("./Demo", fa_addr, 8 + 1040, hpath, spath) == darwin::ENOTDIR_);
      check("empty gpath still reports ENOTDIR from bad CHDIR",
            proc::resolve_spawn_path("", fa_addr, 8 + 1040, hpath, spath) == darwin::ENOTDIR_);
      set_hdr(1);
      {
        uint8_t* act = fa_bytes + 8;
        int type = 5;
        memcpy(act, &type, 4);
        memset(act + 8, 'a', 1024);
      }
      check("unterminated CHDIR path returns ENAMETOOLONG",
            proc::resolve_spawn_path("./Demo", fa_addr, 8 + 1040, hpath, spath) == darwin::ENAMETOOLONG_);
      set_hdr(1);
      {
        uint8_t* act = fa_bytes + 8;
        int type = 0;
        memcpy(act, &type, 4);
        memset(act + 14, 'a', 1026);
      }
      check("unterminated OPEN path returns ENAMETOOLONG",
            proc::resolve_spawn_path("./Demo", fa_addr, 8 + 1040, hpath, spath) == darwin::ENAMETOOLONG_);

      munmap(fa_mem, fa_map_len);
    }
  }

  // Direct cleanup without shelling out through system().
  unlink(long_host.c_str());
  for (int i = 9; i >= 0; --i) rmdir((std::string(root) + long_dirs[i]).c_str());
  unlink(loop_b.c_str());
  unlink(loop_a.c_str());
  unlink(alias_link.c_str());
  unlink(var_link.c_str());
  unlink(bin_host.c_str());
  const char* dirs[] = {
      "/usr/bin",
      "/usr",
      "/private/var/containers/Bundle/Application/UUID-1/Demo.app",
      "/private/var/containers/Bundle/Application/UUID-1",
      "/private/var/containers/Bundle/Application",
      "/private/var/containers/Bundle",
      "/private/var/containers",
      "/private/var",
      "/private",
      "",
  };
  for (const char* rel : dirs) rmdir((std::string(root) + rel).c_str());

  printf(failures ? "FAILED\n" : "done\n");
  return failures != 0;
}
