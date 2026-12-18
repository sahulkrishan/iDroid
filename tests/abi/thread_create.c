// SPDX-License-Identifier: GPL-3.0-or-later

// thread_create_running and thread_terminate: a thread of no pthread, started at a state the
// caller gives, and ended by another thread. An app's obfuscation runtime (Netflix's
// NFWebCrypto) makes one to read the system with and ends it, and goes on with what it read.
// The thread has no TSD, so it calls nothing: it says it runs and spins until it is ended.
// thread_terminate also ends such a thread blocked in mach_msg's receive, which takes no
// message after (it stays for the next receiver); it refuses a pthread's thread, a workqueue
// thread included.

#include <dispatch/dispatch.h>
#include <mach/mach.h>
#include <mach/thread_act.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "abi.h"

static _Atomic int started;

static __attribute__((noreturn)) void raw_entry(void) {
  atomic_store_explicit(&started, 1, memory_order_release);
  for (;;) __asm__ volatile("yield");
}

static char stacks[3][65536] __attribute__((aligned(16)));

// The state given in `flavor` (ARM_THREAD_STATE64, or ARM_THREAD_STATE carrying it after its
// header), `short_by` words short of its count.
static kern_return_t create(thread_state_flavor_t flavor, mach_msg_type_number_t short_by, int stack,
                            thread_act_t* t) {
  arm_unified_thread_state_t u;
  memset(&u, 0, sizeof u);
  arm_thread_state64_set_pc_fptr(u.ts_64, &raw_entry);
  arm_thread_state64_set_sp(u.ts_64, (uintptr_t)(stacks[stack] + sizeof stacks[stack]));
  if (flavor == ARM_THREAD_STATE) {
    u.ash.flavor = ARM_THREAD_STATE64;
    u.ash.count = ARM_THREAD_STATE64_COUNT;
    return thread_create_running(mach_task_self(), flavor, (thread_state_t)&u,
                                 ARM_UNIFIED_THREAD_STATE_COUNT - short_by, t);
  }
  return thread_create_running(mach_task_self(), flavor, (thread_state_t)&u.ts_64,
                               ARM_THREAD_STATE64_COUNT - short_by, t);
}

static void run(const char* name, thread_state_flavor_t flavor, int stack) {
  char key[96];
  thread_act_t t = MACH_PORT_NULL;
  atomic_store(&started, 0);
  kern_return_t kr = create(flavor, 0, stack, &t);
  snprintf(key, sizeof key, "create with %s", name);
  REC(key, "kr=%d port=%s", kr, t ? "named" : "null");
  if (kr) return;
  while (!atomic_load_explicit(&started, memory_order_acquire)) sched_yield();
  snprintf(key, sizeof key, "%s thread runs", name);
  REC(key, "yes");
  // The libsystem stub moves the send right into the request: the name is gone after.
  kr = thread_terminate(t);
  snprintf(key, sizeof key, "terminate %s thread", name);
  REC(key, "kr=%d", kr);
  mach_port_type_t type = 0;
  kr = mach_port_type(mach_task_self(), t, &type);
  snprintf(key, sizeof key, "%s thread's name after", name);
  REC(key, "kr=%d type=%#x", kr, type);
  kr = thread_terminate(t);
  snprintf(key, sizeof key, "terminate %s thread again", name);
  REC(key, "kr=%#x", kr);
}

static mach_port_t receive_port;
static _Atomic int receiver;  // 1 receiving, 2 took a message

// A thread of no pthread blocked in mach_msg's receive (which needs no TSD).
static __attribute__((noreturn)) void raw_receive(void) {
  atomic_store_explicit(&receiver, 1, memory_order_release);
  struct {
    mach_msg_header_t h;
    mach_msg_trailer_t t;
  } m;
  for (;;) {
    mach_msg(&m.h, MACH_RCV_MSG, 0, sizeof m, receive_port, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
    atomic_store_explicit(&receiver, 2, memory_order_release);
  }
}

// It is ended in the receive; then a message to its port.
static void blocked_receiver(void) {
  mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &receive_port);
  mach_port_insert_right(mach_task_self(), receive_port, receive_port, MACH_MSG_TYPE_MAKE_SEND);
  arm_thread_state64_t st;
  memset(&st, 0, sizeof st);
  arm_thread_state64_set_pc_fptr(st, &raw_receive);
  arm_thread_state64_set_sp(st, (uintptr_t)(stacks[2] + sizeof stacks[2]));
  thread_act_t t = MACH_PORT_NULL;
  kern_return_t kr = thread_create_running(mach_task_self(), ARM_THREAD_STATE64, (thread_state_t)&st,
                                           ARM_THREAD_STATE64_COUNT, &t);
  REC("create a thread that receives", "kr=%d", kr);
  if (kr) return;
  while (!atomic_load_explicit(&receiver, memory_order_acquire)) sched_yield();
  // Asleep in the receive (5 s at most), as tests/abi/porttask.c waits for its receivers.
  int waiting = 0;
  for (int i = 0; i < 500 && waiting < 3; ++i) {
    struct thread_basic_info info;
    mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
    if (thread_info(t, THREAD_BASIC_INFO, (thread_info_t)&info, &count) == KERN_SUCCESS &&
        info.run_state == TH_STATE_WAITING)
      ++waiting;
    else
      waiting = 0;
    usleep(10000);
  }
  if (waiting < 3) REC("the receiving thread, never seen asleep", "state %d", atomic_load(&receiver));
  REC("terminate it in the receive", "kr=%d", thread_terminate(t));
  mach_msg_header_t h;
  memset(&h, 0, sizeof h);
  h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
  h.msgh_size = sizeof h;
  h.msgh_remote_port = receive_port;
  h.msgh_id = 4242;
  REC("send to its port after", "kr=%#x",
      mach_msg(&h, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof h, 0, MACH_PORT_NULL, 0, MACH_PORT_NULL));
  usleep(100000);
  mach_port_status_t ps;
  mach_msg_type_number_t n = MACH_PORT_RECEIVE_STATUS_COUNT;
  kr = mach_port_get_attributes(mach_task_self(), receive_port, MACH_PORT_RECEIVE_STATUS,
                                (mach_port_info_t)&ps, &n);
  REC("messages queued on it", "kr=%d count=%u", kr, ps.mps_msgcount);
  REC("the ended thread took one", "%s", atomic_load(&receiver) == 2 ? "yes" : "no");
  struct {
    mach_msg_header_t h;
    mach_msg_trailer_t t;
  } m;
  memset(&m, 0, sizeof m);
  kr = mach_msg(&m.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof m, receive_port, 0, MACH_PORT_NULL);
  REC("received here", "kr=%#x id=%d", kr, m.h.msgh_id);
}

static _Atomic int pthread_spin = 1;
static _Atomic mach_port_t pthread_port;

static void* spin(void* arg) {
  (void)arg;
  atomic_store(&pthread_port, mach_thread_self());
  while (atomic_load(&pthread_spin)) sched_yield();
  return NULL;
}

// A pthread's thread, which XNU does not end.
static void pthread_thread(void) {
  pthread_t t;
  pthread_create(&t, NULL, spin, NULL);
  while (!atomic_load(&pthread_port)) sched_yield();
  REC("terminate a pthread's thread", "kr=%d", thread_terminate(atomic_load(&pthread_port)));
  atomic_store(&pthread_spin, 0);
  REC("it goes on and returns", "%s", pthread_join(t, NULL) == 0 ? "yes" : "no");
}

static _Atomic int worker_spin = 1;

// A thread of the dispatch pool (a workqueue thread).
static void workqueue_thread(void) {
  __block mach_port_t w = MACH_PORT_NULL;
  dispatch_semaphore_t s = dispatch_semaphore_create(0);
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
    w = mach_thread_self();
    dispatch_semaphore_signal(s);
    while (atomic_load(&worker_spin)) sched_yield();
  });
  dispatch_semaphore_wait(s, DISPATCH_TIME_FOREVER);
  REC("terminate a workqueue thread", "kr=%d", thread_terminate(w));
  atomic_store(&worker_spin, 0);
}

int main(void) {
  run("ARM_THREAD_STATE64", ARM_THREAD_STATE64, 0);
  run("ARM_THREAD_STATE", ARM_THREAD_STATE, 1);
  thread_act_t t = MACH_PORT_NULL;
  REC("create, a word short", "kr=%d", create(ARM_THREAD_STATE64, 1, 0, &t));
  REC("create, unified a word short", "kr=%d", create(ARM_THREAD_STATE, 1, 0, &t));
  REC("create, flavor 0x63", "kr=%d", create(0x63, 0, 0, &t));
  REC("create, ARM_NEON_STATE64", "kr=%d", create(ARM_NEON_STATE64, 0, 0, &t));
  REC("terminate the task port", "kr=%#x", thread_terminate(mach_task_self()));
  blocked_receiver();
  pthread_thread();
  workqueue_thread();
  ABI_END();
  return 0;
}
