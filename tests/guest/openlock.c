// SPDX-License-Identifier: GPL-3.0-or-later
#include <arpa/inet.h>
#include <assert.h>
#include <time.h>
#include <errno.h>
#include <signal.h>
#include <mach/mach.h>
#include <sys/fileport.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <pthread.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/attr.h>
#include <sys/mount.h>
#include <sys/syscall.h>
#include <sys/stat.h>
#include <unistd.h>

static int opened, open_error;
static void *writer(void *name) {
  opened = open(name, O_RDWR | O_EXLOCK | O_TRUNC | O_CLOEXEC);
  open_error = errno;
  return NULL;
}

static volatile sig_atomic_t caught;
static void handler(int sig) { caught = sig; }

static void interrupted(int reader, char *path) {
  struct sigaction action = {.sa_handler = handler}, old;
  sigemptyset(&action.sa_mask);
  assert(!sigaction(SIGALRM, &action, &old));
  struct itimerval timer = {.it_value.tv_usec = 100000};
  assert(!setitimer(ITIMER_REAL, &timer, NULL));
  assert(open(path, O_RDWR | O_EXLOCK | O_TRUNC) < 0 && errno == EINTR);
  assert(caught == SIGALRM);
  assert(!sigaction(SIGALRM, &old, NULL));
  assert(!flock(reader, LOCK_UN));
  usleep(50000);
  char buf[3];
  assert(pread(reader, buf, 3, 0) == 3 && !memcmp(buf, "old", 3));
  assert(!flock(reader, LOCK_SH | LOCK_NB));
  puts("interrupted writer: ok");
}

// The parent holds a shared lock throughout. An interrupted exclusive
// open must not truncate the file or leave another guest wait target.
static void killed_opener(int reader, const char *path) {
  int ready[2];
  assert(pipe(ready) == 0);
  pid_t child = fork();
  assert(child >= 0);
  if (!child) {
    close(ready[0]);
    close(reader);
    assert(write(ready[1], "x", 1) == 1);
    open(path, O_RDWR | O_EXLOCK | O_TRUNC);
    _exit(1);
  }
  close(ready[1]);
  char byte;
  assert(read(ready[0], &byte, 1) == 1);
  close(ready[0]);
  usleep(50000);
  int status;
  assert(waitpid(child, &status, WNOHANG) == 0);
  assert(!kill(child, SIGKILL));
  assert(waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
  assert(waitpid(-1, &status, WNOHANG) == -1 && errno == ECHILD);
  char buf[3];
  assert(pread(reader, buf, 3, 0) == 3 && !memcmp(buf, "old", 3));
  puts("killed exclusive opener: ok");
}

extern int proc_pidinfo(int, int, uint64_t, void *, int);

static int sockets(void) {
  struct { int fd; unsigned type; } list[128];
  int bytes = proc_pidinfo(getpid(), 1 /* PROC_PIDLISTFDS */, 0, list, sizeof list);
  assert(bytes > 0 && bytes < sizeof list);
  int count = 0;
  for (unsigned i = 0; i < bytes / sizeof list[0]; ++i)
    if (list[i].type == 2) ++count;
  return count;
}

// A guest chmod widens host owner permissions; use the creation mask
// to obtain a genuinely read-only inode for the helper's access check.
static void denied_truncate(void) {
  char path[] = "/tmp/readonly.XXXXXX";
  mode_t old = umask(0222);
  int fd = mkstemp(path);
  umask(old);
  assert(fd >= 0 && write(fd, "old", 3) == 3);
  struct flock l = {.l_type = F_RDLCK, .l_whence = SEEK_SET};
  assert(!fcntl(fd, F_SETLK, &l));
  assert(!flock(fd, LOCK_SH));
  void *map = mmap(NULL, getpagesize(), PROT_READ, MAP_PRIVATE, fd, 0);
  assert(map != MAP_FAILED && !memcmp(map, "old", 3));
  assert(!munmap(map, getpagesize()));
  map = mmap(NULL, getpagesize(), PROT_READ, MAP_SHARED, fd, 0);
  assert(map != MAP_FAILED && !mprotect(map, getpagesize(), PROT_READ | PROT_WRITE));
  *(volatile char *)map = 'X';
  char byte;
  assert(pread(fd, &byte, 1, 0) == 1 && byte == 'X');
  *(volatile char *)map = 'o';
  assert(!munmap(map, getpagesize()) && !flock(fd, LOCK_UN));
  int rc = open(path, O_RDONLY | O_EXLOCK | O_TRUNC);
  if (rc >= 0) {
    // A privileged local runner may override host file permissions.
    assert(geteuid() == 0);
    close(rc);
  } else {
    assert(errno == EACCES);
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
      l.l_type = F_WRLCK;
      assert(!fcntl(fd, F_GETLK, &l));
      _exit(l.l_type == F_RDLCK && l.l_pid == getppid() ? 0 : 1);
    }
    int status;
    assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
    char data[3];
    assert(pread(fd, data, 3, 0) == 3 && !memcmp(data, "old", 3));
    puts("denied truncate kept record lock: ok");
  }
  close(fd);
  unlink(path);
}

static void *close_thread(void *arg) {
  assert(!close(*(int *)arg));
  return NULL;
}

enum scenario { FORK_FIRST, MAP_FIRST, KILLED, SIMULTANEOUS, IMPLICIT, DIE_LAST, PORT, SHARED };
static void restrictive_mapping(enum scenario what) {
  char path[] = "/tmp/pinned.XXXXXX";
  int seed = mkstemp(path);
  assert(seed >= 0 && !close(seed) && !unlink(path));
  mode_t mask = umask(0222);
  int fd = open(path, O_CREAT | O_RDWR | (what == SHARED ? O_SHLOCK : O_EXLOCK), 0600);
  umask(mask);
  assert(fd >= 0 && write(fd, "old", 3) == 3);
  struct stat st;
  assert(!fstat(fd, &st) && (st.st_mode & 0777) == 0400);
  int alias = dup(fd), gate[2], status;
  assert(alias >= 0 && !pipe(gate));
  char *map = NULL, byte;
  if (what != FORK_FIRST)
    map = mmap(NULL, getpagesize(), PROT_READ, MAP_SHARED, fd, 0);
  int local = what == SIMULTANEOUS || what == PORT || what == SHARED;
  pid_t child = local ? -1 : fork();
  if (!local) assert(child >= 0);
  if (!child) {
    close(gate[1]);
    assert(read(gate[0], &byte, 1) == 1);
    if (what != IMPLICIT) assert(!close(fd) && !close(alias));
    _exit(0);
  }
  close(gate[0]);
  if (what == FORK_FIRST)
    map = mmap(NULL, getpagesize(), PROT_READ, MAP_SHARED, fd, 0);
  assert(map != MAP_FAILED && !mprotect(map, getpagesize(), PROT_READ | PROT_WRITE));
  *map = 'X';
  assert(pread(fd, &byte, 1, 0) == 1 && byte == 'X');
  if (what == KILLED) {
    assert(!kill(child, SIGKILL));
    assert(waitpid(child, &status, 0) == child && WIFSIGNALED(status));
  }
  if (what == PORT) {
    fileport_t port;
    assert(!fileport_makeport(fd, &port));
    assert(!close(fd) && !close(alias));
    assert(open(path, O_RDONLY | O_SHLOCK | O_NONBLOCK) < 0 && errno == EWOULDBLOCK);
    int received = fileport_makefd(port);
    assert(received >= 0 && !mach_port_deallocate(mach_task_self(), port));
    assert(open(path, O_RDONLY | O_SHLOCK | O_NONBLOCK) < 0 && errno == EWOULDBLOCK);
    assert(!close(received));
  } else if (what == SHARED) {
    int other = open(path, O_RDONLY | O_SHLOCK | O_NONBLOCK);
    assert(other >= 0 && !close(other));
    assert(!close(fd) && !close(alias));
  } else if (what == SIMULTANEOUS) {
    pthread_t t;
    assert(!pthread_create(&t, NULL, close_thread, &alias));
    assert(!close(fd) && !pthread_join(t, NULL));
  } else {
    assert(!close(fd));
    assert(open(path, O_RDONLY | O_SHLOCK | O_NONBLOCK) < 0 && errno == EWOULDBLOCK);
    assert(!close(alias));
    if (what != KILLED) {
      assert(open(path, O_RDONLY | O_SHLOCK | O_NONBLOCK) < 0 && errno == EWOULDBLOCK);
      if (what == DIE_LAST) {
        assert(!kill(child, SIGKILL));
        assert(waitpid(child, &status, 0) == child && WIFSIGNALED(status));
      } else {
        assert(write(gate[1], "x", 1) == 1);
        assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
      }
    }
  }
  close(gate[1]);
  int next = open(path, O_RDONLY | O_EXLOCK | O_NONBLOCK);
  assert(next >= 0 && *map == 'X');
  *map = 'Y';
  assert(pread(next, &byte, 1, 0) == 1 && byte == 'Y');
  assert(!close(next) && !munmap(map, getpagesize()));
  unlink(path);
}

static void *unlink_file(void *name) {
  assert(!unlink(name));
  return NULL;
}

static void creation_race(void) {
  char name[] = "/tmp/create.XXXXXX";
  int seed = mkstemp(name);
  assert(seed >= 0 && !close(seed) && !unlink(name));
  for (int i = 0; i < 12; ++i) {
    int old = open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    assert(old >= 0 && !close(old));
    mode_t mask = umask(0222);
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, unlink_file, name));
    int fd = open(name, O_RDWR | O_CREAT | O_EXLOCK, 0600);
    umask(mask);
    assert(fd >= 0 && !pthread_join(thread, NULL));
    assert(write(fd, "abc", 3) == 3);
    void *map = mmap(NULL, getpagesize(), PROT_READ, MAP_SHARED, fd, 0);
    assert(map != MAP_FAILED && !close(fd));
    int next = open(name, O_RDONLY | O_EXLOCK | O_NONBLOCK);
    if (next < 0) assert(errno == ENOENT);
    else {
      assert(!close(next) && !unlink(name));
    }
    assert(!memcmp(map, "abc", 3) && !munmap(map, getpagesize()));
  }
  puts("create racing unlink: ok");
}

extern char **environ;

static void guest_permissions(const char *program) {
  pid_t child = fork();
  assert(child >= 0);
  if (!child) {
    if (!geteuid()) assert(!setgid(501) && !setuid(501));
    assert(geteuid() != 0);
    char path[] = "/tmp/permissions.XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0 && !close(fd) && !unlink(path));
    umask(0222);
    fd = open(path, O_CREAT | O_RDWR | O_EXLOCK, 0600);
    assert(fd >= 0 && write(fd, "keep", 4) == 4 && !close(fd));
    assert(open(path, O_WRONLY | O_TRUNC) < 0 && errno == EACCES);
    assert(open(path, O_RDONLY | O_EXLOCK | O_TRUNC) < 0 && errno == EACCES);
    assert(open(path, O_RDWR | O_CREAT, 0600) < 0 && errno == EACCES);
    assert(open(path, O_RDWR | O_CREAT | O_EXLOCK, 0600) < 0 && errno == EACCES);
    assert(truncate(path, 0) < 0 && errno == EACCES);
    struct attrlist al = {.bitmapcount = ATTR_BIT_MAP_COUNT, .commonattr = ATTR_CMN_FSID | ATTR_CMN_FILEID};
    struct __attribute__((packed)) { uint32_t len; fsid_t fsid; uint64_t ino; } r;
    assert(!getattrlist(path, &al, &r, sizeof r, 0));
    fsid_t fs = r.fsid;
    uint64_t ino = r.ino;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    assert(syscall(SYS_openbyid_np, &fs, &ino, O_RDWR | O_TRUNC) < 0 && errno == EACCES);
#pragma clang diagnostic pop
    posix_spawn_file_actions_t actions;
    assert(!posix_spawn_file_actions_init(&actions));
    assert(!posix_spawn_file_actions_addopen(&actions, 42, path, O_WRONLY | O_TRUNC, 0));
    char *args[] = {(char *)program, "redirect", NULL};
    pid_t redirected;
    int result = posix_spawn(&redirected, program, &actions, NULL, args, environ);
    assert(!posix_spawn_file_actions_destroy(&actions));
    if (!result) {
      int status;
      assert(waitpid(redirected, &status, 0) == redirected && WIFEXITED(status) && WEXITSTATUS(status) == 1);
    } else assert(result == EACCES);
    fd = open(path, O_RDONLY);
    char buf[4];
    assert(fd >= 0 && read(fd, buf, 4) == 4 && !memcmp(buf, "keep", 4));
    close(fd);
    char protected_path[128];
    snprintf(protected_path, sizeof protected_path, "%s.protected", path);
    assert(!rename(path, protected_path));
    umask(0444);
    fd = open(path, O_CREAT | O_WRONLY, 0600);
    assert(fd >= 0 && !close(fd));
    fd = open(path, O_WRONLY | O_EXLOCK);
    assert(fd >= 0 && !close(fd));
    int lowest = fd;
    fd = open(path, O_WRONLY);
    assert(fd == lowest && !close(fd) && !unlink(path));
    umask(0);
    fd = open(path, O_CREAT | O_RDWR, 0600);
    assert(fd >= 0);
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    assert(!fcntl(fd, F_SETLK, &lock));
    struct rlimit limit;
    assert(!getrlimit(RLIMIT_NOFILE, &limit));
    if (limit.rlim_cur <= 65536) {
      int spare[16];
      int source = open("/dev/null", O_RDONLY);
      assert(source >= 0);
      for (int i = 0; i < 16; ++i) assert((spare[i] = dup(source)) >= 0);
      while (dup(source) >= 0) {}
      assert(errno == EMFILE && !close(source));
      int reopened = open(path, O_WRONLY);
      assert(reopened >= 0 && write(reopened, "a", 1) == 1);
      assert(!truncate(path, 0));
      struct stat st;
      assert(!fstat(fd, &st) && !st.st_size);
      assert(truncate(protected_path, 0) < 0 && errno == EACCES);
      assert(!stat(protected_path, &st) && st.st_size == 4);
      for (int i = 0; i < 16; ++i) close(spare[i]);
      pid_t probe = fork();
      assert(probe >= 0);
      if (!probe) {
        assert(!fcntl(fd, F_GETLK, &lock));
        _exit(lock.l_type == F_WRLCK && lock.l_pid == getppid() ? 0 : 1);
      }
      int status;
      assert(waitpid(probe, &status, 0) == probe && WIFEXITED(status) && !WEXITSTATUS(status));
      assert(!unlink(path));
    } else unlink(path);
    assert(!unlink(protected_path));
    _exit(0);
  }
  int status;
  assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
  puts("non-root truncation denied: ok");
}

static void independent_close(void) {
  int listener = socket(AF_INET, SOCK_STREAM, 0);
  assert(listener >= 0);
  struct sockaddr_in addr = {.sin_len = sizeof addr, .sin_family = AF_INET,
                             .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  socklen_t n = sizeof addr;
  int size = 4096;
  assert(!setsockopt(listener, SOL_SOCKET, SO_RCVBUF, &size, sizeof size));
  assert(!bind(listener, (struct sockaddr *)&addr, n) && !listen(listener, 1));
  assert(!getsockname(listener, (struct sockaddr *)&addr, &n));
  int client = socket(AF_INET, SOCK_STREAM, 0);
  assert(client >= 0 && !connect(client, (struct sockaddr *)&addr, n));
  int peer = accept(listener, NULL, NULL);
  assert(peer >= 0);
  struct linger linger = {1, 300}; // Darwin SO_LINGER is in hundredths.
  assert(!setsockopt(client, SOL_SOCKET, SO_LINGER, &linger, sizeof linger));
  assert(!fcntl(client, F_SETFL, O_NONBLOCK));
  char data[16384] = {0};
  while (write(client, data, sizeof data) > 0) {}
  assert(errno == EWOULDBLOCK);
  pthread_t thread;
  assert(!pthread_create(&thread, NULL, close_thread, &client));
  usleep(100000);
  struct timespec begin, end;
  clock_gettime(CLOCK_MONOTONIC, &begin);
  assert(!close(listener));
  clock_gettime(CLOCK_MONOTONIC, &end);
  assert((end.tv_sec - begin.tv_sec) * 1000000000LL + end.tv_nsec - begin.tv_nsec < 2000000000LL);
  close(peer);
  assert(!pthread_join(thread, NULL));
  puts("independent socket close: ok");
}

static void reject_right(int sock, int fd) {
  char byte = 0;
  struct iovec v = {&byte, 1};
  union { struct cmsghdr hdr; char bytes[CMSG_SPACE(sizeof fd)]; } buf = {0};
  struct msghdr msg = {.msg_iov = &v, .msg_iovlen = 1,
                       .msg_control = &buf, .msg_controllen = sizeof buf};
  struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
  c->cmsg_level = SOL_SOCKET;
  c->cmsg_type = SCM_RIGHTS;
  c->cmsg_len = CMSG_LEN(sizeof fd);
  memcpy(CMSG_DATA(c), &fd, sizeof fd);
  assert(sendmsg(sock, &msg, 0) < 0 && errno == EBADF);
}

static void mapped_reader(void) {
  char path[] = "/tmp/mapped.XXXXXX";
  int fd = mkstemp(path);
  assert(fd >= 0 && write(fd, "old", 3) == 3 && !flock(fd, LOCK_SH));
  void *map = mmap(NULL, getpagesize(), PROT_READ, MAP_SHARED, fd, 0);
  assert(map != MAP_FAILED);
  int pair[2], free_slot[64];
  assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
  // Probe unused slots around fileport::kPrivate, including the slot
  // that the blocked writer will take for its reply.
  for (int i = 0; i < 64; ++i) free_slot[i] = fcntl(2000 + i, F_GETFD) < 0;
  int before = sockets();
  alarm(10);
  pthread_t thread;
  assert(!pthread_create(&thread, NULL, writer, path));
  usleep(100000);
  assert(sockets() == before);
  for (int i = 0; i < 64; ++i)
    if (free_slot[i]) reject_right(pair[0], 2000 + i);
  close(pair[0]);
  close(pair[1]);
  assert(!munmap(map, getpagesize()) && !close(fd));
  assert(!pthread_join(thread, NULL) && opened >= 0);
  close(opened);
  alarm(0);
  unlink(path);
  puts("mapped reader and private receiver: ok");
}

static void full_table(int reader, char *path, int source) {
  struct rlimit limit;
  assert(!getrlimit(RLIMIT_NOFILE, &limit));
  // Avoid filling a large CI host's entire table. Android uses 32768.
  if (limit.rlim_cur > 65536) return;
  pid_t child = fork();
  assert(child >= 0);
  if (!child) {
    alarm(30);
    char name[] = "/tmp/full-map.XXXXXX";
    mode_t mask = umask(0222);
    int seed = mkstemp(name), spare[6];
    assert(seed >= 0 && !close(seed) && !unlink(name));
    int file = open(name, O_CREAT | O_RDWR | O_SHLOCK, 0600);
    umask(mask);
    int alias = dup(file);
    assert(alias >= 0);
    assert(file >= 0 && write(file, "old", 3) == 3 && !flock(file, LOCK_SH));
    for (int i = 0; i < 6; ++i) assert((spare[i] = dup(source)) >= 0);
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, writer, path));
    usleep(100000);
    while (dup(source) >= 0) {}
    assert(errno == EMFILE);
    assert(!flock(reader, LOCK_UN));
    assert(!pthread_join(thread, NULL) && opened < 0 && open_error == EMFILE);
    // The reply socket was just released. Fill the table again for mmap.
    int last = -1, extra;
    while ((extra = dup(source)) >= 0) last = extra;
    assert(last >= 0 && errno == EMFILE);
    void *map = mmap(NULL, getpagesize(), PROT_READ, MAP_SHARED, file, 0);
    assert(map != MAP_FAILED && !close(file));
    close(last);  // space in the high range for the next private receiver
    for (int i = 0; i < 6; ++i) close(spare[i]);
    assert(open(name, O_RDONLY | O_EXLOCK | O_NONBLOCK) < 0 && errno == EWOULDBLOCK);
    assert(!close(alias));
    int next = open(name, O_RDONLY | O_EXLOCK | O_NONBLOCK);
    assert(next >= 0 && !memcmp(map, "old", 3));
    close(next);
    unlink(name);
    munmap(map, getpagesize());
    _exit(0);
  }
  int status;
  assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
  char data[3];
  assert(pread(reader, data, 3, 0) == 3 && !memcmp(data, "old", 3));
  assert(!flock(reader, LOCK_SH | LOCK_NB));
  puts("full descriptor table: ok");
}

static void *map_loop(void *arg) {
  int fd = *(int *)arg;
  for (int i = 0; i < 512; ++i) {
    void *map = mmap(NULL, getpagesize(), PROT_READ, MAP_PRIVATE, fd, 0);
    assert(map != MAP_FAILED && !memcmp(map, "keep", 4));
    assert(!munmap(map, getpagesize()));
  }
  return NULL;
}

static void probe_race(int source) {
  int slot = dup(source);
  assert(slot >= 0 && !close(slot));
  pthread_t thread;
  assert(!pthread_create(&thread, NULL, map_loop, &source));
  for (int i = 0; i < 1024; ++i) {
    char data[4];
    assert(dup2(source, slot) == slot);
    assert(pread(slot, data, 4, 0) == 4 && !memcmp(data, "keep", 4));
    assert(!close(slot));
  }
  assert(!pthread_join(thread, NULL));
  puts("mmap and descriptor replacement: ok");
}

static void record_lock(int fd, const char *path, int source) {
  int second = open(path, O_SHLOCK | O_RDONLY);
  assert(second >= 0);
  struct flock lock = {.l_type = F_RDLCK, .l_whence = SEEK_SET, .l_start = 64, .l_len = 32};
  assert(!fcntl(fd, F_SETLK, &lock));
  int ready[2], done[2];
  assert(!pipe(ready) && !pipe(done));
  pid_t child = fork();
  assert(child >= 0);
  char byte;
  if (!child) {
    lock.l_start = 0;
    assert(!fcntl(fd, F_SETLK, &lock));
    assert(write(ready[1], "r", 1) == 1 && read(done[0], &byte, 1) == 1);
    lock.l_start = 64;
    lock.l_type = F_WRLCK;
    assert(!fcntl(fd, F_GETLK, &lock));
    assert(lock.l_type == F_RDLCK && lock.l_pid == getppid());
    _exit(0);
  }
  assert(read(ready[0], &byte, 1) == 1);
  int slot = dup(source);
  assert(slot >= 0 && !close(slot));
  for (int i = 0; i < 4; ++i) {
    assert(open(path, O_RDWR | O_EXLOCK | O_NONBLOCK) < 0 && errno == EWOULDBLOCK);
    assert(write(slot, "x", 1) < 0 && errno == EBADF);
    assert(dup2(source, slot) == slot && !close(slot));
  }
  lock.l_start = 0;
  lock.l_type = F_WRLCK;
  assert(!fcntl(fd, F_GETLK, &lock));
  assert(lock.l_type == F_RDLCK && lock.l_pid == child);
  assert(write(done[1], "d", 1) == 1);
  int status;
  assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
  close(second);
  for (int i = 0; i < 2; ++i) {
    close(ready[i]);
    close(done[i]);
  }
}

static void *fifo_reader(void *name) {
  int fd = open(name, O_RDONLY | O_SHLOCK);
  assert(fd >= 0);
  close(fd);
  return NULL;
}

static void setexec_race(const char *program, char *path, int source) {
  pid_t child = fork();
  assert(child >= 0);
  if (!child) {
    alarm(5);
    int dest = dup(source);
    assert(dest >= 0);
    close(dest);
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, writer, path));
    usleep(50000);
    pid_t group = getpgrp();
    assert(group != getpid());
    posix_spawn_file_actions_t actions;
    assert(!posix_spawn_file_actions_init(&actions));
    assert(!posix_spawn_file_actions_adddup2(&actions, source, dest));
    posix_spawnattr_t attr;
    assert(!posix_spawnattr_init(&attr));
    assert(!posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETEXEC | POSIX_SPAWN_SETPGROUP));
    assert(!posix_spawnattr_setpgroup(&attr, 0));
    char *args[] = {(char *)program, "unexpected", NULL};
    pid_t pid;
    int error = posix_spawn(&pid, program, &actions, &attr, args, environ);
    _exit(error == EBUSY && getpgrp() == group ? 0 : 1);
  }
  int status;
  assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
}

static void redirect_last_slot(const char *program, int source) {
  struct rlimit limit;
  assert(!getrlimit(RLIMIT_NOFILE, &limit));
  if (limit.rlim_cur > 65536) return;
  pid_t child = fork();
  assert(child >= 0);
  if (!child) {
    if (!geteuid()) assert(!setgid(501) && !setuid(501));
    assert(geteuid() && dup2(source, STDOUT_FILENO) == STDOUT_FILENO);
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    assert(!posix_spawnattr_init(&attr));
    assert(!posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETEXEC));
    assert(!posix_spawn_file_actions_init(&actions));
    int spare = dup(source);
    assert(spare >= 0 && !posix_spawn_file_actions_addclose(&actions, spare));
    assert(!posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0));
    // Leave space for the new image only after the redirection.
    for (int i = 0; i < 32; ++i) {
      int fd = dup(source);
      assert(fd >= 0 && !posix_spawn_file_actions_addclose(&actions, fd));
    }
    while (dup(source) >= 0) {}
    assert(errno == EMFILE);
    char *args[] = {(char *)program, "check-stdout", NULL};
    pid_t pid;
    posix_spawn(&pid, program, &actions, &attr, args, environ);
    _exit(2);
  }
  int status;
  assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
  puts("last-slot SETEXEC redirection: ok");
}

int main(int argc, char **argv) {
  if (argc == 2 && !strcmp(argv[1], "check-stdout")) {
    struct stat out, expected;
    return fstat(STDOUT_FILENO, &out) || stat("/dev/null", &expected) ||
           !S_ISCHR(out.st_mode) || out.st_rdev != expected.st_rdev;
  }
  if (argc > 1) return 1;
  char path[] = "/tmp/openlock.XXXXXX", other[] = "/tmp/other.XXXXXX";
  int reader = mkstemp(path), source = mkstemp(other);
  assert(reader >= 0 && source >= 0);
  unlink(other);
  assert(write(reader, "old", 3) == 3 && write(source, "keep", 4) == 4);
  probe_race(source);
  record_lock(reader, path, source);
  assert(flock(reader, LOCK_SH) == 0);
  interrupted(reader, path);
  killed_opener(reader, path);
  mapped_reader();
  denied_truncate();
  guest_permissions(argv[0]);
  redirect_last_slot(argv[0], source);
  creation_race();
  restrictive_mapping(FORK_FIRST);
  restrictive_mapping(MAP_FIRST);
  restrictive_mapping(KILLED);
  restrictive_mapping(SIMULTANEOUS);
  restrictive_mapping(IMPLICIT);
  restrictive_mapping(DIE_LAST);
  restrictive_mapping(PORT);
  restrictive_mapping(SHARED);
  puts("mapping before and after fork, SIGKILL and concurrent close: ok");
  independent_close();
  full_table(reader, path, source);
  setexec_race(argv[0], path, source);
  int next = dup(source);
  assert(next >= 0);
  close(next);
  pthread_t thread;
  assert(pthread_create(&thread, NULL, writer, path) == 0);
  // Give the writer a chance to enter flock. Whether it has started or
  // not, replacing the next free number must never redirect its truncate.
  usleep(50000);
  int replaced = dup2(source, next);
  assert(replaced == next || (replaced < 0 && errno == EBADF));
  assert(flock(reader, LOCK_UN) == 0);
  assert(pthread_join(thread, NULL) == 0);
  assert(opened >= 0 && (replaced < 0 || opened != next) && (fcntl(opened, F_GETFD) & FD_CLOEXEC));
  struct stat st;
  assert(fstat(reader, &st) == 0 && st.st_size == 0);
  char buf[4];
  assert(pread(source, buf, 4, 0) == 4 && !memcmp(buf, "keep", 4));
  close(opened);
  if (replaced >= 0) close(next);
  close(reader);
  unlink(path);
  if (mkfifo(path, 0600) == 0) {
    alarm(5);
    assert(!pthread_create(&thread, NULL, fifo_reader, path));
    usleep(20000);
    assert(!close(source));
    int peer = open(path, O_WRONLY | O_SHLOCK);
    assert(peer >= 0 && !pthread_join(thread, NULL));
    close(peer);
    // A fork while the second reader waits must not carry its
    // eventual shared lock into the child.
    int holder = open(path, O_RDWR | O_EXLOCK);
    assert(holder >= 0);
    assert(!pthread_create(&thread, NULL, fifo_reader, path));
    int gate[2];
    assert(!pipe(gate));
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
      close(holder);
      close(gate[1]);
      char byte;
      assert(read(gate[0], &byte, 1) == 1);
      _exit(0);
    }
    close(gate[0]);
    assert(!flock(holder, LOCK_UN));
    assert(!pthread_join(thread, NULL));
    assert(!flock(holder, LOCK_EX | LOCK_NB));
    close(holder);
    assert(write(gate[1], "x", 1) == 1);
    close(gate[1]);
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    alarm(0);
    puts("FIFO rendezvous and independent close: ok");
    unlink(path);
  } else {
    assert(errno == EACCES || errno == EPERM);
    close(source);
  }
  puts("done");
}
