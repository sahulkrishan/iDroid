// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of Mach port-set ready indexing (kernel/ipc.cpp): verifies O(1) ready
// selection, FIFO ready-queue fairness, out_more accuracy, multi-set membership, live
// membership/queue/destruction transitions, io_interest callback drops, ready hooks,
// blocked receiver wakeups, and randomized parity against a reference model.
//   scripts/test-host.sh
#include <pthread.h>
#include <unistd.h>

#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <set>
#include <vector>

#include "../../kernel/commpage.h"
#include "../../kernel/ipc.h"
#include "../../kernel/memobj.h"
#include "../../kernel/mig.h"
#include "../../kernel/proc.h"
#include "../../kernel/shm.h"
#include "../../kernel/signals.h"
#include "../../kernel/vm.h"

namespace idroid {
uint32_t g_log_mask = 0;
bool thread_ending() { return false; }
void logf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc(10, stderr);
}
[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc(10, stderr);
  abort();
}
int create_host_thread(pthread_t* t, const pthread_attr_t* attr, void* (*fn)(void*), void* arg) {
  return pthread_create(t, attr, fn, arg);
}
namespace commpage {
uint64_t absolute_time() { return 0; }
}
namespace memobj {
void note_region(uint64_t, uint64_t) {}
void port_gone(uint64_t) {}
void task_gone(int) {}
}  // namespace memobj
namespace vm {
int map_anon(uint64_t* addr, uint64_t size, uint64_t, uint32_t, int) {
  void* p = calloc(1, size ? size : 1);
  if (!p) return 12;
  *addr = reinterpret_cast<uint64_t>(p);
  return 0;
}
int deallocate(uint64_t addr, uint64_t) {
  free(reinterpret_cast<void*>(addr));
  return 0;
}
}  // namespace vm
namespace proc {
Cred g_cred{};
Cred& cred() { return g_cred; }
int32_t asid() { return 100000; }
}  // namespace proc
namespace trap {
int32_t audit_auid_of(int32_t) { return -1; }
}
namespace gpu {
void event_port_gone(uint64_t) {}
}
namespace fileport {
void collect() {}
void port_gone(uint64_t) {}
}
namespace iosurface {
void port_gone(uint32_t) {}
}
namespace mig {
bool parse(Request&) { return false; }
uint64_t serve(trap::Ctx&, Kobj, const Request&, uint8_t*, uint32_t, uint32_t* out_size,
               uint64_t* reply_notifier) {
  *out_size = 0;
  *reply_notifier = 0;
  return 0;
}
}  // namespace mig
}  // namespace idroid

using namespace idroid;

static int failures;

static void check(bool ok, const char* what) {
  if (!ok) {
    fprintf(stderr, "FAIL %s\n", what);
    ++failures;
  } else {
    printf("ok %s\n", what);
  }
}

static uint64_t send_msg(uint32_t dest, uint32_t remote_disp, uint32_t msgid, uint32_t local = 0,
                         uint32_t local_disp = 0, uint32_t body_bytes = 0) {
  uint8_t buf[256] = {};
  uint32_t bits = remote_disp | (local_disp << 8);
  uint32_t sz = 24 + body_bytes;
  memcpy(buf, &bits, 4);
  memcpy(buf + 4, &sz, 4);
  memcpy(buf + 8, &dest, 4);
  memcpy(buf + 12, &local, 4);
  memcpy(buf + 20, &msgid, 4);
  trap::Ctx ctx{};
  ipc::MsgArgs a{};
  a.options = 1;  // MACH_SEND_MSG
  a.bits = bits;
  a.send_size = sz;
  a.remote = dest;
  a.local = local;
  a.id = msgid;
  a.buf = reinterpret_cast<uint64_t>(buf);
  return ipc::mach_msg(ctx, a);
}

static uint64_t recv_one(uint32_t name, uint32_t* out_id = nullptr, uint32_t* out_member = nullptr,
                         bool* out_more = nullptr, uint64_t options = 2, uint32_t cap = 256,
                         uint8_t* raw_out = nullptr) {
  uint8_t buf[256] = {};
  uint32_t sz = 0;
  uint32_t use_cap = cap < sizeof buf ? cap : static_cast<uint32_t>(sizeof buf);
  uint64_t r = ipc::receive_into(name, options, reinterpret_cast<uint64_t>(buf), use_cap, &sz,
                                 out_member, out_more);
  if (r == ipc::MACH_MSG_SUCCESS) {
    if (out_id) memcpy(out_id, buf + 20, 4);
    if (raw_out) memcpy(raw_out, buf, use_cap);
  }
  return r;
}

static bool port_in_any_set(uint32_t name) {
  int32_t st[10] = {};
  uint32_t cnt = 10;
  return ipc::port_get_attributes(name, 2 /*MACH_PORT_RECEIVE_STATUS*/,
                                  reinterpret_cast<uint64_t>(st),
                                  reinterpret_cast<uint64_t>(&cnt)) == 0 &&
         st[0] != 0;
}

static void test_large_set() {
  constexpr int kMembers = 160;
  uint32_t pset = ipc::port_allocate(3);
  uint32_t members[kMembers];
  bool ins_ok = true;
  for (int i = 0; i < kMembers; ++i) {
    members[i] = ipc::port_allocate(1);
    ins_ok &= ipc::port_insert_member(members[i], pset) == 0;
  }
  check(ins_ok, "large set: insert 160 members");

  bool more = true;
  check(!ipc::peek(pset, nullptr) &&
            recv_one(pset, nullptr, nullptr, &more) == ipc::MACH_RCV_TIMED_OUT && !more,
        "large set: empty peek and receive");

  const int picks[] = {0, 63, 64, 127, 128, 159};
  constexpr int kPicks = static_cast<int>(sizeof picks / sizeof picks[0]);
  bool send_ok = true;
  for (int i = 0; i < kPicks; ++i)
    send_ok &= send_msg(members[picks[i]], 20, 0x1000u + static_cast<uint32_t>(i)) == 0;
  check(send_ok, "large set: send to sparse members past index 64");

  bool drain_ok = true;
  for (int i = 0; i < kPicks; ++i) {
    uint32_t pm = 0, id = 0, rm = 0;
    bool peek_ok = ipc::peek(pset, nullptr, &pm) && pm == members[picks[i]];
    uint64_t r = recv_one(pset, &id, &rm, &more);
    drain_ok &= peek_ok && r == 0 && rm == members[picks[i]] &&
                id == 0x1000u + static_cast<uint32_t>(i) && more == (i + 1 < kPicks);
  }
  check(drain_ok, "large set: peek, FIFO delivery, member identity, and out_more match");
  check(!ipc::peek(pset, nullptr) &&
            recv_one(pset, nullptr, nullptr, &more) == ipc::MACH_RCV_TIMED_OUT && !more,
        "large set: empty after drain");

  ipc::port_destroy(ipc::current_task(), pset);
  for (uint32_t m : members) ipc::port_destroy(ipc::current_task(), m);
}

static void test_fifo_fairness() {
  uint32_t pset = ipc::port_allocate(3);
  uint32_t m[4];
  for (int i = 0; i < 4; ++i) {
    m[i] = ipc::port_allocate(1);
    ipc::port_insert_member(m[i], pset);
  }
  // Members are served in the order they became ready, draining each member's burst
  // before advancing to the next ready member (matching existing receive_into contract).
  for (int i = 0; i < 4; ++i)
    for (int k = 0; k < 2; ++k)
      send_msg(m[i], 20, static_cast<uint32_t>(i * 10 + k));

  bool burst_ok = true;
  for (int i = 0; i < 4; ++i) {
    for (int k = 0; k < 2; ++k) {
      uint32_t id = 0, mem = 0;
      bool more = false;
      uint64_t r = recv_one(pset, &id, &mem, &more);
      bool expect_more = !(i == 3 && k == 1);
      burst_ok &= (r == 0 && mem == m[i] && id == static_cast<uint32_t>(i * 10 + k) &&
                   more == expect_more);
    }
  }
  check(burst_ok, "fifo fairness: ready members drain in arrival order with exact out_more");

  // Once m[0] drains and receives a fresh message while m[3] is already waiting, m[0]
  // enters at the tail of the ready queue so high-index m[3] is not starved.
  send_msg(m[0], 20, 100);
  send_msg(m[3], 20, 200);
  uint32_t id = 0, mem = 0;
  bool more = false;
  check(recv_one(pset, &id, &mem, &more) == 0 && mem == m[0] && id == 100 && more,
        "fifo fairness: first turn drains m[0]");
  send_msg(m[0], 20, 101);
  check(recv_one(pset, &id, &mem, &more) == 0 && mem == m[3] && id == 200 && more,
        "fifo fairness: re-enqueued m[0] queues behind waiting m[3]");
  check(recv_one(pset, &id, &mem, &more) == 0 && mem == m[0] && id == 101 && !more,
        "fifo fairness: re-enqueued m[0] delivers next and drains set");

  ipc::port_destroy(ipc::current_task(), pset);
  for (uint32_t p : m) ipc::port_destroy(ipc::current_task(), p);
}

static void test_peek_and_too_large() {
  uint32_t pset = ipc::port_allocate(3);
  uint32_t m0 = ipc::port_allocate(1), m1 = ipc::port_allocate(1);
  ipc::port_insert_member(m0, pset);
  ipc::port_insert_member(m1, pset);

  send_msg(m0, 20, 0x201, 0, 0, 48);
  send_msg(m0, 20, 0x202, 0, 0, 48);
  send_msg(m1, 20, 0x203, 0, 0, 8);

  uint32_t pm1 = 0, pm2 = 0, rm = 0, id = 0;
  bool more = false;
  check(ipc::peek(pset, nullptr, &pm1) && ipc::peek(pset, nullptr, &pm2) && pm1 == m0 && pm2 == m0,
        "peek: repeated peeks keep head member without rotating");

  // MACH_RCV_LARGE | MACH_RCV_LARGE_IDENTITY keeps message queued and does not rotate.
  uint64_t r = recv_one(pset, nullptr, &rm, &more, 2 | 0x4 | 0x8, 24);
  check(r == ipc::MACH_RCV_TOO_LARGE && rm == m0 && more &&
            ipc::peek(pset, nullptr, &pm1) && pm1 == m0,
        "MACH_RCV_LARGE: keeps message queued at head with out_more == true");

  // Discard without MACH_RCV_LARGE drops m0's oversized messages, then advances to m1.
  r = recv_one(pset, nullptr, &rm, &more, 2, 24);
  check(r == ipc::MACH_RCV_TOO_LARGE && rm == m0 && more,
        "TOO_LARGE discard: drops first oversized message with out_more == true");
  r = recv_one(pset, nullptr, &rm, &more, 2, 24);
  check(r == ipc::MACH_RCV_TOO_LARGE && rm == m0 && more,
        "TOO_LARGE discard: emptying m0 keeps out_more == true while m1 waits");
  check(recv_one(pset, &id, &rm, &more) == 0 && rm == m1 && id == 0x203 && !more &&
            !ipc::peek(pset, nullptr),
        "TOO_LARGE discard: next receive serves m1 and clears readiness");

  // Discard that drops the last send right and fires NO_SENDERS onto another set member.
  uint32_t prev = 0;
  check(ipc::port_insert_right(m0, m0, 20) == 0 &&
            ipc::port_request_notification(m0, 70, 0, m1, 21, &prev) == 0 &&
            send_msg(m0, 17 /*MOVE_SEND*/, 0x204, 0, 0, 48) == 0,
        "TOO_LARGE discard: queue oversized MOVE_SEND with NO_SENDERS targeting peer member");
  r = recv_one(pset, nullptr, &rm, &more, 2, 24);
  check(r == ipc::MACH_RCV_TOO_LARGE && rm == m0 && more,
        "TOO_LARGE discard: out_more stays true when discard enqueues NO_SENDERS in same set");
  check(recv_one(pset, &id, &rm, &more) == 0 && rm == m1 && id == 70 && !more,
        "TOO_LARGE discard: receive peer NO_SENDERS notification through set");

  ipc::port_destroy(ipc::current_task(), pset);
  ipc::port_destroy(ipc::current_task(), m0);
  ipc::port_destroy(ipc::current_task(), m1);
}

static void test_multiset_and_membership_mutations() {
  uint32_t s1 = ipc::port_allocate(3), s2 = ipc::port_allocate(3), s3 = ipc::port_allocate(3);
  uint32_t shared = ipc::port_allocate(1), only1 = ipc::port_allocate(1), solo = ipc::port_allocate(1);

  check(ipc::port_insert_member(shared, s1) == 0 && ipc::port_insert_member(shared, s1) == 11 &&
            ipc::port_insert_member(shared, s2) == 0 && ipc::port_insert_member(shared, s3) == 0 &&
            ipc::port_insert_member(only1, s1) == 0,
        "multiset: insert port into three sets and reject duplicate");

  // Direct receive on member updates readiness across all containing sets.
  send_msg(shared, 20, 0x301);
  send_msg(shared, 20, 0x302);
  uint32_t pm = 0, id = 0, rm = 0;
  bool more = false;
  check(ipc::peek(s1, nullptr, &pm) && pm == shared && ipc::peek(s2, nullptr, &pm) &&
            pm == shared && ipc::peek(s3, nullptr, &pm) && pm == shared,
        "multiset: single enqueue makes port ready in all three sets");
  check(recv_one(shared, &id, nullptr, &more) == 0 && id == 0x301 && more &&
            ipc::peek(s1, nullptr) && ipc::peek(s2, nullptr) && ipc::peek(s3, nullptr),
        "multiset: direct receive leaving one message keeps all sets ready");
  check(recv_one(shared, &id, nullptr, &more) == 0 && id == 0x302 && !more &&
            !ipc::peek(s1, nullptr) && !ipc::peek(s2, nullptr) && !ipc::peek(s3, nullptr),
        "multiset: direct receive emptying port clears all three sets");

  // Receive through one set clears readiness in sibling sets.
  send_msg(shared, 20, 0x303);
  check(recv_one(s2, &id, &rm, &more) == 0 && rm == shared && id == 0x303 && !more &&
            !ipc::peek(s1, nullptr) && !ipc::peek(s2, nullptr) && !ipc::peek(s3, nullptr),
        "multiset: receiving through s2 clears readiness in s1 and s3");

  // Extract while queued removes only from target set; destroy_set preserves sibling sets.
  send_msg(shared, 20, 0x304);
  send_msg(only1, 20, 0x305);
  check(ipc::port_extract_member(shared, s1) == 0 && ipc::port_extract_member(shared, s1) == 12,
        "multiset: extract queued port from s1 (and second extract returns KERN_NOT_IN_SET)");
  check(recv_one(s1, &id, &rm, &more) == 0 && rm == only1 && id == 0x305 && !more &&
            !ipc::peek(s1, nullptr),
        "multiset: s1 sees only remaining ready member after extract");
  check(ipc::peek(s2, nullptr, &pm) && pm == shared && ipc::peek(s3, nullptr, &pm) && pm == shared,
        "multiset: s2 and s3 still see extracted port as ready");

  check(ipc::port_mod_refs(s2, 3 /*PORT_SET*/, -1) == 0 && ipc::peek(s3, nullptr, &pm) &&
            pm == shared && port_in_any_set(shared),
        "multiset: destroying s2 keeps shared ready in s3");
  check(recv_one(s3, &id, &rm, &more) == 0 && rm == shared && id == 0x304 && !more,
        "multiset: receive remaining message via s3");
  check(ipc::port_extract_member(shared, s3) == 0 && !port_in_any_set(shared),
        "multiset: extracting from last set clears mps_pset");

  // Insert a port that already has messages queued.
  send_msg(solo, 20, 0x310);
  check(ipc::port_insert_member(solo, s1) == 0 && ipc::peek(s1, nullptr, &pm) && pm == solo,
        "membership: inserting already-queued port marks set ready immediately");

  // Move queued port from multiple sets (s1 + s3) into a fresh set s4, then out to 0.
  uint32_t s4 = ipc::port_allocate(3);
  check(ipc::port_insert_member(solo, s3) == 0 && ipc::peek(s3, nullptr, &pm) && pm == solo,
        "membership: inserting already-queued port into second set marks it ready too");
  check(ipc::port_move_member(solo, s4) == 0 && !ipc::peek(s1, nullptr) &&
            !ipc::peek(s3, nullptr) && ipc::peek(s4, nullptr, &pm) && pm == solo,
        "membership: port_move_member transfers ready state from old sets to new set");
  check(ipc::port_move_member(solo, 0) == 0 && !ipc::peek(s4, nullptr) &&
            ipc::port_move_member(solo, 0) == 12,
        "membership: port_move_member(..., 0) removes from set and clears ready state");
  check(recv_one(solo, &id, nullptr, &more) == 0 && id == 0x310 && !more,
        "membership: queued message survives extract/move and delivers directly");

  ipc::port_destroy(ipc::current_task(), s1);
  ipc::port_destroy(ipc::current_task(), s3);
  ipc::port_destroy(ipc::current_task(), s4);
  ipc::port_destroy(ipc::current_task(), shared);
  ipc::port_destroy(ipc::current_task(), only1);
  ipc::port_destroy(ipc::current_task(), solo);
}

static void test_destruction_notifications_and_io_callbacks() {
  const int me = ipc::current_task();
  uint32_t pset = ipc::port_allocate(3);

  // 1. Destroying a queued member removes it from the ready queue without hiding peers.
  uint32_t p1 = ipc::port_allocate(1), p2 = ipc::port_allocate(1);
  ipc::port_insert_member(p1, pset);
  ipc::port_insert_member(p2, pset);
  send_msg(p1, 20, 0x401);
  send_msg(p2, 20, 0x402);
  check(ipc::port_destruct(p1, 0, 0) == 0, "destroy queued: destruct first ready member");
  uint32_t id = 0, rm = 0;
  bool more = false;
  check(recv_one(pset, &id, &rm, &more) == 0 && rm == p2 && id == 0x402 && !more &&
            !ipc::peek(pset, nullptr),
        "destroy queued: peer remains ready and out_more drops to false");
  ipc::port_destroy(me, p2);

  // 2. Destroying a member whose queued message holds a send-once reply port in the same set.
  uint32_t victim = ipc::port_allocate(1), reply = ipc::port_allocate(1);
  ipc::port_insert_member(victim, pset);
  ipc::port_insert_member(reply, pset);
  check(send_msg(victim, 20, 0x403, reply, 21 /*MAKE_SEND_ONCE*/) == 0,
        "destroy send-once: queue message carrying send-once reply port in same set");
  check(ipc::port_destruct(victim, 0, 0) == 0, "destroy send-once: destroy victim port");
  check(recv_one(pset, &id, &rm, &more) == 0 && rm == reply && id == 71 /*SEND_ONCE*/ && !more,
        "destroy send-once: set delivers MACH_NOTIFY_SEND_ONCE on reply port cleanly");
  ipc::port_destroy(me, reply);

  // 3. PORT_DESTROYED rescue: dying member leaves set while preserving its queued message.
  uint32_t rescued_src = ipc::port_allocate(1), notify_rx = ipc::port_allocate(1);
  uint32_t prev = 0;
  ipc::port_insert_member(rescued_src, pset);
  ipc::port_insert_member(notify_rx, pset);
  check(ipc::port_request_notification(rescued_src, 69 /*PORT_DESTROYED*/, 0, notify_rx, 21,
                                       &prev) == 0 &&
            send_msg(rescued_src, 20, 0x404) == 0,
        "port-destroyed rescue: arm notification and queue message");
  check(ipc::port_destruct(rescued_src, 0, 0) == 0, "port-destroyed rescue: trigger rescue");
  uint8_t raw[256] = {};
  check(recv_one(pset, &id, &rm, &more, 2, sizeof raw, raw) == 0 && rm == notify_rx && id == 69 &&
            !more,
        "port-destroyed rescue: set sees only rescue notification, not moved port");
  uint32_t rescued = 0;
  memcpy(&rescued, raw + 28, 4);
  check(rescued != 0 && ipc::port_insert_member(rescued, pset) == 0 &&
            recv_one(pset, &id, &rm, &more) == 0 && rm == rescued && id == 0x404 && !more,
        "port-destroyed rescue: re-inserting rescued port immediately delivers preserved message");
  ipc::port_destroy(me, rescued);
  ipc::port_destroy(me, notify_rx);

  // 4. Self-notifying NO_SENDERS during receive_into on a port set reports out_more == true.
  uint32_t self_ns = ipc::port_allocate(1);
  ipc::port_insert_member(self_ns, pset);
  check(ipc::port_insert_right(self_ns, self_ns, 20) == 0 &&
            ipc::port_request_notification(self_ns, 70, 0, self_ns, 21, &prev) == 0 &&
            send_msg(self_ns, 17 /*MOVE_SEND*/, 0x405) == 0,
        "self NO_SENDERS in set: queue MOVE_SEND");
  check(recv_one(pset, &id, &rm, &more) == 0 && rm == self_ns && id == 0x405 && more,
        "self NO_SENDERS in set: out_more == true after copyout enqueues NO_SENDERS");
  check(recv_one(pset, &id, &rm, &more) == 0 && rm == self_ns && id == 70 && !more,
        "self NO_SENDERS in set: second receive drains NO_SENDERS and clears set");
  ipc::port_destroy(me, self_ns);

  // 5. drop_io_callbacks emptying a port in a set clears its ready entry.
  uint32_t wake = ipc::port_allocate(1), reg_reply = ipc::port_allocate(1);
  ipc::port_insert_member(wake, pset);
  uint64_t key = ipc::io_interest_create(wake, 77);
  uint8_t reg[24 + 4 + 12] = {};
  uint32_t rbits = 0x80000000u, rsz = sizeof reg, rid = 0x406, rndesc = 1;
  memcpy(reg, &rbits, 4);
  memcpy(reg + 4, &rsz, 4);
  memcpy(reg + 20, &rid, 4);
  memcpy(reg + 24, &rndesc, 4);
  reg[28 + 10] = 17;  // MOVE_SEND placeholder replaced by reply_notifier
  reg[28 + 11] = 0;   // MACH_MSG_PORT_DESCRIPTOR
  check(key != 0 && ipc::kernel_send(reg_reply, 21, reg, sizeof reg, key) == 0 &&
            recv_one(reg_reply, &id, nullptr, nullptr, 2, sizeof raw, raw) == 0 && id == 0x406,
        "io_interest drop: activate notifier");
  uint32_t notifier = 0;
  memcpy(&notifier, raw + 28, 4);
  uint8_t body[16] = {9, 8, 7, 6};
  uint32_t pm = 0;
  check(notifier != 0 && ipc::io_interest_notify(key, 53, body, sizeof body) &&
            ipc::peek(pset, nullptr, &pm) && pm == wake,
        "io_interest drop: unread callback makes wake port ready in set");
  check(ipc::port_deallocate(notifier) == 0 && !ipc::peek(pset, nullptr) &&
            recv_one(pset, nullptr, nullptr, &more) == ipc::MACH_RCV_TIMED_OUT && !more,
        "io_interest drop: releasing notifier drops callback and clears set readiness");
  ipc::port_destroy(me, wake);
  ipc::port_destroy(me, reg_reply);

  // 6. Cross-task MOVE_RECEIVE extraction of a queued member clears the source task's set.
  const int32_t cpid = 701;
  int child = ipc::task_create_for_spawn(cpid, me);
  check(child >= 0, "cross-task extract: create child task");
  if (child >= 0) {
    ipc::become_task(child);
    uint32_t cset = ipc::port_allocate(3), cmem = ipc::port_allocate(1);
    check(ipc::port_insert_member(cmem, cset) == 0 && send_msg(cmem, 20, 0x407) == 0 &&
              ipc::peek(cset, nullptr, &pm) && pm == cmem,
          "cross-task extract: child set sees queued member");
    ipc::become_task(me);
    uint32_t out = 0, disp = 0;
    check(ipc::port_extract_right(child, cpid, cmem, 16 /*MOVE_RECEIVE*/, &out, &disp) == 0 &&
              disp == 16,
          "cross-task extract: broker extracts queued member receive right");
    ipc::become_task(child);
    check(!ipc::peek(cset, nullptr) &&
              recv_one(cset, nullptr, nullptr, &more) == ipc::MACH_RCV_TIMED_OUT && !more,
          "cross-task extract: child set is immediately non-ready after extraction");
    ipc::become_task(me);
    check(recv_one(out, &id, nullptr, &more) == 0 && id == 0x407 && !more,
          "cross-task extract: broker receives the queued message");
    ipc::port_destroy(me, out);
    // Destroy child task while it still owns a populated port set with queued messages.
    ipc::become_task(child);
    uint32_t extra = ipc::port_allocate(1);
    ipc::port_insert_member(extra, cset);
    send_msg(extra, 20, 0x408);
    ipc::become_task(me);
    ipc::task_destroy(child, cpid);
    check(ipc::pid_of_task(child) == -1, "task_destroy: cleans up populated port set");
  }

  ipc::port_destroy(me, pset);
}

static std::atomic<uint64_t> g_hook_hits{0};
static void test_hook_cb(uint64_t cookie) {
  if (cookie == 0x55aaULL) g_hook_hits.fetch_add(1, std::memory_order_acq_rel);
}

static void test_hooks_and_blocked_waiters() {
  const int me = ipc::current_task();
  uint32_t pset = ipc::port_allocate(3);
  uint32_t m1 = ipc::port_allocate(1), m2 = ipc::port_allocate(1);
  ipc::port_insert_member(m1, pset);

  // set_ready_hook on empty vs ready port set.
  g_hook_hits.store(0, std::memory_order_release);
  ipc::set_ready_batch_hook(nullptr);
  ipc::set_ready_hook(pset, test_hook_cb, 0x55aaULL);
  check(g_hook_hits.load(std::memory_order_acquire) == 0,
        "ready hook: installing on empty port set does not fire immediately");
  ipc::clear_ready_hook(pset, 0x55aaULL);

  send_msg(m1, 20, 0x501);
  g_hook_hits.store(0, std::memory_order_release);
  ipc::set_ready_hook(pset, test_hook_cb, 0x55aaULL);
  check(g_hook_hits.load(std::memory_order_acquire) >= 1,
        "ready hook: installing on ready port set fires immediately");
  ipc::clear_ready_hook(pset, 0x55aaULL);
  uint32_t id = 0;
  recv_one(pset, &id);

  // Blocked receiver wakes when an already-queued port is inserted into the port set.
  struct Waiter {
    uint32_t pset;
    std::atomic<uint64_t> rc{~0ull};
    std::atomic<uint32_t> got_id{0};
  } w{pset};
  auto run_waiter = [](void* arg) -> void* {
    Waiter& st = *static_cast<Waiter*>(arg);
    uint8_t buf[128] = {};
    trap::Ctx ctx{};
    ipc::MsgArgs a{};
    a.options = 2;  // MACH_RCV_MSG, blocking
    a.buf = reinterpret_cast<uint64_t>(buf);
    a.rcv_size = sizeof buf;
    a.rcv_name = st.pset;
    uint64_t r = ipc::mach_msg(ctx, a);
    uint32_t mid = 0;
    if (r == 0) memcpy(&mid, buf + 20, 4);
    st.got_id.store(mid, std::memory_order_release);
    st.rc.store(r, std::memory_order_release);
    return nullptr;
  };
  pthread_t th;
  pthread_create(&th, nullptr, run_waiter, &w);
  for (int i = 0; i < 400 && ipc::port_receive_waiters(me, pset) <= 0; ++i) usleep(2000);
  check(ipc::port_receive_waiters(me, pset) > 0, "blocked waiter: thread is asleep on port set");
  send_msg(m2, 20, 0x502);
  ipc::port_insert_member(m2, pset);
  for (int i = 0; i < 400 && w.rc.load(std::memory_order_acquire) == ~0ull; ++i) usleep(2000);
  pthread_join(th, nullptr);
  check(w.rc.load(std::memory_order_acquire) == 0 &&
            w.got_id.load(std::memory_order_acquire) == 0x502,
        "blocked waiter: inserting an already-queued port wakes receiver and delivers message");

  ipc::port_destroy(me, pset);
  ipc::port_destroy(me, m1);
  ipc::port_destroy(me, m2);
}

static void test_randomized_oracle() {
  const int me = ipc::current_task();
  constexpr int kSets = 4;
  constexpr int kPorts = 96;  // > 64 members per set

  uint32_t sets[kSets];
  uint32_t ports[kPorts];
  std::set<int> set_members[kSets];
  std::set<int> port_sets[kPorts];
  std::deque<uint32_t> port_msgs[kPorts];

  for (int s = 0; s < kSets; ++s) sets[s] = ipc::port_allocate(3);
  for (int p = 0; p < kPorts; ++p) ports[p] = ipc::port_allocate(1);

  uint64_t rng = 0x9e3779b97f4a7c15ull;
  auto next_u32 = [&]() -> uint32_t {
    rng ^= rng >> 12;
    rng ^= rng << 25;
    rng ^= rng >> 27;
    return static_cast<uint32_t>((rng * 0x2545f4914f6cdd1dull) >> 32);
  };

  auto set_has_any_ready = [&](int s) -> bool {
    for (int p : set_members[s])
      if (!port_msgs[p].empty()) return true;
    return false;
  };

  auto index_by_name = [&](uint32_t name) -> int {
    for (int p = 0; p < kPorts; ++p)
      if (ports[p] == name) return p;
    return -1;
  };

  uint32_t next_id = 0x10000u;
  bool oracle_ok = true;
  for (int step = 0; step < 3000 && oracle_ok; ++step) {
    uint32_t op = next_u32() % 100;
    if (op < 25) {
      // Enqueue to random port.
      int p = static_cast<int>(next_u32() % kPorts);
      uint32_t mid = next_id++;
      if (send_msg(ports[p], 20, mid) != 0) oracle_ok = false;
      port_msgs[p].push_back(mid);
    } else if (op < 45) {
      // Receive from random port set.
      int s = static_cast<int>(next_u32() % kSets);
      bool expect_ready = set_has_any_ready(s);
      uint32_t id = 0, mem = 0;
      bool more = false;
      uint64_t r = recv_one(sets[s], &id, &mem, &more);
      if (!expect_ready) {
        if (r != ipc::MACH_RCV_TIMED_OUT || more) oracle_ok = false;
      } else {
        int p = index_by_name(mem);
        if (r != 0 || p < 0 || !set_members[s].count(p) || port_msgs[p].empty() ||
            port_msgs[p].front() != id) {
          oracle_ok = false;
        } else {
          port_msgs[p].pop_front();
          if (more != set_has_any_ready(s)) oracle_ok = false;
        }
      }
    } else if (op < 55) {
      // Receive directly from random port.
      int p = static_cast<int>(next_u32() % kPorts);
      bool expect_ready = !port_msgs[p].empty();
      uint32_t id = 0;
      bool more = false;
      uint64_t r = recv_one(ports[p], &id, nullptr, &more);
      if (!expect_ready) {
        if (r != ipc::MACH_RCV_TIMED_OUT || more) oracle_ok = false;
      } else {
        if (r != 0 || port_msgs[p].front() != id) {
          oracle_ok = false;
        } else {
          port_msgs[p].pop_front();
          if (more != !port_msgs[p].empty()) oracle_ok = false;
        }
      }
    } else if (op < 70) {
      // Insert member into set.
      int p = static_cast<int>(next_u32() % kPorts);
      int s = static_cast<int>(next_u32() % kSets);
      bool already = port_sets[p].count(s) != 0;
      int kr = ipc::port_insert_member(ports[p], sets[s]);
      if (kr != (already ? 11 : 0)) oracle_ok = false;
      if (!already) {
        port_sets[p].insert(s);
        set_members[s].insert(p);
      }
    } else if (op < 80) {
      // Extract member from set.
      int p = static_cast<int>(next_u32() % kPorts);
      int s = static_cast<int>(next_u32() % kSets);
      bool present = port_sets[p].count(s) != 0;
      int kr = ipc::port_extract_member(ports[p], sets[s]);
      if (kr != (present ? 0 : 12)) oracle_ok = false;
      if (present) {
        port_sets[p].erase(s);
        set_members[s].erase(p);
      }
    } else if (op < 90) {
      // Move member to another set or 0.
      int p = static_cast<int>(next_u32() % kPorts);
      int dst = static_cast<int>(next_u32() % (kSets + 1));
      if (dst == kSets) {
        bool had = !port_sets[p].empty();
        int kr = ipc::port_move_member(ports[p], 0);
        if (kr != (had ? 0 : 12)) oracle_ok = false;
        for (int s : port_sets[p]) set_members[s].erase(p);
        port_sets[p].clear();
      } else {
        if (ipc::port_move_member(ports[p], sets[dst]) != 0) oracle_ok = false;
        for (int s : port_sets[p]) set_members[s].erase(p);
        port_sets[p].clear();
        port_sets[p].insert(dst);
        set_members[dst].insert(p);
      }
    } else if (op < 96) {
      // Destroy and recreate a member port (possibly while queued and in multiple sets).
      int p = static_cast<int>(next_u32() % kPorts);
      if (ipc::port_destroy(me, ports[p]) != 0) oracle_ok = false;
      for (int s : port_sets[p]) set_members[s].erase(p);
      port_sets[p].clear();
      port_msgs[p].clear();
      ports[p] = ipc::port_allocate(1);
      if (!ports[p]) oracle_ok = false;
    } else {
      // Destroy and recreate a port set while members are queued.
      int s = static_cast<int>(next_u32() % kSets);
      if (ipc::port_destroy(me, sets[s]) != 0) oracle_ok = false;
      for (int p : set_members[s]) port_sets[p].erase(s);
      set_members[s].clear();
      sets[s] = ipc::port_allocate(3);
      if (!sets[s]) oracle_ok = false;
    }

    // Verify peek parity on every port set after every mutation.
    for (int s = 0; s < kSets && oracle_ok; ++s) {
      uint32_t pm = 0;
      bool got = ipc::peek(sets[s], nullptr, &pm);
      bool want = set_has_any_ready(s);
      if (got != want) {
        oracle_ok = false;
      } else if (got) {
        int p = index_by_name(pm);
        if (p < 0 || !set_members[s].count(p) || port_msgs[p].empty()) oracle_ok = false;
      }
    }
  }
  check(oracle_ok, "randomized oracle: 3000 ops across 4 sets and 96 ports match reference");

  for (int s = 0; s < kSets; ++s) ipc::port_destroy(me, sets[s]);
  for (int p = 0; p < kPorts; ++p) ipc::port_destroy(me, ports[p]);
}

int main() {
  shm::init();
  ipc::init(static_cast<int32_t>(getpid()));

  test_large_set();
  test_fifo_fairness();
  test_peek_and_too_large();
  test_multiset_and_membership_mutations();
  test_destruction_notifications_and_io_callbacks();
  test_hooks_and_blocked_waiters();
  test_randomized_oracle();

  if (failures) {
    fprintf(stderr, "psettest: %d failed\n", failures);
    return 1;
  }
  printf("psettest: all ok\n");
  return 0;
}
