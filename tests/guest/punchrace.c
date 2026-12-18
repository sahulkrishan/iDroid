// SPDX-License-Identifier: GPL-3.0-or-later

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int target, writable, readonly;
static atomic_int running;

static void* replace(void* unused) {
  (void)unused;
  do {
    assert(dup2(readonly, target) == target);
    assert(dup2(writable, target) == target);
  } while (atomic_load(&running));
  return NULL;
}

int main(void) {
  char a[] = "/tmp/puncha.XXXXXX", b[] = "/tmp/punchb.XXXXXX";
  writable = mkstemp(a);
  int seed = mkstemp(b);
  readonly = open(b, O_RDONLY);
  target = dup(writable);
  assert(writable >= 0 && seed >= 0 && readonly >= 0 && target >= 0);
  unlink(a);
  unlink(b);
  static char bytes[16384], check[16384];
  memset(bytes, 'a', sizeof bytes);
  assert(write(seed, bytes, sizeof bytes) == sizeof bytes);
  assert(write(writable, bytes, sizeof bytes) == sizeof bytes);
  close(seed);
  atomic_store(&running, 1);
  pthread_t thread;
  assert(!pthread_create(&thread, NULL, replace, NULL));
  fpunchhole_t range = {.fp_length = sizeof bytes};
  for (int i = 0; i < 1000; ++i) {
    int rc = fcntl(target, F_PUNCHHOLE, &range);
    assert(!rc || errno == EPERM);
  }
  atomic_store(&running, 0);
  assert(!pthread_join(thread, NULL));
  assert(pread(readonly, check, sizeof check, 0) == sizeof check);
  assert(!memcmp(bytes, check, sizeof bytes));
  close(target);
  close(readonly);
  close(writable);
  puts("done");
}
