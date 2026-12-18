// SPDX-License-Identifier: GPL-3.0-or-later
//
// Test with an Android NDK compiler for arm64, then run the resulting binary:
// aarch64-linux-android29-clang -O2 -static -ffunction-sections -fdata-sections \
//   -Wl,--gc-sections,--wrap=pthread_create tests/host/displayreleasetest.c -o displayreleasetest
// Section GC drops the JNI entry points; the test needs no display or firmware.
#include "../../app/jni/display.c"
#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>

static atomic_int starts;
extern int __real_pthread_create(pthread_t*, const pthread_attr_t*, void* (*)(void*), void*);
int __wrap_pthread_create(pthread_t* thread, const pthread_attr_t* attrs, void* (*start)(void*), void* arg) {
  atomic_fetch_add(&starts, 1);
  return __real_pthread_create(thread, attrs, start, arg);
}

static struct DisplayPacket receive(int fd) {
  struct pollfd poll_fd = {fd, POLLIN, 0};
  assert(poll(&poll_fd, 1, 2000) == 1 && poll_fd.revents & POLLIN);
  struct DisplayPacket p;
  assert(recv(fd, &p, sizeof p, 0) == sizeof p);
  return p;
}

static uint32_t connect_pair(int pair[2]) {
  assert(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) == 0);
  pthread_mutex_lock(&g_client_lock);
  g_client = pair[0];
  const uint32_t generation = ++g_generation;
  pthread_mutex_unlock(&g_client_lock);
  return generation;
}

static void disconnect(int pair[2]) {
  pthread_mutex_lock(&g_client_lock);
  assert(g_client == pair[0]);
  ++g_generation;
  g_client = -1;
  shutdown(pair[0], SHUT_RDWR);
  pthread_mutex_unlock(&g_client_lock);
  close(pair[0]);
  close(pair[1]);
}

static void enqueue(uint32_t gen, uint32_t seq, int fence) {
  int fd = dup(fence);
  assert(fd >= 0);
  release_frame(gen, seq, fd, 0);
}

static void expect(int fd, uint32_t seq) {
  struct DisplayPacket p = receive(fd);
  assert(p.magic == kDisplayReleased && p.a == seq && p.b == 0);
}

int main(void) {
  int pair[2];
  uint32_t gen = connect_pair(pair);
  int held = eventfd(0, EFD_CLOEXEC), ready = eventfd(1, EFD_CLOEXEC);
  assert(held >= 0 && ready >= 0);
  enqueue(gen, 1, held);
  enqueue(gen, 2, ready);
  expect(pair[1], 2);
  assert(eventfd_write(held, 1) == 0);
  expect(pair[1], 1);
  eventfd_t value;
  assert(eventfd_read(held, &value) == 0);
  const int frames = 120;
  for (int i = 0; i < frames; ++i) {
    enqueue(gen, 20 + i, ready);
    expect(pair[1], 20 + i);
  }
  enqueue(gen, 800, held);
  disconnect(pair);
  uint32_t previous = gen;
  gen = connect_pair(pair);
  assert(eventfd_write(held, 1) == 0);
  enqueue(previous, 801, ready);
  enqueue(gen, 802, ready);
  expect(pair[1], 802);

  int sndbuf = 1024;
  assert(setsockopt(pair[0], SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof sndbuf) == 0);
  int filled = 0;
  while (send_released(pair[0], 900, -1) == 0) ++filled;
  assert(filled > 0 && filled < 100);
  release_frame(gen, 901, -1, 0);
  for (int i = 0; i < filled; ++i) expect(pair[1], 900);
  expect(pair[1], 901);
  int workers = atomic_load(&starts);
  assert(workers == 1);
  printf("120 deferred frames, out-of-order fences, reconnect, and socket backpressure: %d worker starts\n",
         workers);
  disconnect(pair);
  close(held);
  close(ready);
}
