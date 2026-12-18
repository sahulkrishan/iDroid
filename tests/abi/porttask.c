// SPDX-License-Identifier: GPL-3.0-or-later

// The task argument of the Mach port calls when it is no task control port, the checks
// mach_port_extract_right makes of the name and disposition, what a receiver blocked on a
// port gets when the receive right goes from under it, and a receive right that leaves its
// space leaving its port set behind.
#include <mach/mach.h>
#include <pthread.h>
#include <stdatomic.h>
#include <unistd.h>

#include "abi.h"

static mach_port_t self;

static mach_port_t receive_right(void) {
  mach_port_t p = MACH_PORT_NULL;
  mach_port_allocate(self, MACH_PORT_RIGHT_RECEIVE, &p);
  return p;
}

static mach_port_t with_send(mach_port_t p) {
  mach_port_insert_right(self, p, p, MACH_MSG_TYPE_MAKE_SEND);
  return p;
}

// Every task-taking call with `task` as the task, on a port of this task's whose name it is
// given: what each answers, and what this task still holds of the port after them all.
static void as_task(const char* what, mach_port_t task) {
  mach_port_t own = with_send(receive_right()), n = MACH_PORT_NULL, out = MACH_PORT_NULL;
  mach_port_type_t type = 0;
  mach_msg_type_name_t out_type = 0;
  char key[96];
  kern_return_t ka = mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &n);
  kern_return_t kt = mach_port_type(task, own, &type);
  kern_return_t km = mach_port_mod_refs(task, own, MACH_PORT_RIGHT_RECEIVE, -1);
  kern_return_t kd = mach_port_deallocate(task, own);
  kern_return_t ki = mach_port_insert_right(task, own, own, MACH_MSG_TYPE_MAKE_SEND);
  kern_return_t ke = mach_port_extract_right(task, own, MACH_MSG_TYPE_MAKE_SEND, &out, &out_type);
  snprintf(key, sizeof key, "%s as the task", what);
  REC(key, "allocate %#x, type %#x, mod_refs %#x, deallocate %#x, insert_right %#x, extract_right %#x", ka, kt,
      km, kd, ki, ke);
  mach_port_urefs_t send = 0;
  type = 0;
  kern_return_t kr = mach_port_type(self, own, &type);
  kern_return_t ks = mach_port_get_refs(self, own, MACH_PORT_RIGHT_SEND, &send);
  snprintf(key, sizeof key, "%s as the task, this task's port after", what);
  REC(key, "type kr=%#x %#x, send refs kr=%#x %u", kr, type, ks, send);
  mach_port_mod_refs(self, own, MACH_PORT_RIGHT_RECEIVE, -1);
  mach_port_deallocate(self, own);
}

static void extract(const char* what, mach_port_t name, mach_msg_type_name_t disposition) {
  mach_port_t out = MACH_PORT_NULL;
  mach_msg_type_name_t out_type = 0;
  kern_return_t kr = mach_port_extract_right(self, name, disposition, &out, &out_type);
  char key[96];
  snprintf(key, sizeof key, "extract %s", what);
  if (kr) REC(key, "kr=%#x", kr);
  else REC(key, "kr=0 dead %d type %u", out == MACH_PORT_DEAD, out_type);
}

// A receiver blocked on `name`: what it gets. Its timeout (10 s) is a safety net only, for a
// kernel that would not wake it: MACH_RCV_TIMED_OUT is then its record, and the test goes on.
struct blocked {
  mach_port_t name;
  thread_act_t thread;
  atomic_int started;
  kern_return_t kr;
};

static void* receive_on(void* arg) {
  struct blocked* b = arg;
  struct {
    mach_msg_header_t h;
    char body[256];
  } m;
  b->thread = mach_thread_self();
  atomic_store(&b->started, 1);
  b->kr = mach_msg(&m.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof m, b->name, 10000, MACH_PORT_NULL);
  return NULL;
}

// Starts a receiver on `name` and waits (5 s at most) until it sleeps in its receive; one
// that is never seen asleep is recorded, under `what`.
static pthread_t block_on(const char* what, struct blocked* b, mach_port_t name) {
  pthread_t t;
  b->name = name;
  b->kr = -1;
  atomic_store(&b->started, 0);
  pthread_create(&t, NULL, receive_on, b);
  int waiting = 0;
  for (int i = 0; i < 500 && !atomic_load(&b->started); ++i) usleep(10000);
  for (int i = 0; i < 500 && atomic_load(&b->started) && waiting < 3; ++i) {
    struct thread_basic_info info;
    mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
    if (thread_info(b->thread, THREAD_BASIC_INFO, (thread_info_t)&info, &count) == KERN_SUCCESS &&
        info.run_state == TH_STATE_WAITING)
      ++waiting;
    else
      waiting = 0;
    usleep(10000);
  }
  if (waiting < 3) {
    char key[96];
    snprintf(key, sizeof key, "blocked receiver, %s, never seen asleep", what);
    REC(key, "started %d", atomic_load(&b->started));
  }
  return t;
}

static void blocked_gets(const char* what, struct blocked* b, pthread_t t) {
  pthread_join(t, NULL);
  char key[96];
  snprintf(key, sizeof key, "blocked receiver, %s", what);
  REC(key, "kr=%#x", b->kr);
  mach_port_deallocate(self, b->thread);
}

// Sends `right` (MOVE_RECEIVE) to `to` in a port descriptor.
static kern_return_t send_receive_right(mach_port_t to, mach_port_t right) {
  struct {
    mach_msg_header_t h;
    mach_msg_body_t b;
    mach_msg_port_descriptor_t d;
  } s = {0};
  s.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0) | MACH_MSGH_BITS_COMPLEX;
  s.h.msgh_size = sizeof s;
  s.h.msgh_remote_port = to;
  s.b.msgh_descriptor_count = 1;
  s.d.name = right;
  s.d.disposition = MACH_MSG_TYPE_MOVE_RECEIVE;
  s.d.type = MACH_MSG_PORT_DESCRIPTOR;
  return mach_msg(&s.h, MACH_SEND_MSG, sizeof s, 0, MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
}

static void set_status(const char* key, mach_port_t port) {
  mach_port_status_t st = {0};
  mach_msg_type_number_t n = MACH_PORT_RECEIVE_STATUS_COUNT;
  kern_return_t kr = mach_port_get_attributes(self, port, MACH_PORT_RECEIVE_STATUS, (mach_port_info_t)&st, &n);
  REC(key, "kr=%#x mps_pset=%u", kr, st.mps_pset);
}

int main(void) {
  self = mach_task_self();

  // The task argument. A name with no send right fails the trap with MACH_SEND_INVALID_DEST,
  // and so does the MIG message libsyscall falls back to; a send right to a kernel object
  // that is no task control port is KERN_INVALID_TASK. Never this task's own port.
  mach_port_t dead = MACH_PORT_NULL, task_name = MACH_PORT_NULL;
  mach_port_allocate(self, MACH_PORT_RIGHT_DEAD_NAME, &dead);
  as_task("MACH_PORT_NULL", MACH_PORT_NULL);
  as_task("a dead name", dead);
  mach_port_t ronly = receive_right(), set = MACH_PORT_NULL;
  mach_port_allocate(self, MACH_PORT_RIGHT_PORT_SET, &set);
  as_task("a receive right alone", ronly);
  as_task("a port set", set);
  kern_return_t kr = task_name_for_pid(self, getpid(), &task_name);
  REC("task_name_for_pid", "kr=%#x", kr);
  if (kr == KERN_SUCCESS) as_task("this task's name port", task_name);
  mach_port_t thread = mach_thread_self();
  as_task("this thread's port", thread);
  as_task("mach_task_self", self);

  // mach_port_extract_right's checks, on this task's own names.
  mach_port_t r = receive_right(), s = with_send(receive_right());
  extract("bad disposition", r, 5);
  extract("disposition 15", r, 15);
  extract("disposition 22", r, 22);
  extract("MACH_PORT_NULL, bad disposition", MACH_PORT_NULL, 5);
  extract("MACH_PORT_NULL", MACH_PORT_NULL, MACH_MSG_TYPE_COPY_SEND);
  extract("MACH_PORT_DEAD", MACH_PORT_DEAD, MACH_MSG_TYPE_COPY_SEND);
  extract("a name not held", 0x7f7f03, MACH_MSG_TYPE_COPY_SEND);
  mach_port_mod_refs(self, dead, MACH_PORT_RIGHT_DEAD_NAME, 2);  // three references
  extract("dead name, MAKE_SEND", dead, MACH_MSG_TYPE_MAKE_SEND);
  extract("dead name, MAKE_SEND_ONCE", dead, MACH_MSG_TYPE_MAKE_SEND_ONCE);
  extract("dead name, MOVE_RECEIVE", dead, MACH_MSG_TYPE_MOVE_RECEIVE);
  extract("dead name, COPY_SEND", dead, MACH_MSG_TYPE_COPY_SEND);
  mach_port_urefs_t refs = 0;
  mach_port_get_refs(self, dead, MACH_PORT_RIGHT_DEAD_NAME, &refs);
  REC("dead name after COPY_SEND", "refs %u", refs);
  extract("dead name, MOVE_SEND", dead, MACH_MSG_TYPE_MOVE_SEND);
  extract("dead name, MOVE_SEND_ONCE", dead, MACH_MSG_TYPE_MOVE_SEND_ONCE);
  refs = 0;
  mach_port_get_refs(self, dead, MACH_PORT_RIGHT_DEAD_NAME, &refs);
  REC("dead name after the moves", "refs %u", refs);
  extract("receive right alone, COPY_SEND", r, MACH_MSG_TYPE_COPY_SEND);
  extract("receive right alone, MOVE_SEND", r, MACH_MSG_TYPE_MOVE_SEND);
  extract("receive right alone, MOVE_SEND_ONCE", r, MACH_MSG_TYPE_MOVE_SEND_ONCE);
  extract("receive right, MAKE_SEND_ONCE", r, MACH_MSG_TYPE_MAKE_SEND_ONCE);
  extract("port set, MOVE_RECEIVE", set, MACH_MSG_TYPE_MOVE_RECEIVE);
  extract("port set, COPY_SEND", set, MACH_MSG_TYPE_COPY_SEND);
  extract("send right, COPY_SEND", s, MACH_MSG_TYPE_COPY_SEND);
  extract("thread port, MAKE_SEND", thread, MACH_MSG_TYPE_MAKE_SEND);
  extract("thread port, MAKE_SEND_ONCE", thread, MACH_MSG_TYPE_MAKE_SEND_ONCE);
  extract("thread port, COPY_SEND", thread, MACH_MSG_TYPE_COPY_SEND);
  extract("task port, MAKE_SEND", self, MACH_MSG_TYPE_MAKE_SEND);
  extract("task port, COPY_SEND", self, MACH_MSG_TYPE_COPY_SEND);
  mach_port_deallocate(self, s);  // the extracted send rights
  mach_port_deallocate(self, thread);
  mach_port_deallocate(self, self);

  // A receiver blocked on a port whose receive right goes: MACH_RCV_PORT_CHANGED, whether
  // the right leaves in a message (with or without a send right to keep its name) or dies.
  mach_port_t carrier = receive_right();
  struct blocked b;
  pthread_t t = block_on("sent away", &b, receive_right());
  REC("send the receive right away", "kr=%#x", send_receive_right(carrier, b.name));
  blocked_gets("its receive right sent away", &b, t);
  t = block_on("sent away, send kept", &b, with_send(receive_right()));
  REC("send the receive right away, its send right kept", "kr=%#x", send_receive_right(carrier, b.name));
  blocked_gets("its receive right sent away, a send right kept", &b, t);
  mach_port_deallocate(self, b.name);
  t = block_on("destroyed", &b, receive_right());
  REC("destroy the receive right", "kr=%#x", mach_port_mod_refs(self, b.name, MACH_PORT_RIGHT_RECEIVE, -1));
  blocked_gets("its receive right destroyed", &b, t);
  t = block_on("destroyed, send kept", &b, with_send(receive_right()));
  REC("destroy the receive right, a send right kept", "kr=%#x",
      mach_port_mod_refs(self, b.name, MACH_PORT_RIGHT_RECEIVE, -1));
  blocked_gets("its receive right destroyed, a send right kept", &b, t);
  mach_port_deallocate(self, b.name);
  mach_port_t bset = MACH_PORT_NULL;
  mach_port_allocate(self, MACH_PORT_RIGHT_PORT_SET, &bset);
  t = block_on("set destroyed", &b, bset);
  REC("destroy the port set", "kr=%#x", mach_port_mod_refs(self, bset, MACH_PORT_RIGHT_PORT_SET, -1));
  blocked_gets("its port set destroyed", &b, t);
  mach_port_mod_refs(self, carrier, MACH_PORT_RIGHT_RECEIVE, -1);  // and the rights it holds

  // A receive right that leaves its space leaves its port set: extracted (its send right keeps
  // its name, and the right comes back by it), it is in no set, and the set takes none of its
  // messages.
  mach_port_t member = with_send(receive_right()), out = MACH_PORT_NULL;
  mach_msg_type_name_t out_type = 0;
  REC("insert member", "kr=%#x", mach_port_insert_member(self, member, set));
  set_status("member before", member);
  kr = mach_port_extract_right(self, member, MACH_MSG_TYPE_MOVE_RECEIVE, &out, &out_type);
  mach_port_type_t type = 0;
  mach_port_type(self, member, &type);
  REC("extract the member's receive right", "kr=%#x same name %d type %u, the name's rights %#x", kr, out == member,
      out_type, type);
  set_status("member after", member);
  struct {
    mach_msg_header_t h;
    char body[64];
  } m = {0};
  m.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
  m.h.msgh_size = sizeof m.h;
  m.h.msgh_remote_port = member;
  m.h.msgh_id = 0x7171;
  REC("a message to it", "kr=%#x", mach_msg(&m.h, MACH_SEND_MSG, sizeof m.h, 0, MACH_PORT_NULL, 0, MACH_PORT_NULL));
  REC("the set receives", "kr=%#x",
      mach_msg(&m.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof m, set, 0, MACH_PORT_NULL));
  REC("the port receives", "kr=%#x id %#x",
      mach_msg(&m.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof m, member, 0, MACH_PORT_NULL), m.h.msgh_id);

  // MOVE_SEND of the last reference to this task's own task port or thread port: XNU pins
  // those in their task's space, and the name stays.
  mach_port_t pinned[2] = {self, mach_thread_self()};
  const char* pinned_what[2] = {"task port", "thread port"};
  for (int i = 0; i < 2; ++i) {
    char key[96];
    mach_port_urefs_t urefs = 0;
    mach_port_get_refs(self, pinned[i], MACH_PORT_RIGHT_SEND, &urefs);
    if (urefs > 1) mach_port_mod_refs(self, pinned[i], MACH_PORT_RIGHT_SEND, -(mach_port_delta_t)(urefs - 1));
    urefs = 0;
    mach_port_get_refs(self, pinned[i], MACH_PORT_RIGHT_SEND, &urefs);
    snprintf(key, sizeof key, "%s, its references", pinned_what[i]);
    REC(key, "%u", urefs);
    snprintf(key, sizeof key, "%s, MOVE_SEND of the last reference", pinned_what[i]);
    extract(key, pinned[i], MACH_MSG_TYPE_MOVE_SEND);
    type = 0;
    kr = mach_port_type(self, pinned[i], &type);
    snprintf(key, sizeof key, "%s, after", pinned_what[i]);
    REC(key, "type kr=%#x %#x", kr, type);
  }
  ABI_END();
  return 0;
}
