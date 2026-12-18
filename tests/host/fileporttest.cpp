// SPDX-License-Identifier: GPL-3.0-or-later

// Exercise the SCM_RIGHTS transport even on hosts where pidfd_getfd works.
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstdlib>

#include "../../kernel/fileport.h"
#include "../../kernel/ipc.h"
#include "../../kernel/log.h"
#include "../../kernel/shm.h"

namespace idroid {
// signals.cpp's: no thread here is being ended by thread_terminate.
bool thread_ending() { return false; }
int create_host_thread(pthread_t* t, const pthread_attr_t* attr, void* (*fn)(void*), void* arg) {
  return pthread_create(t, attr, fn, arg);
}
namespace kevent {
void fd_duplicated(int, int) {}
void fd_gone(int) {}
}
namespace iosurface {
void port_gone(uint32_t) {}
}
namespace trap {
void necp_duplicated(int, int, bool, bool) {}
void net_fd_closed(int) {}
}
}  // namespace idroid

using namespace idroid;

static pid_t child_process() {
  int task = ipc::task_create_for_spawn(101, ipc::current_task());
  assert(task >= 0);
  fileport::before_fork();
  pid_t child = fork();
  fileport::after_fork(child == 0);
  assert(child >= 0);
  if (!child) ipc::become_task(task);
  return child;
}

static void reap(pid_t child) {
  int status;
  assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

// An inherited queue keeps the file alive after the sender exits. Reusing
// that queue must not let a stale key read or discard the next file.
static void sender_exit(int fd) {
  auto* key = shm::make<uint64_t>();
  pid_t child = child_process();
  if (!child) {
    *key = fileport::keep(fd);
    _exit(!*key);
  }
  reap(child);
  close(fd);
  fd = fileport::copy(*key);
  assert(fd >= 0 && lseek(fd, 0, SEEK_CUR) == 42);
  fileport::port_gone(*key);
  auto next = fileport::keep(fd);
  assert(next && next != *key);
  assert(fileport::copy(*key) < 0 && errno == EBADF);
  fileport::port_gone(*key);
  int copy = fileport::copy(next);
  assert(copy >= 0);
  close(copy);
  close(fd);
  fileport::port_gone(next);
  shm::free(key);
}

static void read_only() {
  const char* dir = getenv("TMPDIR");
  if (!dir) dir = access("/tmp", W_OK) ? "/data/local/tmp" : "/tmp";
  char path[1024];
  snprintf(path, sizeof path, "%s/fileport-XXXXXX", dir);
  int tmp = mkstemp(path);
  assert(tmp >= 0);
  close(tmp);
  int fd = open(path, O_RDONLY);
  assert(fd >= 0 && !unlink(path) && lseek(fd, 137, SEEK_SET) == 137);
  // Exercise both the inherited queues and a private overflow queue.
  uint64_t keys[32];
  for (auto& key : keys) {
    key = fileport::keep(fd);
    assert(key);
  }
  pid_t child = child_process();
  if (!child) {
    close(fd);
    int a = fileport::copy(keys[0]), b = fileport::copy(keys[31]);
    assert(a >= 0 && b >= 0 && a != b);
    assert((fcntl(a, F_GETFL) & O_ACCMODE) == O_RDONLY);
    assert(lseek(a, 0, SEEK_CUR) == 137 && lseek(a, 42, SEEK_SET) == 42);
    assert(lseek(b, 0, SEEK_CUR) == 42);
    _exit(0);
  }
  reap(child);
  assert(lseek(fd, 0, SEEK_CUR) == 42);
  for (auto key : keys) {
    fileport::port_gone(key);
    assert(fileport::copy(key) < 0 && errno == EBADF);
  }
  sender_exit(fd);
}

// A child can send a socket, exit, and leave a valid port behind. Conversely
// the last send right can go away in a child while the creator keeps running.
static void lifetime(bool child_sends) {
  int pair[2];
  assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
  auto* key = shm::make<uint64_t>();
  if (!child_sends) {
    *key = fileport::keep(pair[0]);
    assert(*key);
  }
  pid_t child = child_process();
  if (child_sends && !child) {
    *key = fileport::keep(pair[0]);
    _exit(!*key);
  }
  close(pair[0]);
  if (child_sends) reap(child);
  if (child_sends || !child) {
    int a = fileport::copy(*key), b = fileport::copy(*key);
    assert(a >= 0 && b >= 0 && a != b);
    assert(write(a, "a", 1) == 1 && write(b, "b", 1) == 1);
    close(a);
    close(b);
    fileport::port_gone(*key);
    if (!child) _exit(0);
  }
  if (!child_sends) reap(child);
  char buf[2];
  assert(recv(pair[1], buf, sizeof buf, MSG_WAITALL) == 2 && buf[0] == 'a' && buf[1] == 'b');
  pollfd p{pair[1], POLLIN, 0};
  assert(poll(&p, 1, 3000) == 1 && read(pair[1], buf, 1) == 0);
  assert(fileport::copy(*key) < 0 && errno == EBADF);
  close(pair[1]);
  shm::free(key);
}

// A process loses its POSIX locks on a file when it closes *any* descriptor
// for that file, even when the guest still holds its original descriptor.
static void check_lock(int fd) {
  pid_t child = child_process();
  if (!child) {
    struct flock lock{};
    lock.l_type = F_WRLCK;
    assert(!fcntl(fd, F_GETLK, &lock));
    assert(lock.l_type == F_WRLCK && lock.l_pid == getppid());
    _exit(0);
  }
  reap(child);
}

static void record_lock() {
  const char* dir = getenv("TMPDIR");
  if (!dir) dir = access("/tmp", W_OK) ? "/data/local/tmp" : "/tmp";
  char path[1024];
  snprintf(path, sizeof path, "%s/fileport-lock-XXXXXX", dir);
  int fd = mkstemp(path);
  assert(fd >= 0 && !unlink(path));
  struct flock lock{};
  lock.l_type = F_WRLCK;
  assert(!fcntl(fd, F_SETLK, &lock));
  uint64_t keys[32];
  for (auto& key : keys) {
    key = fileport::keep(fd);
    assert(key);
  }
  check_lock(fd);
  for (auto key : keys) fileport::port_gone(key);
  check_lock(fd);
  close(fd);
}

// Lower limits only in a disposable child. Raising the hard limit depends
// on capabilities, not the uid. Exercise both possible outcomes.
static void limits(rlim_t soft, rlim_t hard) {
  pid_t child = fork();
  assert(child >= 0);
  if (!child) {
    rlimit initial{soft, hard}, was, now;
    assert(!setrlimit(RLIMIT_NOFILE, &initial));
    assert(fileport::raise_open_files(was, now));
    assert(was.rlim_cur == soft && was.rlim_max == hard);
    assert(now.rlim_max == hard || now.rlim_max == fileport::kOpenFiles);
    assert(now.rlim_cur == (now.rlim_max < fileport::kOpenFiles ? now.rlim_max : fileport::kOpenFiles));
    log_init();
    assert(fcntl(kLogFd, F_GETFD) >= 0);
    ipc::init(100);
    fileport::init();
    if (now.rlim_cur > fileport::kPrivate) {
      assert(fileport::is_endpoint(fileport::kPrivate));
      read_only();
    } else {
      int fd = open("/dev/null", O_RDONLY);
      assert(fd >= 0 && !fileport::keep(fd) && errno == EINVAL);
    }
    _exit(0);
  }
  reap(child);
}

int main() {
  rlimit was, now;
  assert(fileport::raise_open_files(was, now));
  if (was.rlim_cur >= fileport::kOpenFiles)
    assert(now.rlim_cur == was.rlim_cur && now.rlim_max == was.rlim_max);
  shm::init();
  limits(1024, 1024);
  if (now.rlim_max >= 4096) limits(512, 4096);
  if (now.rlim_max >= fileport::kOpenFiles) limits(1024, fileport::kOpenFiles);
  log_init();
  pid_t child = fork();
  assert(child >= 0);
  if (!child) {
    ipc::init(100);
    fileport::init();
    read_only();
    record_lock();
    lifetime(false);
    _exit(0);
  }
  reap(child);
  ipc::init(100);
  fileport::init(false);
  read_only();
  lifetime(false);
  lifetime(true);
  record_lock();

  // A long-lived port must survive more creations than the table has slots.
  int fd = open("/dev/null", O_RDONLY);
  auto first = fileport::keep(fd);
  assert(first);
  for (int i = 0; i < 4100; ++i) {
    auto key = fileport::keep(fd);
    assert(key && key != first);
    fileport::port_gone(key);
  }
  int last = fileport::copy(first);
  assert(last >= 0);
  fileport::port_gone(first);
  close(last);
  close(fd);
  puts("fileporttest: ok");
  fflush(stdout);
  // As in ikernel, terminate the detached IPC and relay threads with the
  // process before C++ teardown can destroy the locks they still use.
  _exit(0);
}
