// SPDX-License-Identifier: GPL-3.0-or-later

// Executing a "#!" script directly must enter its interpreter with all words
// from the first line as arguments, a '#' comment ignored, and the original
// arguments after the script path. XNU does one shell activation; a line without
// a terminating newline is not a valid shell image.
//
// The mandatory cases use this test executable as the interpreter, so they do
// not need /bin/sh or /bin/echo. Those real utilities are exercised only when
// the guest provides them.
#include <fcntl.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int make_file(const char* path, const char* text, int mode) {
  int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_TRUNC, mode);
  if (fd < 0) return -1;
  ssize_t n = write(fd, text, strlen(text));
  int closed = close(fd) == 0;
  return n == (ssize_t)strlen(text) && closed ? 0 : -1;
}

static int wait_child(pid_t child, int* status) {
  return waitpid(child, status, 0) == child;
}

static int optional_shell(const char* dir) {
  char script[512], output[512], got[32] = {};
  snprintf(script, sizeof script, "%s/run", dir);
  snprintf(output, sizeof output, "%s/out", dir);
  if (make_file(script, "#!/bin/sh\nprintf 'SHEBANG_OK\\n' > \"$1\"\n", 0755) != 0) return 1;

  pid_t child = fork();
  if (child == 0) {
    execl(script, script, output, (char*)0);
    _exit(127);
  }
  int status = 0;
  int bad = child < 0 || !wait_child(child, &status) || !WIFEXITED(status) || WEXITSTATUS(status) != 0;
  int fd = open(output, O_RDONLY);
  if (fd < 0 || read(fd, got, sizeof got - 1) != 11 || strcmp(got, "SHEBANG_OK\n") != 0) bad = 1;
  if (fd >= 0) close(fd);
  unlink(script);
  unlink(output);
  return bad;
}

static int optional_echo(const char* dir) {
  char script[512], expected[1024] = {};
  snprintf(script, sizeof script, "%s/args", dir);
  if (make_file(script, "#!/bin/echo ONE TWO # ignored", 0755) != 0) return 1;
  snprintf(expected, sizeof expected, "ONE TWO %s ARG\n", script);

  int fds[2];
  if (pipe(fds) != 0) return 1;
  pid_t child = fork();
  if (child == 0) {
    close(fds[0]);
    if (dup2(fds[1], 1) < 0) _exit(127);
    close(fds[1]);
    execl(script, script, "ARG", (char*)0);
    _exit(127);
  }
  close(fds[1]);
  if (child < 0) {
    close(fds[0]);
    return 1;
  }
  char got[1024] = {};
  size_t used = 0;
  for (;;) {
    ssize_t n = read(fds[0], got + used, sizeof got - 1 - used);
    if (n <= 0) break;
    used += (size_t)n;
    if (used == sizeof got - 1) break;
  }
  close(fds[0]);
  int status = 0;
  int bad = !wait_child(child, &status) || !WIFEXITED(status) || WEXITSTATUS(status) != 0 ||
            strcmp(got, expected) != 0;
  if (bad) printf("shebang arguments: got '%s'\n", got);
  unlink(script);
  return bad;
}

static int self_path(char* out, size_t cap) {
  char path[PATH_MAX];
  uint32_t size = sizeof path;
  if (_NSGetExecutablePath(path, &size) != 0) return -1;
  char resolved[PATH_MAX];
  if (!realpath(path, resolved) || strlen(resolved) >= cap) return -1;
  strcpy(out, resolved);
  return 0;
}

// Runs script with this executable as its interpreter. The marker makes the
// child print its received argv instead of running the tests again. Returns -1
// when the fork, file or wait itself failed; otherwise returns the child status.
static int run_self_script_at(const char* script, const char* content, const char* invoke,
                              char* got, size_t cap) {
  if (make_file(script, content, 0755) != 0) return -1;
  int fds[2] = {-1, -1};
  if (got && pipe(fds) != 0) {
    unlink(script);
    return -1;
  }
  fflush(stdout);
  pid_t child = fork();
  if (child == 0) {
    if (got) {
      close(fds[0]);
      if (dup2(fds[1], 1) < 0) _exit(127);
      close(fds[1]);
    }
    setenv("IDROID_SHEBANG_SELF", "1", 1);
    char* args[] = {"CALLER", "USER1", (char*)0};
    execv(invoke, args);
    _exit(127);
  }
  if (child < 0) {
    if (got) {
      close(fds[0]);
      close(fds[1]);
    }
    unlink(script);
    return -1;
  }
  if (got) {
    close(fds[1]);
    size_t used = 0;
    for (;;) {
      ssize_t n = read(fds[0], got + used, cap - 1 - used);
      if (n <= 0) break;
      used += (size_t)n;
      if (used == cap - 1) break;
    }
    got[used] = 0;
    close(fds[0]);
  }
  int status = 0;
  pid_t waited = waitpid(child, &status, 0);
  unlink(script);
  return waited == child ? status : -1;
}

static int run_self_script(const char* script, const char* content, char* got, size_t cap) {
  return run_self_script_at(script, content, script, got, cap);
}

static int self_case(const char* dir, const char* self, const char* name,
                     const char* tail, const char* const* words, int nwords) {
  char script[PATH_MAX + 64], line[PATH_MAX + 256], expected[8192], got[8192] = {};
  snprintf(script, sizeof script, "%s/%s", dir, name);
  if (tail && *tail)
    snprintf(line, sizeof line, "#!%s %s\n", self, tail);
  else
    snprintf(line, sizeof line, "#!%s\n", self);

  int status = run_self_script(script, line, got, sizeof got);
  if (status == -1) {
    printf("shebang %s: setup failed\n", name);
    return 1;
  }
  int bad = !(WIFEXITED(status) && WEXITSTATUS(status) == 0);

  int off = 0;
  off += snprintf(expected + off, sizeof expected - off, "argc=%d\n", nwords + 3);
  off += snprintf(expected + off, sizeof expected - off, "argv[0]=<%s>\n", self);
  for (int i = 0; i < nwords; ++i)
    off += snprintf(expected + off, sizeof expected - off, "argv[%d]=<%s>\n", i + 1, words[i]);
  off += snprintf(expected + off, sizeof expected - off, "argv[%d]=<%s>\n", nwords + 1, script);
  snprintf(expected + off, sizeof expected - off, "argv[%d]=<USER1>\n", nwords + 2);
  if (strcmp(got, expected) != 0) {
    printf("shebang %s argv: got '%s'\n", name, got);
    bad = 1;
  }
  return bad;
}

static int self_no_newline(const char* dir, const char* self) {
  char script[PATH_MAX + 64], line[PATH_MAX + 64];
  snprintf(script, sizeof script, "%s/no-newline", dir);
  snprintf(line, sizeof line, "#!%s NOT_A_SHELL_IMAGE", self);
  int status = run_self_script(script, line, NULL, 0);
  if (status == -1) {
    printf("shebang no-newline: setup failed\n");
    return 1;
  }
  return !WIFEXITED(status) || WEXITSTATUS(status) != 127;
}

static int self_nested(const char* dir, const char* self) {
  char inner[PATH_MAX + 64], outer[PATH_MAX + 64], line[PATH_MAX + 128];
  snprintf(inner, sizeof inner, "%s/inner", dir);
  snprintf(outer, sizeof outer, "%s/outer", dir);
  snprintf(line, sizeof line, "#!%s INNER\n", self);
  if (make_file(inner, line, 0755) != 0) return 1;
  snprintf(line, sizeof line, "#!%s OUTER\n", inner);
  int status = run_self_script(outer, line, NULL, 0);
  unlink(inner);
  if (status == -1) {
    printf("shebang nested: setup failed\n");
    return 1;
  }
  return !WIFEXITED(status) || WEXITSTATUS(status) != 127;
}

static int self_link_case(const char* dir, const char* self, const char* name) {
  char script[PATH_MAX + 64], link[PATH_MAX + 64], line[PATH_MAX + 128], expected[8192],
      got[8192] = {};
  snprintf(script, sizeof script, "%s/%s", dir, name);
  snprintf(link, sizeof link, "%s/link-%s", dir, name);
  snprintf(line, sizeof line, "#!%s\n", self);
  unlink(link);
  if (symlink(script, link) != 0) {
    perror("symlink");
    return 1;
  }
  int status = run_self_script_at(script, line, link, got, sizeof got);
  unlink(link);
  if (status == -1) {
    printf("shebang symlink: setup failed\n");
    return 1;
  }
  int bad = !(WIFEXITED(status) && WEXITSTATUS(status) == 0);
  snprintf(expected, sizeof expected, "argc=3\nargv[0]=<%s>\nargv[1]=<%s>\nargv[2]=<USER1>\n",
           self, link);
  if (strcmp(got, expected) != 0) {
    printf("shebang symlink argv: got '%s'\n", got);
    bad = 1;
  }
  return bad;
}

int main(int argc, char** argv) {
  if (getenv("IDROID_SHEBANG_SELF")) {
    printf("argc=%d\n", argc);
    for (int i = 0; i < argc; ++i) printf("argv[%d]=<%s>\n", i, argv[i]);
    return 0;
  }
  setvbuf(stdout, NULL, _IONBF, 0);
  char dir[] = "/tmp/idroid-shebang.XXXXXX";
  if (!mkdtemp(dir)) { perror("mkdtemp"); return 1; }
  char self[PATH_MAX];
  if (self_path(self, sizeof self) != 0) {
    printf("cannot resolve the test executable\n");
    rmdir(dir);
    return 1;
  }

  const char* words[] = {"ONE", "TWO"};
  int bad = self_case(dir, self, "basic", "", NULL, 0);
  bad |= self_case(dir, self, "args", "ONE TWO", words, 2);
  bad |= self_case(dir, self, "hash", "ONE TWO # ignored", words, 2);
  bad |= self_no_newline(dir, self);
  bad |= self_nested(dir, self);
  bad |= self_link_case(dir, self, "link-target");

  if (access("/bin/sh", X_OK) == 0) bad |= optional_shell(dir);
  if (access("/bin/echo", X_OK) == 0) bad |= optional_echo(dir);

  printf("shebang: %s\n", bad ? "failed" : "ok");
  puts(bad ? "FAILED" : "done");
  rmdir(dir);
  return bad;
}
