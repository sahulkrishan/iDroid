// SPDX-License-Identifier: GPL-3.0-or-later

// csops of a process whose executable is replaced at its path while it runs, as when an app
// is reinstalled into its container: the process keeps the signature of the file it was
// started from (XNU ties it to that vnode), and a process started from the path afterwards
// gets the new file's. Two copies of this program, told apart by their signing identifier,
// play the old and the new build.
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach-o/dyld.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;
int csops(pid_t pid, unsigned int ops, void* useraddr, size_t usersize);
int csops_audittoken(pid_t pid, unsigned int ops, void* useraddr, size_t usersize,
                     audit_token_t* token);
#define CS_OPS_STATUS 0
#define CS_OPS_CDHASH 5
#define CS_OPS_BLOB 10
#define CS_OPS_IDENTITY 11
#define CS_OPS_VALIDATION_CATEGORY 17

static int failures;
static uint8_t* image;
static size_t image_len;
static char* ident;  // the signing identifier, inside image

static void check(int ok, const char* what) {
  printf("%s %s\n", ok ? "ok  " : "FAIL", what);
  if (!ok) ++failures;
}

static uint32_t be32(const uint8_t* p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

// Reads this program and finds its CodeDirectory's identifier.
static int read_self(void) {
  char path[1024];
  uint32_t size = sizeof path;
  if (_NSGetExecutablePath(path, &size)) return 0;
  int fd = open(path, O_RDONLY);
  struct stat st;
  if (fd < 0 || fstat(fd, &st)) return 0;
  image_len = (size_t)st.st_size;
  image = malloc(image_len);
  if (read(fd, image, image_len) != (ssize_t)image_len) return 0;
  close(fd);
  uint32_t ncmds, off = 32;
  memcpy(&ncmds, image + 16, 4);
  for (uint32_t i = 0; i < ncmds && off + 16 <= image_len; ++i) {
    uint32_t cmd, csz, dataoff;
    memcpy(&cmd, image + off, 4);
    memcpy(&csz, image + off + 4, 4);
    if (cmd == 0x1d) {  // LC_CODE_SIGNATURE
      memcpy(&dataoff, image + off + 8, 4);
      const uint8_t* sb = image + dataoff;
      for (uint32_t k = 0; k < be32(sb + 8); ++k) {
        if (be32(sb + 12 + k * 8) != 0) continue;  // CSSLOT_CODEDIRECTORY
        uint8_t* cd = image + dataoff + be32(sb + 16 + k * 8);
        ident = (char*)cd + be32(cd + 20);
        return ident[0] != 0;
      }
    }
    off += csz;
  }
  return 0;
}

// Puts a copy of this program signed as "<tag><identifier minus its first letter>" at
// path, replacing what is there (a new file, renamed over the old one, as installers do).
static void install(const char* path, char tag, char* expect, size_t cap) {
  const char saved = ident[0];
  ident[0] = tag;
  snprintf(expect, cap, "%s", ident);
  char tmp[1100];
  snprintf(tmp, sizeof tmp, "%s.new", path);
  int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0755);
  int ok = fd >= 0 && write(fd, image, image_len) == (ssize_t)image_len;
  if (fd >= 0) close(fd);
  ident[0] = saved;
  check(ok && rename(tmp, path) == 0, expect);
}

// Starts path in "wait" mode and returns once it runs; it ends when *hold is closed.
static pid_t start(const char* path, int* hold) {
  int in[2], ready[2];
  pipe(in);
  pipe(ready);
  posix_spawn_file_actions_t fa;
  posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_adddup2(&fa, in[0], 0);
  posix_spawn_file_actions_adddup2(&fa, ready[1], 1);
  posix_spawn_file_actions_addclose(&fa, in[1]);
  posix_spawn_file_actions_addclose(&fa, ready[0]);
  char* argv[] = {(char*)path, "wait", NULL};
  pid_t pid = 0;
  int r = posix_spawn(&pid, path, &fa, NULL, argv, environ);
  posix_spawn_file_actions_destroy(&fa);
  close(in[0]);
  close(ready[1]);
  char c = 0;
  if (r || read(ready[0], &c, 1) != 1 || c != 'r') pid = 0;
  close(ready[0]);
  *hold = in[1];
  return pid;
}

static int has_identity(pid_t pid, const char* want) {
  uint8_t buf[300] = {0};
  if (csops(pid, CS_OPS_IDENTITY, buf, sizeof buf)) return 0;
  printf("     pid %d: %s\n", pid, (const char*)buf + 8);
  return strcmp((const char*)buf + 8, want) == 0;
}

int main(int argc, char** argv, char** envp, char** apple) {
  (void)envp;
  setvbuf(stdout, NULL, _IONBF, 0);
  if (argc > 1 && !strcmp(argv[1], "wait")) {
    char c;
    write(1, "r", 1);
    while (read(0, &c, 1) > 0) {}
    return 0;
  }
  check(read_self(), "this program's signing identifier");
  if (failures) return 1;

  char dir[] = "/tmp/csreplace_XXXXXX";
  check(mkdtemp(dir) != NULL, dir);
  char path[1024], old_id[256], new_id[256];
  snprintf(path, sizeof path, "%s/prog", dir);
  install(path, 'A', old_id, sizeof old_id);
  int hold1, hold2, hold3;
  pid_t old1 = start(path, &hold1), old2 = start(path, &hold2);
  check(old1 > 0 && old2 > 0, "two processes of the old build run");
  check(has_identity(old1, old_id), "the first, asked before the update, has the old signature");

  install(path, 'B', new_id, sizeof new_id);
  check(has_identity(old2, old_id), "the second, first asked after the update, keeps the old signature");
  check(has_identity(old1, old_id), "the first still has the old signature");
  pid_t new1 = start(path, &hold3);
  check(new1 > 0, "a process of the new build runs");
  check(has_identity(new1, new_id), "it has the new signature");
  check(has_identity(old2, old_id), "the old ones keep theirs beside it");

  // Deferred CDHash and SuperBlob reads under descriptor exhaustion (EMFILE):
  // self queries borrow the process's own validated executable descriptor and succeed;
  // remote queries fail with EMFILE (never returning an all-zero CDHash or ENOENT) and
  // succeed once a descriptor slot is freed.
  {
    uint8_t want_self[20] = {0}, want_old1[20] = {0};
    check(csops(0, CS_OPS_CDHASH, want_self, sizeof want_self) == 0, "parent self CDHash");
    check(csops(old1, CS_OPS_CDHASH, want_old1, sizeof want_old1) == 0, "parent old1 CDHash");
    pid_t emfile_child = fork();
    check(emfile_child >= 0, "fork EMFILE deferred-csops child");
    if (emfile_child == 0) {
      // Populate cache entries via IDENTITY first so CDHash remains pending (lazy).
      uint8_t idbuf[300] = {0};
      if (csops(0, CS_OPS_IDENTITY, idbuf, sizeof idbuf) != 0) _exit(10);
      if (csops(old1, CS_OPS_IDENTITY, idbuf, sizeof idbuf) != 0) _exit(11);
      // Exhaust host descriptor slots until EMFILE.
      int prev_dup = -1, last_dup = -1;
      for (;;) {
        int d = dup(0);
        if (d < 0) {
          if (errno != EMFILE) _exit(12);
          break;
        }
        prev_dup = last_dup;
        last_dup = d;
      }
      // Self CDHash and BLOB must succeed by borrowing the process's own image fd.
      uint8_t got[20] = {0};
      if (csops(0, CS_OPS_CDHASH, got, sizeof got) != 0 || memcmp(got, want_self, 20) != 0)
        _exit(13);
      uint8_t blob_hdr[8] = {0};
      if (csops(0, CS_OPS_BLOB, blob_hdr, sizeof blob_hdr) != -1 || errno != ERANGE) _exit(14);
      uint32_t blen = be32(blob_hdr + 4);
      uint8_t* blob = malloc(blen);
      if (!blob || csops(0, CS_OPS_BLOB, blob, blen) != 0 || be32(blob) != 0xfade0cc0) _exit(15);
      free(blob);
      // Remote CDHash and BLOB must fail with EMFILE (not 0 + all-zeroes, not ENOENT).
      errno = 0;
      if (csops(old1, CS_OPS_CDHASH, got, sizeof got) != -1 || errno != EMFILE) _exit(16);
      errno = 0;
      uint8_t rblob[65536];
      if (csops(old1, CS_OPS_BLOB, rblob, sizeof rblob) != -1 || errno != EMFILE) _exit(17);
      // Cold-cache remote STATUS and VALIDATION_CATEGORY for new1 under EMFILE must fail
      // with EMFILE without caching an empty/platform signature that would poison later calls.
      uint32_t rflags = 0, rcat = 0;
      errno = 0;
      if (csops(new1, CS_OPS_STATUS, &rflags, sizeof rflags) != -1 || errno != EMFILE) _exit(19);
      errno = 0;
      if (csops(new1, CS_OPS_VALIDATION_CATEGORY, &rcat, sizeof rcat) != -1 || errno != EMFILE)
        _exit(20);
      // Free two slots (pidfd_open + pidfd_getfd) and verify pending remote CDHash and
      // cold-cache remote STATUS / VALIDATION_CATEGORY / IDENTITY recover cleanly.
      if (prev_dup >= 0) close(prev_dup);
      if (last_dup >= 0) close(last_dup);
      if (csops(old1, CS_OPS_CDHASH, got, sizeof got) != 0 || memcmp(got, want_old1, 20) != 0)
        _exit(18);
      if (csops(new1, CS_OPS_STATUS, &rflags, sizeof rflags) != 0 || (rflags & 0x02000000u) == 0)
        _exit(21);
      if (csops(new1, CS_OPS_VALIDATION_CATEGORY, &rcat, sizeof rcat) != 0 || rcat == 0) _exit(22);
      memset(idbuf, 0, sizeof idbuf);
      if (csops(new1, CS_OPS_IDENTITY, idbuf, sizeof idbuf) != 0 ||
          strcmp((const char*)idbuf + 8, new_id) != 0)
        _exit(23);
      _exit(0);
    }
    int st = 0;
    check(waitpid(emfile_child, &st, 0) == emfile_child && WIFEXITED(st) && WEXITSTATUS(st) == 0,
          "deferred CDHash/BLOB under EMFILE succeeds for self and propagates error for remote");
  }

  close(hold1);
  close(hold2);
  close(hold3);
  int status;
  waitpid(old1, &status, 0);
  waitpid(old2, &status, 0);
  waitpid(new1, &status, 0);
  unlink(path);
  rmdir(dir);

  // Verify csops / csops_audittoken EFAULT, ERANGE, audit_token validation, and executable_cdhash.
  {
    uint32_t flags = 0;
    errno = 0;
    check(csops(0, CS_OPS_STATUS, (void*)0x1000, sizeof flags) == -1 && errno == EFAULT,
          "csops STATUS with unmapped buffer returns EFAULT");
    errno = 0;
    check(csops(0, CS_OPS_CDHASH, (void*)0x1000, 20) == -1 && errno == EFAULT,
          "csops CDHASH with unmapped buffer returns EFAULT");
    errno = 0;
    check(csops(0, CS_OPS_STATUS, &flags, 2) == -1 && errno == ERANGE,
          "csops STATUS with short buffer returns ERANGE");

    audit_token_t tok = {{0}};
    mach_msg_type_number_t count = TASK_AUDIT_TOKEN_COUNT;
    kern_return_t kr = task_info(mach_task_self(), TASK_AUDIT_TOKEN, (task_info_t)&tok, &count);
    check(kr == KERN_SUCCESS && csops_audittoken(0, CS_OPS_STATUS, &flags, sizeof flags, &tok) == 0,
          "csops_audittoken succeeds with self audit token");

    audit_token_t bad_pid_tok = tok;
    bad_pid_tok.val[5] = getpid() + 1;
    errno = 0;
    check(csops_audittoken(0, CS_OPS_STATUS, &flags, sizeof flags, &bad_pid_tok) == -1 && errno == ESRCH,
          "csops_audittoken rejects mismatched audit_token pid with ESRCH");

    audit_token_t bad_ver_tok = tok;
    bad_ver_tok.val[7] = 9999;
    errno = 0;
    check(csops_audittoken(0, CS_OPS_STATUS, &flags, sizeof flags, &bad_ver_tok) == -1 && errno == ESRCH,
          "csops_audittoken rejects mismatched audit_token pidversion with ESRCH");

    errno = 0;
    check(csops_audittoken(0, CS_OPS_STATUS, &flags, sizeof flags, (audit_token_t*)0x1000) == -1 &&
              errno == EFAULT,
          "csops_audittoken with unmapped token pointer returns EFAULT");

    uint8_t cdhash[20] = {0};
    int have_cdhash = csops(0, CS_OPS_CDHASH, cdhash, sizeof cdhash) == 0;
    int cdhash_nonzero = 0;
    for (int i = 0; i < 20; ++i) cdhash_nonzero |= cdhash[i];
    char want_apple[64] = {0};
    strcpy(want_apple, "executable_cdhash=");
    for (int i = 0; i < 20; ++i) sprintf(want_apple + 18 + i * 2, "%02x", cdhash[i]);
    int found_apple = 0;
    for (char** p = apple; p && *p; ++p) {
      if (strcmp(*p, want_apple) == 0) {
        found_apple = 1;
        break;
      }
    }
    check(have_cdhash && cdhash_nonzero && found_apple,
          "apple[] executable_cdhash matches non-zero csops CDHASH");
  }

  if (failures) return 1;
  printf("done\n");
  return 0;
}
