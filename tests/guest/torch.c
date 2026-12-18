// SPDX-License-Identifier: GPL-3.0-or-later

// /dev/idroid-torch: device metadata, initial status read, request writes, fork safety,
// and rejection of malformed requests.
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/fileport.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define TORCH_DEV "/dev/idroid-torch"
#define REQ_MAGIC 0x52544449u  // 'IDTR'
#define ST_MAGIC  0x53544449u  // 'IDTS'

struct __attribute__((packed)) TorchRequest {
  uint32_t magic;
  uint32_t on;
  float level;
};

struct __attribute__((packed)) TorchStatus {
  uint32_t magic;
  uint32_t flags;
  uint32_t max_strength;
  float level;
};

static int fail(const char* msg) {
  fprintf(stderr, "torch test failed: %s (errno=%d)\n", msg, errno);
  return 1;
}

int main(void) {
  struct stat st;
  if (stat(TORCH_DEV, &st) != 0) return fail("stat");
  if (pathconf(TORCH_DEV, _PC_LINK_MAX) <= 0) return fail("pathconf");
  if (!S_ISCHR(st.st_mode)) return fail("not a char device");
  if (access(TORCH_DEV, R_OK | W_OK) != 0) return fail("access R_OK|W_OK");
  if (access(TORCH_DEV, X_OK) == 0 || errno != EACCES) return fail("access X_OK should fail EACCES");

  int fd = open(TORCH_DEV, O_RDWR | O_CLOEXEC | O_NONBLOCK);
  if (fd < 0) return fail("open");
  fileport_t port;
  if (fileport_makeport(fd, &port) == 0) return fail("export writable torch");

  struct TorchStatus status;
  ssize_t n = read(fd, &status, sizeof status);
  if (n != (ssize_t)sizeof status) return fail("initial status read");
  if (status.magic != ST_MAGIC) return fail("bad status magic");
  if ((status.flags & ~0x1fu) != 0) return fail("unknown status flags");
  if (!(status.level >= 0.0f && status.level <= 1.0f)) return fail("status level out of range");

  struct TorchRequest req = {REQ_MAGIC, 1, 0.5f};
  if (write(fd, &req, sizeof req) != (ssize_t)sizeof req) return fail("write on");
  req.on = 0;
  req.level = 0.0f;
  if (write(fd, &req, sizeof req) != (ssize_t)sizeof req) return fail("write off");

  int inh_rw = open(TORCH_DEV, O_RDWR | O_NONBLOCK);
  if (inh_rw < 0) return fail("open inherited rw");
  if (read(inh_rw, &status, sizeof status) != (ssize_t)sizeof status)
    return fail("inherited rw initial read");
  int inh_wo = open(TORCH_DEV, O_WRONLY | O_NONBLOCK);
  if (inh_wo < 0) return fail("open inherited wo");

  fflush(stdout);
  pid_t pid = fork();
  if (pid < 0) return fail("fork");
  if (pid == 0) {
    struct TorchRequest creq = {REQ_MAGIC, 1, 0.5f};
    errno = 0;
    if (write(inh_rw, &creq, sizeof creq) != -1 || errno != EPERM) _exit(20);
    int dup_rw = dup(inh_rw);
    if (dup_rw < 0) _exit(21);
    errno = 0;
    if (write(dup_rw, &creq, sizeof creq) != -1 || errno != EPERM) _exit(22);
    close(dup_rw);
    errno = 0;
    if (write(inh_wo, &creq, sizeof creq) != -1 || errno != EPERM) _exit(23);

    // Child opening its own descriptor must still work normally.
    int cfd = open(TORCH_DEV, O_RDWR | O_CLOEXEC | O_NONBLOCK);
    if (cfd < 0) _exit(10);
    struct TorchStatus cst;
    if (read(cfd, &cst, sizeof cst) != (ssize_t)sizeof cst || cst.magic != ST_MAGIC) _exit(11);
    creq.on = 0;
    creq.level = 0.0f;
    if (write(cfd, &creq, sizeof creq) != (ssize_t)sizeof creq) _exit(12);
    close(cfd);
    _exit(0);
  }
  int wst = 0;
  if (waitpid(pid, &wst, 0) != pid || !WIFEXITED(wst) || WEXITSTATUS(wst) != 0) return fail("child");
  // Parent's descriptors must remain healthy after the child's rejected writes.
  if (write(inh_rw, &req, sizeof req) != (ssize_t)sizeof req) return fail("parent write after fork rw");
  if (write(inh_wo, &req, sizeof req) != (ssize_t)sizeof req) return fail("parent write after fork wo");
  close(inh_rw);
  close(inh_wo);

  int bad = open(TORCH_DEV, O_RDWR | O_CLOEXEC);
  if (bad < 0) return fail("open bad");
  if (read(bad, &status, sizeof status) != (ssize_t)sizeof status) return fail("bad initial read");
  struct TorchRequest bogus = {0xdeadbeefu, 1, 1.0f};
  if (write(bad, &bogus, sizeof bogus) != (ssize_t)sizeof bogus) return fail("write bogus");
  struct pollfd pfd = {bad, POLLIN, 0};
  if (poll(&pfd, 1, 2000) <= 0) return fail("poll after bogus");
  if (read(bad, &status, sizeof status) != 0) return fail("expected EOF after bogus");
  close(bad);

  // One-way access modes: O_RDONLY rejects writes with EBADF and preserves packet framing on
  // short reads; O_WRONLY rejects reads with EBADF and rejects oversized multi-record writes.
  int ro = open(TORCH_DEV, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
  if (ro < 0) return fail("open O_RDONLY");
  struct TorchStatus rost;
  if (read(ro, &rost, sizeof rost) != (ssize_t)sizeof rost || rost.magic != ST_MAGIC)
    return fail("O_RDONLY read");
  errno = 0;
  if (write(ro, &req, sizeof req) != -1 || errno != EBADF) return fail("O_RDONLY write");
  close(ro);

  int ro_short = open(TORCH_DEV, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
  if (ro_short < 0) return fail("open O_RDONLY short");
  uint32_t magic_only = 0;
  if (read(ro_short, &magic_only, sizeof magic_only) != (ssize_t)sizeof magic_only ||
      magic_only != ST_MAGIC)
    return fail("O_RDONLY short read");
  errno = 0;
  if (read(ro_short, &rost, sizeof rost) != -1 || errno != EAGAIN)
    return fail("O_RDONLY short read tail not discarded");
  close(ro_short);

  int wo = open(TORCH_DEV, O_WRONLY | O_CLOEXEC);
  if (wo < 0) return fail("open O_WRONLY");
  int fl = fcntl(wo, F_GETFL);
  if (fl < 0) return fail("O_WRONLY F_GETFL");
  if (fcntl(wo, F_SETFL, fl | O_NONBLOCK) != 0) return fail("O_WRONLY F_SETFL O_NONBLOCK");
  if ((fcntl(wo, F_GETFL) & O_NONBLOCK) == 0) return fail("O_WRONLY O_NONBLOCK not set");
  errno = 0;
  if (read(wo, &rost, sizeof rost) != -1 || errno != EBADF) return fail("O_WRONLY read");
  // Back-to-back writes after F_SETFL must stay framed as separate packets (O_DIRECT preserved).
  struct TorchRequest wreq = {REQ_MAGIC, 1, 0.5f};
  struct TorchRequest woff = {REQ_MAGIC, 0, 0.0f};
  for (int i = 0; i < 8; ++i) {
    if (write(wo, &wreq, sizeof wreq) != (ssize_t)sizeof wreq) return fail("O_WRONLY write on");
    if (write(wo, &woff, sizeof woff) != (ssize_t)sizeof woff) return fail("O_WRONLY write off");
  }
  usleep(50000);
  struct pollfd wok = {wo, 0, 0};
  if (poll(&wok, 1, 0) < 0 || (wok.revents & (POLLERR | POLLHUP)))
    return fail("O_WRONLY closed after F_SETFL burst");
  if (write(wo, &woff, sizeof woff) != (ssize_t)sizeof woff) return fail("O_WRONLY post-burst write");
  close(wo);

  int wo_over = open(TORCH_DEV, O_WRONLY | O_CLOEXEC | O_NONBLOCK);
  if (wo_over < 0) return fail("open O_WRONLY oversized");
  struct TorchRequest pair_req[2] = {{REQ_MAGIC, 1, 0.5f}, {REQ_MAGIC, 0, 0.0f}};
  if (write(wo_over, pair_req, sizeof pair_req) != (ssize_t)sizeof pair_req)
    return fail("O_WRONLY write oversized");
  struct pollfd wpfd = {wo_over, 0, 0};
  if (poll(&wpfd, 1, 2000) <= 0 || !(wpfd.revents & (POLLERR | POLLHUP)))
    return fail("O_WRONLY oversized write not rejected");
  close(wo_over);

  // Writable torch descriptors cannot be transferred via SCM_RIGHTS (opener-only control),
  // whereas O_RDONLY status descriptors may still be passed.
  int sp[2];
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, sp) != 0) return fail("socketpair for SCM_RIGHTS");
  int wo_scm = open(TORCH_DEV, O_WRONLY | O_CLOEXEC | O_NONBLOCK);
  if (wo_scm < 0) return fail("open O_WRONLY for SCM_RIGHTS");
  char byte = 'x';
  struct iovec iov = {&byte, 1};
  union {
    struct cmsghdr hdr;
    char buf[CMSG_SPACE(sizeof(int))];
  } ctrl;
  memset(&ctrl, 0, sizeof ctrl);
  struct msghdr msg;
  memset(&msg, 0, sizeof msg);
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  msg.msg_control = ctrl.buf;
  msg.msg_controllen = sizeof ctrl.buf;
  struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
  cmsg->cmsg_level = SOL_SOCKET;
  cmsg->cmsg_type = SCM_RIGHTS;
  cmsg->cmsg_len = CMSG_LEN(sizeof(int));
  memcpy(CMSG_DATA(cmsg), &wo_scm, sizeof(int));
  errno = 0;
  if (sendmsg(sp[0], &msg, 0) != -1 || errno != EPERM)
    return fail("SCM_RIGHTS O_WRONLY should fail EPERM");
  memcpy(CMSG_DATA(cmsg), &fd, sizeof(int));
  errno = 0;
  if (sendmsg(sp[0], &msg, 0) != -1 || errno != EPERM)
    return fail("SCM_RIGHTS O_RDWR should fail EPERM");
  int ro_scm = open(TORCH_DEV, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
  if (ro_scm < 0) return fail("open O_RDONLY for SCM_RIGHTS");
  memcpy(CMSG_DATA(cmsg), &ro_scm, sizeof(int));
  if (sendmsg(sp[0], &msg, 0) != 1) return fail("SCM_RIGHTS O_RDONLY should succeed");
  close(ro_scm);
  close(wo_scm);
  close(sp[0]);
  close(sp[1]);

  // Original fd must remain healthy after the peer closed `bad`.
  if (write(fd, &req, sizeof req) != (ssize_t)sizeof req) return fail("write after bad");
  close(fd);

  printf("done\n");
  return 0;
}
