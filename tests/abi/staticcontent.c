// SPDX-License-Identifier: GPL-3.0-or-later
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/event.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include "abi.h"

#ifndef F_SETSTATICCONTENT
#define F_SETSTATICCONTENT 68
#endif

static void probe(int fd, const char *key, int arg) {
  int r = fcntl(fd, F_SETSTATICCONTENT, arg);
  REC(key, "result %d errno %d", r, r ? errno : 0);
}

int main(void) {
  char name[] = "/tmp/staticcontent.XXXXXX";
  int fd = mkstemp(name);
  int ro = open(name, O_RDONLY);
  int wo = open(name, O_WRONLY);
  if (fd < 0 || ro < 0 || wo < 0) return 1;
  unlink(name);

  probe(fd, "reg rw on", 1);
  probe(fd, "reg rw off", 0);
  probe(ro, "reg ro on", 1);
  probe(wo, "reg wo on", 1);
  close(wo);
  close(ro);
  close(fd);

  int dir = open("/tmp", O_RDONLY);
  if (dir < 0) return 1;
  probe(dir, "dir on", 1);
  close(dir);

  char fifo_dir[] = "/tmp/staticfifo.XXXXXX";
  if (!mkdtemp(fifo_dir)) return 1;
  char fifo_path[256];
  snprintf(fifo_path, sizeof fifo_path, "%s/p", fifo_dir);
  if (mkfifo(fifo_path, 0600) != 0) return 1;
  int fifo = open(fifo_path, O_RDWR);
  if (fifo < 0) return 1;
  probe(fifo, "fifo on", 1);
  close(fifo);
  unlink(fifo_path);
  rmdir(fifo_dir);

  int dev = open("/dev/null", O_RDWR);
  if (dev < 0) return 1;
  probe(dev, "devnull on", 1);
  close(dev);

  int pfd[2];
  if (pipe(pfd) != 0) return 1;
  probe(pfd[0], "pipe read", 1);
  probe(pfd[1], "pipe write", 1);
  close(pfd[0]);
  close(pfd[1]);

  int sk = socket(AF_UNIX, SOCK_STREAM, 0);
  if (sk < 0) return 1;
  probe(sk, "socket", 1);
  close(sk);

  int kq = kqueue();
  if (kq < 0) return 1;
  probe(kq, "kqueue", 1);
  close(kq);

  probe(999, "bad fd", 1);

  ABI_END();
  return 0;
}
