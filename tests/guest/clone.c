// SPDX-License-Identifier: GPL-3.0-or-later

// clonefile of a file and of a directory tree (how the system apps are installed), and
// the extended stat.
#include <errno.h>
#include <fcntl.h>
#include <removefile.h>
#include <stdio.h>
#include <string.h>
#include <sys/clonefile.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

int main(void) {
  removefile("/tmp/clone-test", NULL, REMOVEFILE_RECURSIVE);
  int bad = 0;
  mkdir("/tmp/clone-test", 0755);
  mkdir("/tmp/clone-test/src", 0750);
  mkdir("/tmp/clone-test/src/sub", 0700);
  int f = open("/tmp/clone-test/src/sub/file", O_CREAT | O_WRONLY, 0640);
  static char data[300000];
  memset(data, 'x', sizeof data);
  write(f, data, sizeof data);
  struct timeval times[] = {{1234567890, 1000}, {1334567890, 2000}};
  bad += futimes(f, times) != 0;
  close(f);
  symlink("sub/file", "/tmp/clone-test/src/link");

  // A staged bundle can contain nested extensions alongside ordinary files.
  bad += mkdir("/tmp/clone-test/src/PlugIns", 0755) != 0;
  bad += mkdir("/tmp/clone-test/src/PlugIns/Widget.appex", 0755) != 0;
  bad += mkdir("/tmp/clone-test/src/PlugIns/Widget.appex/Resources", 0755) != 0;
  f = open("/tmp/clone-test/src/PlugIns/Widget.appex/Resources/title", O_CREAT | O_WRONLY, 0644);
  bad += f < 0 || write(f, "Title", 5) != 5;
  if (f >= 0) close(f);

  int r = clonefile("/tmp/clone-test/src", "/tmp/clone-test/dst", 0);
  struct stat a, b;
  stat("/tmp/clone-test/src/sub/file", &a);
  int rs = stat("/tmp/clone-test/dst/sub/file", &b);
  bad += rs || b.st_atime != times[0].tv_sec || b.st_atimespec.tv_nsec != times[0].tv_usec * 1000 ||
         b.st_mtime != times[1].tv_sec || b.st_mtimespec.tv_nsec != times[1].tv_usec * 1000;
  char target[64] = {0};
  readlink("/tmp/clone-test/dst/link", target, sizeof target - 1);
  struct stat ds, dd;
  stat("/tmp/clone-test/src/sub", &ds);
  stat("/tmp/clone-test/dst/sub", &dd);
  printf("tree: %d; file %d size %lld mode %o; link -> %s; dir mode %o\n", r, rs, (long long)b.st_size, b.st_mode & 0777,
         target, dd.st_mode & 0777);
  bad += r || rs || b.st_size != a.st_size || (b.st_mode & 0777) != 0640 || strcmp(target, "sub/file") ||
         (dd.st_mode & 0777) != 0700;
  f = open("/tmp/clone-test/dst/PlugIns/Widget.appex/Resources/title", O_RDONLY);
  char title[5];
  bad += f < 0 || read(f, title, sizeof title) != sizeof title || memcmp(title, "Title", sizeof title);
  if (f >= 0) close(f);

  r = clonefile("/tmp/clone-test/src", "/tmp/clone-test/dst", 0);
  printf("onto an existing name: %d (%s)\n", r, r ? "refused" : "accepted");
  bad += r == 0;

  int fd = open("/tmp/clone-test/src/sub/file", O_RDONLY);
  r = fclonefileat(fd, AT_FDCWD, "/tmp/clone-test/copy", 0);
  rs = stat("/tmp/clone-test/copy", &b);
  printf("by descriptor: %d; size %lld\n", r, (long long)b.st_size);
  bad += r || rs || b.st_size != a.st_size || b.st_mtime != times[1].tv_sec ||
         b.st_mtimespec.tv_nsec != times[1].tv_usec * 1000;
  close(fd);

  // WebKit counts the body once on restart if the hash still has record links.
  const char* blob = "/tmp/clone-test/NetworkCache/Blobs/hash";
  const char* record = "/tmp/clone-test/NetworkCache/Records/key-blob";
  const char* second = "/tmp/clone-test/NetworkCache/Records/second-blob";
  mkdir("/tmp/clone-test/NetworkCache", 0700);
  mkdir("/tmp/clone-test/NetworkCache/Blobs", 0700);
  mkdir("/tmp/clone-test/NetworkCache/Records", 0700);
  bad += rename("/tmp/clone-test/copy", blob) != 0;
  // A normal hard link may be denied, but must never silently become a copy.
  if (link(blob, "/tmp/clone-test/other") == 0) {
    bad += stat(blob, &a) || stat("/tmp/clone-test/other", &b) || a.st_ino != b.st_ino;
    unlink("/tmp/clone-test/other");
  }
  bad += link(blob, record) != 0;
  bad += linkat(AT_FDCWD, blob, AT_FDCWD, record, 0) == 0 || errno != EEXIST;
  bad += linkat(AT_FDCWD, blob, AT_FDCWD, second, 0) != 0;
  bad += stat(blob, &a) || stat(second, &b) || a.st_ino != b.st_ino || a.st_nlink != 3 ||
         b.st_nlink != 3 || a.st_size != sizeof data;
  bad += unlinkat(AT_FDCWD, second, 0) != 0;
  bad += stat(blob, &a) || a.st_nlink != 2;
  bad += unlink(record) != 0;
  bad += stat(blob, &a) || a.st_nlink != 1;

  // Removing the hash first must also leave a live record readable.
  bad += link(blob, record) != 0;
  bad += unlink(blob) != 0;
  fd = open(record, O_RDONLY);
  bad += fstat(fd, &b) || b.st_nlink != 1;
  static char body[sizeof data];
  bad += read(fd, body, sizeof body) != sizeof body || memcmp(body, data, sizeof body);
  bad += unlink(record) != 0;
  bad += fstat(fd, &b) || b.st_nlink != 0;
  close(fd);

  printf(bad ? "FAILED\n" : "done\n");
  return 0;
}
