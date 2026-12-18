# SPDX-License-Identifier: GPL-3.0-or-later

"""Exercise the actual pidfd guards/file-action bodies with real Linux descriptors.

The surrounding IPC/network/path services are stubs. This is not a firmware,
full guest exec, or Android lifecycle test; the production guard and action
bodies are extracted unchanged rather than reimplemented in the fixture.
"""
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]


def function(text, signature):
    start = text.index(signature)
    brace = text.index("{", start)
    end, depth = brace + 1, 1
    while depth:
        depth += (text[end] == "{") - (text[end] == "}")
        end += 1
    return text[start:end]


@unittest.skipUnless(sys.platform.startswith("linux"), "requires Linux pidfds")
class GpuHostPidfdTest(unittest.TestCase):
    def test_guest_descriptor_lifecycle(self):
        compiler = shutil.which("c++")
        if not compiler:
            self.skipTest("requires a host C++ compiler")
        gpu = (ROOT / "kernel/gpu.cpp").read_text()
        bsd = (ROOT / "kernel/bsd.cpp").read_text()
        info = (ROOT / "kernel/bsd_proc.cpp").read_text()
        proc = (ROOT / "kernel/proc.cpp").read_text()
        setup = gpu[gpu.index("    const int pfd = pidfd::open(peer.pid);"):]
        setup = setup[:setup.index("\n  }\n  ::close(fd);")]
        spawn = proc[proc.index("  // File actions ("):proc.index("  if (flags & 0x400)")]
        start = bsd.index("Sys bsd(Ctx& c,")
        front = bsd[start:bsd.index("  switch (n) {", start)]
        front = front.replace("Sys bsd(Ctx& c,", "Sys bsd_front(Ctx& c,", 1) + "  return Sys::ok();\n}\n"
        source = r'''
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <string>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>
#include "kernel/lock.h"
#include "kernel/fileport.h"
#include "kernel/pidfd.h"
#include "kernel/darwin.h"
#include "kernel/gen/trap_names.inc"
using namespace idroid::gen;
namespace idroid {
uint32_t g_log_mask = 0;
void logf(const char*, ...) {}
namespace gpu {
bool g_present = true;
std::string g_host = "@pidfd-fixture";
int g_host_pidfd = -1;
pid_t g_host_pid = -1;
''' + function(gpu, "bool is_host_pidfd(") + "\n" + function(gpu, "bool has_host(") + r'''
void adopt_peer(pid_t pid) { ucred peer{}; peer.pid = g_host_pid = pid;
''' + setup + r'''
}
}
namespace fileport { bool is_endpoint(int) { return false; } bool is_internal_fd(int) { return false; } }
namespace kevent { bool is_internal_fd(int) { return false; } void fd_gone(int) {} void fd_duplicated(int, int) {} }
namespace wifi { bool is_internal_fd(int) { return false; } }
namespace path {
constexpr size_t kMax = 4096;
int resolutions = 0;
int resolve(const char*, bool, char*) { ++resolutions; return -1; }
bool has_nofollow_prefix(const char*) { return false; }
int chdir(const char* p) { return ::chdir(p); }
const char* process_cwd() { return "."; }
}
namespace darwin { int open_flags_to_linux(int flags, const char*) { return flags; } }
namespace proc { namespace d = idroid::darwin; bool is_image_fd(int) { return false; } void set_cwd(const char*) {} }
namespace trap {
namespace d = idroid::darwin;
struct Ctx {};
struct Sys { int err; static Sys ok() { return {0}; } static Sys fail(int e) { return {e}; } };
bool is_open_receiver(int) { return false; }
bool net_is_internal_fd(int) { return false; }
void net_fd_closed(int) {}
void necp_duplicated(int, int) {}
int spawn_open(const char*, int, unsigned) { std::abort(); }
Lock g_open_lock, fd_slots[256];
std::vector<int> g_pending_opens;
''' + function(bsd, "Lock& fd_slot(int fd) {") + "\ntemplate<class F>\n" + function(bsd, "int change_fd(") + "\n" + function(bsd, "int close_guest_slot(") + "\n" + function(bsd, "int replace_guest_slot(") + "\n" + function(bsd, "static bool takes_fd(") + "\n" + front + "\n" + function(info, "bool is_hidden_fd(") + r'''
}
namespace proc {
void file_actions(uint64_t fa, bool setexec, unsigned flags) {
  // The fixture supplies valid copied actions; production validates these before fork.
  std::vector<uint8_t> fa_actions;
  if (fa) {
    const auto* bytes = reinterpret_cast<const uint8_t*>(fa);
    int count; std::memcpy(&count, bytes + 4, sizeof count);
    assert(count >= 0 && count <= 256);
    fa_actions.assign(bytes + 8, bytes + 8 + static_cast<size_t>(count) * 1040);
  }
''' + spawn + r'''
}
}
}
using namespace idroid;
static bool check(bool good, const char* message) {
  if (!good) std::fprintf(stderr, "FAIL %s\n", message);
  return good;
}
static bool rejected(int result) { return result == -1 && errno == EBADF; }
static void action(int type, int fd, int destination, bool setexec = false) {
  alignas(8) unsigned char fa[1048]{};
  int one = 1;
  std::memcpy(fa + 4, &one, 4);
  std::memcpy(fa + 8, &type, 4);
  std::memcpy(fa + 12, &fd, 4);
  std::memcpy(fa + 16, &destination, 4);
  proc::file_actions(reinterpret_cast<uint64_t>(fa), setexec, 0);
}
struct Host {
  pid_t pid;
  int stop;
  ~Host() { ::close(stop); int status; while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {} }
};
int main() {
  alarm(15);
  {
    int stop[2]; assert(pipe(stop) == 0);
    pid_t pid = fork(); assert(pid >= 0);
    if (!pid) { ::close(stop[1]); char c; while (read(stop[0], &c, 1) < 0 && errno == EINTR) {} _exit(0); }
    ::close(stop[0]); Host host{pid, stop[1]};
    gpu::g_host_pid = pid;
    if (!check(gpu::has_host(), "PID fallback observes a live host")) return 1;
  }
  if (!check(!gpu::has_host(), "PID fallback observes a reaped host")) return 1;
  puts("host PID fallback: live and reaped passed");
  int probe = pidfd::open(getpid());
  if (probe < 0) {
    if (errno == ENOSYS || errno == EPERM || errno == EACCES) {
      puts("SKIP private host pidfd: pidfd_open unavailable or denied");
      return 77;
    }
    std::perror("pidfd_open capability probe");
    return 1;
  }
  assert(::close(probe) == 0);
  rlimit limit{};
  assert(getrlimit(RLIMIT_NOFILE, &limit) == 0);
  const rlim_t want = limit.rlim_max < 4096 ? limit.rlim_max : 4096;
  if (limit.rlim_cur < want) {
    limit.rlim_cur = want;
    if (setrlimit(RLIMIT_NOFILE, &limit) < 0 && errno != EPERM && errno != EACCES) {
      std::perror("setrlimit capability probe");
      return 1;
    }
    assert(getrlimit(RLIMIT_NOFILE, &limit) == 0);
  }
  if (limit.rlim_cur <= static_cast<rlim_t>(fileport::kPrivate + 1)) {
    puts("SKIP private host pidfd: descriptor limit leaves no room for both private descriptors");
    return 77;
  }
  int stop[2]; assert(pipe(stop) == 0);
  pid_t pid = fork(); assert(pid >= 0);
  if (!pid) { ::close(stop[1]); char c; while (read(stop[0], &c, 1) < 0 && errno == EINTR) {} _exit(0); }
  ::close(stop[0]); Host host{pid, stop[1]};
  gpu::adopt_peer(pid);
  int fd = gpu::g_host_pidfd;
  assert(fd >= fileport::kPrivate && gpu::has_host());
  if (!check(rejected(trap::close_guest_slot(fd)) && gpu::has_host(), "guest close must preserve the host pidfd")) return 1;
  int normal = open("/dev/null", O_RDWR | O_CLOEXEC); assert(normal >= 0);
  if (!check(rejected(trap::replace_guest_slot(normal, fd, 0)), "dup2 destination cannot replace pidfd")) return 1;
  if (!check(rejected(trap::replace_guest_slot(normal, fd, O_CLOEXEC)), "dup3 destination cannot replace pidfd")) return 1;
  if (!check(rejected(trap::replace_guest_slot(fd, normal, 0)), "pidfd cannot become a guest dup source")) return 1;
  trap::Ctx context{};
  for (int op : {B_close, B_close_nocancel, B_guarded_close_np, B_dup, B_dup2, B_dup3, B_fcntl, B_fcntl_nocancel, B_ioctl, B_fileport_makeport}) {
    uint64_t args[8] = {static_cast<uint64_t>(fd)};
    if (!check(trap::bsd_front(context, op, args).err == darwin::EBADF_, "BSD descriptor entry rejects pidfd")) return 1;
  }
  if (!check(trap::is_hidden_fd(1, 1, fd) && trap::is_hidden_fd(2, 1, fd), "self and other-process FD queries hide pidfd")) return 1;
  for (bool setexec : {false, true}) {
    action(0, fd, 0, setexec); action(1, fd, 0, setexec); action(2, normal, fd, setexec);
    action(2, fd, normal, setexec); action(3, fd, 0, setexec);
    if (!check(gpu::has_host() && (fcntl(fd, F_GETFD) & FD_CLOEXEC) && path::resolutions == 0,
               "spawn/SETEXEC OPEN CLOSE DUP2 INHERIT keep pidfd private")) return 1;
  }
  int high = fcntl(normal, F_DUPFD_CLOEXEC, fileport::kPrivate + 1); assert(high >= 0);
  if (!check(!trap::is_hidden_fd(1, 1, high) && trap::replace_guest_slot(normal, high, 0) == high,
             "unrelated high guest descriptors retain ordinary behavior")) return 1;
  assert(fcntl(high, F_SETFD, FD_CLOEXEC) == 0);
  action(3, high, 0);
  if (!check(!(fcntl(high, F_GETFD) & FD_CLOEXEC), "ordinary spawn INHERIT still clears CLOEXEC")) return 1;
  action(1, high, 0);
  if (!check(fcntl(high, F_GETFD) == -1 && errno == EBADF, "ordinary spawn CLOSE still closes")) return 1;
  pid_t child = fork(); assert(child >= 0);
  if (!child) {
    proc::file_actions(0, false, 0x4000);
    bool good = gpu::has_host() && rejected(trap::close_guest_slot(fd));
    action(3, fd, 0, true);
    _exit(good && gpu::has_host() && (fcntl(fd, F_GETFD) & FD_CLOEXEC) ? 0 : 1);
  }
  int status; assert(waitpid(child, &status, 0) == child);
  if (!check(WIFEXITED(status) && !WEXITSTATUS(status) && gpu::has_host(), "forked guest retains pidfd through default cleanup and SETEXEC actions")) return 1;
  ::close(normal);
  assert(kill(pid, SIGTERM) == 0);
  assert(waitpid(pid, &status, 0) == pid);
  if (!check(!gpu::has_host(), "protected pidfd still observes actual host exit")) return 1;
  ::close(fd); gpu::g_host_pidfd = -1;
  puts("host pidfd: guest close/dup/enumeration/spawn/inheritance guards passed");
}
'''
        with tempfile.TemporaryDirectory(prefix="idroid-host-pidfd-") as tmp:
            cpp, binary = Path(tmp) / "test.cpp", Path(tmp) / "test"
            cpp.write_text(source)
            build = subprocess.run([compiler, "-std=gnu++20", "-O2", "-pthread", "-Wall", "-Wextra",
                                    "-Werror", "-Wno-unused-parameter", "-I", str(ROOT),
                                    str(cpp), "-o", str(binary)], capture_output=True, text=True, timeout=60)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            run = subprocess.run([str(binary)], capture_output=True, text=True, timeout=25)
            self.assertIn("host PID fallback: live and reaped passed", run.stdout)
            with self.subTest(capability="private host pidfd"):
                if run.returncode == 77:
                    self.assertIn("SKIP private host pidfd:", run.stdout)
                    self.skipTest(run.stdout.strip())
                self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
                self.assertIn("inheritance guards passed", run.stdout)


if __name__ == "__main__":
    unittest.main()
