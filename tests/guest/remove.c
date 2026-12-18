// SPDX-License-Identifier: GPL-3.0-or-later

// Darwin's rm(1) uses the private AT_REMOVEDIR_DATALESS flag (0x100) for
// directories, not only AT_REMOVEDIR (0x80). Both must remove an empty directory.
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef AT_REMOVEDIR_DATALESS
#define AT_REMOVEDIR_DATALESS 0x100
#endif

int main(void) {
  char dataless[] = "/tmp/idroid-remove-dataless.XXXXXX";
  char classical[] = "/tmp/idroid-remove-classical.XXXXXX";
  int bad = 0;

  if (!mkdtemp(dataless)) { perror("mkdtemp dataless"); return 1; }
  if (unlinkat(AT_FDCWD, dataless, AT_REMOVEDIR_DATALESS) != 0) {
    perror("unlinkat(AT_REMOVEDIR_DATALESS)");
    bad = 1;
  } else {
    struct stat st;
    if (lstat(dataless, &st) == 0 || errno != ENOENT) {
      printf("dataless directory still exists\n");
      bad = 1;
    }
  }

  if (!mkdtemp(classical)) { perror("mkdtemp classical"); return 1; }
  if (unlinkat(AT_FDCWD, classical, AT_REMOVEDIR) != 0) {
    perror("unlinkat(AT_REMOVEDIR)");
    bad = 1;
  }

  if (access("/bin/rm", X_OK) == 0) {
    char integrated[] = "/tmp/idroid-remove-rm.XXXXXX";
    if (!mkdtemp(integrated)) { perror("mkdtemp integrated"); return 1; }
    char nested_dir[512], nested_file[512];
    snprintf(nested_dir, sizeof nested_dir, "%s/sub", integrated);
    if (mkdir(nested_dir, 0700) != 0) { perror("mkdir nested"); bad = 1; }
    snprintf(nested_file, sizeof nested_file, "%s/sub/file", integrated);
    int nfd = open(nested_file, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (nfd < 0 || write(nfd, "x", 1) != 1) bad = 1;
    if (nfd >= 0) close(nfd);
    pid_t child = fork();
    if (child == 0) {
      execl("/bin/rm", "rm", "-rf", integrated, (char*)0);
      _exit(127);
    }
    int status = 0;
    if (child < 0 || waitpid(child, &status, 0) != child ||
        !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
      printf("rm -rf failed\n");
      bad = 1;
    } else {
      struct stat st;
      if (lstat(integrated, &st) == 0 || errno != ENOENT) {
        printf("rm -rf left directory behind\n");
        bad = 1;
      }
    }
  } else {
    printf("rm recursive integration skipped: /bin/rm unavailable\n");
  }

  printf("remove: %s\n", bad ? "failed" : "ok");
  puts(bad ? "FAILED" : "done");
  return bad;
}
