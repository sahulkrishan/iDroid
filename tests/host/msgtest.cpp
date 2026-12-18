// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of Mach message passing (kernel/ipc.cpp): a round trip of a complex message
// carrying one out-of-line memory descriptor. The received descriptor's deallocate bit
// says whether the receiver owns the memory, as XNU's ipc_kmsg_deflate_memory_descriptor
// sets it: deallocate is true for a virtual copy and false for a physical one
// (mach_msg_destroy frees the memory only when it is true).
//   scripts/test-host.sh
#include <poll.h>
#include <pthread.h>
#include <semaphore.h>
#include <cerrno>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <vector>

#include "../../kernel/commpage.h"
#include "../../kernel/ipc.h"
#include "../../kernel/memobj.h"
#include "../../kernel/mig.h"
#include "../../kernel/proc.h"
#include "../../kernel/shm.h"
#include "../../kernel/signals.h"
#include "../../kernel/vm.h"

// Used only by the isolated stale-ticket child, before any helper can run.
static sem_t ticket_entered, ticket_resume, ticket_batch;
static bool gate_next_helper;
static void* (*ticket_helper)(void*);
static void* ticket_arg;
static std::atomic<int> stale_tickets{0}, marker_tickets{0};

static void ticket_wait(sem_t& sem) {
  while (sem_wait(&sem))
    if (errno != EINTR) std::abort();
}

static void* gated_ticket_helper(void*) {
  sem_post(&ticket_entered);
  ticket_wait(ticket_resume);
  return ticket_helper(ticket_arg);
}

namespace idroid {
// signals.cpp's: no thread here is being ended by thread_terminate.
bool thread_ending() { return false; }
uint32_t g_log_mask = 0;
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

// What kernel/ipc.cpp uses from the rest of ikernel; this test links it with shm.cpp only.
int create_host_thread(pthread_t* t, const pthread_attr_t* attr, void* (*fn)(void*), void* arg) {
  if (gate_next_helper) {
    gate_next_helper = false;
    ticket_helper = fn;
    ticket_arg = arg;
    return pthread_create(t, attr, gated_ticket_helper, nullptr);
  }
  return pthread_create(t, attr, fn, arg);
}
static std::atomic<uint64_t> g_test_abs_time{0};
namespace commpage {
uint64_t absolute_time() { return g_test_abs_time.load(std::memory_order_acquire); }
}
namespace memobj {
void note_region(uint64_t, uint64_t) {}
}  // namespace memobj
namespace vm {
int map_anon(uint64_t* addr, uint64_t size, uint64_t, uint32_t, int) {
  void* p = calloc(1, size ? size : 1);
  if (!p) return 12;  // ENOMEM
  *addr = reinterpret_cast<uint64_t>(p);
  return 0;
}
int deallocate(uint64_t addr, uint64_t size) {
  (void)size;
  free(reinterpret_cast<void*>(addr));
  return 0;
}
}  // namespace vm
namespace proc {
Cred g_cred{};
Cred& cred() { return g_cred; }
int32_t asid() { return g_cred.euid ? 100011 : 100000; }
}  // namespace proc
namespace trap {
std::atomic<unsigned> queries{0};
int32_t audit_auid_of(int32_t asid) {
  ++queries;
  return asid == 100011 ? 71 : -1;
}
}  // namespace trap
namespace gpu {
void event_port_gone(uint64_t) {}
}
namespace memobj {
void port_gone(uint64_t) {}
void task_gone(int) {}
}
namespace fileport {
void collect() {}
void port_gone(uint64_t) {}
}
namespace iosurface {
void port_gone(uint32_t) {}
}
namespace mig {
constexpr uint32_t kTestRequest = 0x7373;
constexpr uint32_t kTestSize = 4096 + 512;
bool parse(Request& rq) { return rq.id == kTestRequest; }
uint64_t serve(trap::Ctx&, Kobj kind, const Request& rq, uint8_t* out, uint32_t cap, uint32_t* out_size,
               uint64_t* reply_notifier) {
  *out_size = 0;
  *reply_notifier = 0;
  if (kind == Kobj::kIoObject && rq.kobj_data == 42 && cap >= kTestSize) {
    uint32_t header[6] = {0, kTestSize, 0, 0, 0, rq.id + 100};
    memcpy(out, header, sizeof header);
    memset(out + sizeof header, 0x12, kTestSize - sizeof header);
    *out_size = kTestSize;
  }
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

struct Received {
  uint32_t size, copy, type, deallocate;
  uint64_t address;
};

// Sends one complex message with an OOL memory descriptor (copy option `copy`, the
// sender keeps the memory) to `port`, receives it, and reports the descriptor as the
// receiver sees it.
static Received roundtrip(uint32_t port, uint32_t copy, uint32_t payload_size) {
  static uint8_t payload[256];
  for (uint32_t i = 0; i < payload_size; ++i) payload[i] = static_cast<uint8_t>(i * 7 + 1);

  uint8_t msg[24 + 4 + 16 + 8] = {};
  uint32_t bits = 0x80000000u | 20;  // MACH_MSGH_BITS_COMPLEX, remote MAKE_SEND
  uint32_t size = sizeof msg, remote = port, local = 0, id = 0x4242, ndesc = 1;
  uint64_t address = reinterpret_cast<uint64_t>(payload);
  memcpy(msg, &bits, 4);
  memcpy(msg + 4, &size, 4);
  memcpy(msg + 8, &remote, 4);
  memcpy(msg + 12, &local, 4);
  memcpy(msg + 20, &id, 4);
  memcpy(msg + 24, &ndesc, 4);
  memcpy(msg + 28, &address, 8);
  msg[28 + 8] = 0;  // deallocate: the sender keeps its memory
  msg[28 + 9] = static_cast<uint8_t>(copy);
  msg[28 + 11] = 1;  // MACH_MSG_OOL_DESCRIPTOR
  memcpy(msg + 28 + 12, &payload_size, 4);

  trap::Ctx ctx{};
  ipc::MsgArgs a{};
  a.options = 1;  // MACH_SEND_MSG
  a.bits = bits;
  a.send_size = size;
  a.remote = port;
  a.id = id;
  a.buf = reinterpret_cast<uint64_t>(msg);
  uint64_t r = ipc::mach_msg(ctx, a);
  check(r == ipc::MACH_MSG_SUCCESS, "send");

  uint8_t rcv[512 + 68] = {};
  // A short receive includes the requested audit trailer in the required
  // capacity. Retry the same complex message with just the basic trailer.
  constexpr uint64_t large_audit = 2 | 4 | (3ull << 24);  // RCV_MSG | RCV_LARGE | TRAILER_AUDIT
  uint32_t required = 0;
  r = ipc::receive_into(port, large_audit, reinterpret_cast<uint64_t>(rcv), size + 52 - 1, &required);
  check(r == ipc::MACH_RCV_TOO_LARGE && required == size + 52, "complex receive needs audit trailer");

  ipc::MsgArgs b{};
  b.options = 2 | 0x100;  // MACH_RCV_MSG | MACH_RCV_TIMEOUT (no wait if the retry was lost)
  b.buf = reinterpret_cast<uint64_t>(rcv);
  b.rcv_size = size + 8;
  b.rcv_name = port;
  r = ipc::mach_msg(ctx, b);
  check(r == ipc::MACH_MSG_SUCCESS, "receive");
  if (r) return {};

  Received got{};
  uint32_t rbits, rsize, rndesc;
  memcpy(&rbits, rcv, 4);
  memcpy(&rsize, rcv + 4, 4);
  memcpy(&rndesc, rcv + 24, 4);
  check((rbits & 0x80000000u) != 0, "received complex");
  check(rsize == size, "received size");
  check(rndesc == 1, "received descriptor count");
  memcpy(&got.address, rcv + 28, 8);
  got.deallocate = rcv[28 + 8];
  got.copy = rcv[28 + 9];
  got.type = rcv[28 + 11];
  memcpy(&got.size, rcv + 28 + 12, 4);
  check(got.type == 1 && got.copy == copy && got.size == payload_size, "received descriptor");
  if (got.address) {
    check(memcmp(reinterpret_cast<void*>(got.address), payload, payload_size) == 0, "received memory");
    vm::deallocate(got.address, got.size);
  }
  uint32_t trailer_size;
  memcpy(&trailer_size, rcv + rsize + 4, 4);
  check(trailer_size == 8, "received trailer");
  return got;
}

// Semaphore waiters woken in another thread, and the semaphore's end right after. Each round
// starts `n` threads waiting on a new semaphore, runs `then` once all of them are asleep in the
// wait, and counts what the waits returned.
struct SemWaits {
  uint32_t sem;
  std::atomic<int> success, terminated, other;
};

static void* sem_waiter(void* arg) {
  SemWaits& w = *static_cast<SemWaits*>(arg);
  uint64_t r = ipc::semaphore_wait(w.sem, 3000000000ll);
  (r == 0 ? w.success : r == 37 ? w.terminated : w.other)++;
  return nullptr;
}

static bool sem_round(int n, void (*then)(uint32_t sem), int success, int terminated) {
  SemWaits w{ipc::semaphore_create(0), {0}, {0}, {0}};
  pthread_t t[4];
  for (int i = 0; i < n; ++i)
    if (pthread_create(&t[i], nullptr, sem_waiter, &w) != 0) fatal("msgtest: no thread");
  while (ipc::semaphore_waiters(w.sem) < n) usleep(50);
  then(w.sem);
  for (int i = 0; i < n; ++i) pthread_join(t[i], nullptr);
  return w.success == success && w.terminated == terminated && w.other == 0;
}

static void check_sem_rounds(int n, void (*then)(uint32_t sem), int success, int terminated, const char* what) {
  int bad = 0;
  for (int i = 0; i < 100; ++i) bad += !sem_round(n, then, success, terminated);
  if (bad) fprintf(stderr, "%d of 100 rounds differ: ", bad);
  check(bad == 0, what);
}

// A thread that keeps working in its own task's space while another thread of the same
// process allocates in and extracts from another task's: what it sees as its task, and the
// space its own allocations land in, must stay its own.
struct XtaskRace {
  int me;
  int child;
  int32_t child_pid;
  uint32_t child_port;  // the child's task port, named in this task's space
  int rounds;
  std::atomic<bool> go{false};
  std::atomic<int> cross_failures{0}, self_failures{0};
};

static void* xtask_cross(void* arg) {
  XtaskRace& r = *static_cast<XtaskRace*>(arg);
  while (!r.go.load(std::memory_order_acquire)) {}
  for (int i = 0; i < r.rounds; ++i) {
    uint32_t n = 0, out = 0, disp = 0;
    if (ipc::port_allocate_task(r.child_port, 1, &n) != 0 ||
        ipc::port_extract_right(r.child, r.child_pid, n, 16 /*MOVE_RECEIVE*/, &out, &disp) != 0 ||
        disp != 16 || ipc::port_destroy(r.me, out) != 0)
      r.cross_failures++;
  }
  return nullptr;
}

static void* xtask_self(void* arg) {
  XtaskRace& r = *static_cast<XtaskRace*>(arg);
  while (!r.go.load(std::memory_order_acquire)) {}
  for (int i = 0; i < r.rounds; ++i) {
    uint32_t refs = 0;
    bool ok = ipc::current_task() == r.me;
    uint32_t n = ipc::port_allocate(1);
    ok = ok && n && ipc::port_get_refs(r.me, n, 1, &refs) == 0 && refs == 1;
    ok = ok && ipc::current_task() == r.me;
    if (n) ipc::port_destroy(r.me, n);
    if (!ok) r.self_failures++;
  }
  return nullptr;
}

// A hand-built message to `port` (MAKE_SEND): bytes 0..size of `msg` are sent as they are.
static uint64_t send_raw(uint8_t* msg, uint32_t size, uint32_t port, bool complex) {
  uint32_t bits = (complex ? 0x80000000u : 0) | 20, id = 0x6161;
  memcpy(msg, &bits, 4);
  memcpy(msg + 4, &size, 4);
  memcpy(msg + 8, &port, 4);
  memcpy(msg + 20, &id, 4);
  trap::Ctx ctx{};
  ipc::MsgArgs a{};
  a.options = 1;
  a.bits = bits;
  a.send_size = size;
  a.remote = port;
  a.id = id;
  a.buf = reinterpret_cast<uint64_t>(msg);
  return ipc::mach_msg(ctx, a);
}

// One descriptor of a complex message at `at`: 12 bytes for a port, 16 for the others.
static void put_desc(uint8_t* at, uint8_t type, uint32_t name_or_count, uint8_t disposition_or_copy,
                     uint64_t address = 0) {
  memset(at, 0, 16);
  if (type == 0) {
    memcpy(at, &name_or_count, 4);
    at[10] = disposition_or_copy;
  } else if (type == 2 || type == 1) {
    memcpy(at, &address, 8);
    at[9] = type == 1 ? disposition_or_copy : 0;
    at[10] = type == 2 ? disposition_or_copy : 0;
    memcpy(at + 12, &name_or_count, 4);
  } else if (type == 4) {
    at[10] = disposition_or_copy;
    memcpy(at + 12, &name_or_count, 4);
  }
  at[11] = type;
}

static void drain(uint32_t port) {
  uint8_t rcv[512 + 68] = {};
  trap::Ctx ctx{};
  ipc::MsgArgs b{};
  b.options = 2 | 0x100;  // receive, with a zero timeout
  b.buf = reinterpret_cast<uint64_t>(rcv);
  b.rcv_size = sizeof rcv;
  b.rcv_name = port;
  if (ipc::mach_msg(ctx, b)) {
    check(false, "receive validation message");
    return;
  }
  if (rcv[28 + 11] == 2) {
    uint64_t addr;
    uint32_t count;
    memcpy(&addr, rcv + 28, 8);
    memcpy(&count, rcv + 40, 4);
    auto* names = reinterpret_cast<const uint32_t*>(addr);
    for (uint32_t i = 0; i < count; ++i)
      if (names[i]) check(!ipc::port_deallocate(names[i]), "release received array right");
    if (count) vm::deallocate(addr, count * 4ull);
  }
}

// What a send with malformed descriptors answers (the first failing check decides), and that a
// failed send leaves what it should in the sender's port space.
static void descriptor_validation(uint32_t port) {
  const uint64_t kSmall = ipc::MACH_SEND_MSG_TOO_SMALL, kLarge = ipc::MACH_SEND_TOO_LARGE,
                 kType = ipc::MACH_SEND_INVALID_TYPE, kRight = ipc::MACH_SEND_INVALID_RIGHT;
  uint8_t m[256];
  auto fresh = [&](uint32_t ndesc) { memset(m, 0, sizeof m); memcpy(m + 24, &ndesc, 4); };

  fresh(1);
  check(send_raw(m, 48u * 1024 * 1024 - 64, port, true) == kLarge,
        "an oversized message is refused before descriptor allocation");
  fresh(0);
  check(send_raw(m, 24, port, true) == kSmall, "complex message shorter than its count word: too small");
  fresh(2);
  put_desc(m + 28, 0, 0, 20);
  check(send_raw(m, 28 + 12, port, true) == kSmall, "two descriptors announced, room for one: too small");
  fresh(0x7fffffff);
  check(send_raw(m, 28 + 12, port, true) == kSmall, "a huge descriptor count: too small");
  fresh(1);
  put_desc(m + 28, 0, 0, 20);
  check(send_raw(m, 28 + 12, port, true) == 0, "one port descriptor with a null name: sent");
  drain(port);
  fresh(6);
  for (int i = 0; i < 6; ++i) put_desc(m + 28 + 12 * i, 0, 0, 20);
  check(send_raw(m, 28 + 72, port, true) == 0, "port descriptors beyond the inline snapshot: sent");
  drain(port);
  fresh(1);
  put_desc(m + 28, 2, 1, 20);  // an out-of-line ports descriptor needs its 16 bytes
  check(send_raw(m, 28 + 12, port, true) == kSmall, "a descriptor cut short: too small");
  fresh(1);
  put_desc(m + 28, 7, 0, 0);
  check(send_raw(m, 28 + 16, port, true) == kType, "unknown descriptor type: invalid type");
  fresh(1);
  put_desc(m + 28, 2, 16384, 19, 0x1000);
  check(send_raw(m, 28 + 16, port, true) == kLarge, "16384 out-of-line ports: too large");
  fresh(1);
  put_desc(m + 28, 2, 0x80000000u, 19, 0x1000);
  check(send_raw(m, 28 + 16, port, true) == kLarge, "2^31 out-of-line ports: too large, nothing allocated");
  fresh(2);
  put_desc(m + 28, 2, 16000, 19, 0x1000);
  put_desc(m + 44, 2, 500, 19, 0x1000);
  check(send_raw(m, 28 + 32, port, true) == kLarge, "the port total counts every descriptor: too large");
  fresh(1);
  put_desc(m + 28, 1, 8, 2, 0x1000);
  check(send_raw(m, 28 + 16, port, true) == kType, "an out-of-line copy option of 2: invalid type");

  // A bogus name in an out-of-line port array: refused, rather than sent as if it held.
  uint32_t names[2] = {port, 0x7777};
  fresh(1);
  put_desc(m + 28, 2, 2, 20, reinterpret_cast<uint64_t>(names));
  check(send_raw(m, 28 + 16, port, true) == kRight, "a bogus name in an out-of-line port array: invalid right");
  uint32_t good[2] = {port, 0};
  fresh(1);
  put_desc(m + 28, 2, 2, 20, reinterpret_cast<uint64_t>(good));
  m[28 + 9] = 2;
  check(send_raw(m, 28 + 16, port, true) == kType, "invalid copy option on a valid port array");
  m[28 + 9] = 1;
  check(send_raw(m, 28 + 16, port, true) == 0, "a good name and a null name in the array: sent");
  drain(port);
  // A guarded port descriptor whose name is no right.
  fresh(1);
  put_desc(m + 28, 4, 0x7777, 16);
  check(send_raw(m, 28 + 16, port, true) == kRight, "a guarded port descriptor with a bogus name: invalid right");

  // A send that fails after some of its rights were taken: the message is destroyed with them, so
  // nothing stays held by it (no send right on the destination or on a port a descriptor made a
  // right for, no message queued), and a right the sender moved is gone, not given back.
  auto status = [](uint32_t p, int32_t st[10]) {
    uint32_t cnt = 10;
    memset(st, 0, 10 * sizeof(int32_t));
    return ipc::port_get_attributes(p, 2 /*MACH_PORT_RECEIVE_STATUS*/, reinterpret_cast<uint64_t>(st),
                                    reinterpret_cast<uint64_t>(&cnt)) == 0 && cnt == 10;
  };
  uint32_t tsz = 0, inuse0 = 0, inuse1 = 0;
  const int self = ipc::current_task();
  int32_t dest0[10], dest1[10], q0[10], q1[10];

  // (a) A send right made for a port descriptor, then a guarded-port descriptor with a bogus name.
  check(ipc::port_space_basic_info(self, tsz, inuse0) && status(port, dest0) && dest0[6] == 0,
        "destination starts without send rights");
  uint32_t q = ipc::port_allocate(1);
  check(q && status(q, q0) && q0[6] == 0, "a port with no send right made yet");
  fresh(2);
  put_desc(m + 28, 0, q, 20);  // MAKE_SEND on q
  put_desc(m + 40, 4, 0x7777, 16);
  check(send_raw(m, 28 + 28, port, true) == kRight, "a send right, then a guarded port with a bogus name: invalid right");
  check(status(q, q1) && q1[6] == 0, "the send right made for the first descriptor was released");
  check(q1[2] == q0[2] + 1, "...and it had been made (the make-send count went up by one)");
  check(status(port, dest1) && dest1[6] == 0 && dest1[4] == 0,
        "the destination: no send right kept, no message queued");

  // (b) The same with an out-of-line port array: MAKE_SEND for q, then a bogus name.
  uint32_t arr[2] = {q, 0x7777};
  fresh(1);
  put_desc(m + 28, 2, 2, 20, reinterpret_cast<uint64_t>(arr));
  check(send_raw(m, 28 + 16, port, true) == kRight, "an array of a good name then a bogus one: invalid right");
  check(status(q, q1) && q1[6] == 0 && q1[2] == q0[2] + 2,
        "the send right made for the array's first name was released (made once more, none held)");
  check(status(port, dest1) && dest1[6] == 0 && dest1[4] == 0, "the destination: nothing kept, nothing queued");

  // (c) Rights that are the sender's own, moved by an earlier descriptor: MOVE_RECEIVE of a port
  // that also holds a send right. The failed send destroys the message and the port with it, so
  // the sender's name is a dead name afterwards.
  uint32_t p2 = ipc::port_allocate(1), type = 0;
  check(p2 && ipc::port_insert_right(p2, p2, 20) == 0, "a second port: receive right and one send right held");
  fresh(2);
  put_desc(m + 28, 0, p2, 16);      // MOVE_RECEIVE
  put_desc(m + 40, 0, 0x7778, 19);  // a name that is no right
  check(send_raw(m, 28 + 24, port, true) == kRight, "a bad second port descriptor: invalid right");
  uint32_t refs = 99;
  check(ipc::port_type(p2, &type) == 0 && (type & ipc::TYPE_RECEIVE) == 0 && (type & ipc::TYPE_DEAD_NAME) != 0 &&
            (type & ipc::TYPE_SEND) == 0,
        "the receive right moved by the first descriptor is gone and the name is a dead name");
  check(ipc::port_get_refs(self, p2, 1, &refs) != 0 || refs == 0, "no receive right is held on that name");
  check(ipc::port_deallocate(p2) == 0, "the dead name is released");

  // (d) A port that only held the receive right, moved the same way: its name is gone entirely.
  uint32_t p3 = ipc::port_allocate(1);
  fresh(2);
  put_desc(m + 28, 0, p3, 16);
  put_desc(m + 40, 0, 0x7778, 19);
  check(send_raw(m, 28 + 24, port, true) == kRight, "the same with a receive-only port: invalid right");
  check(ipc::port_type(p3, &type) == 15 /*KERN_INVALID_NAME*/, "its name is gone from the sender's space");

  // Nothing was leaked in the sender's port space once the test's own ports are given back.
  check(ipc::port_destroy(self, q) == 0, "the test port is destroyed");
  check(ipc::port_space_basic_info(self, tsz, inuse1) && inuse1 == inuse0,
        "the sender's port space holds what it did before the failing sends");
}

// Sends an empty message to `port` (a receive right here: MAKE_SEND).
static bool send_empty(uint32_t port, uint32_t id) {
  uint8_t msg[24] = {};
  uint32_t bits = 20, sz = sizeof msg;
  memcpy(msg, &bits, 4);
  memcpy(msg + 4, &sz, 4);
  memcpy(msg + 8, &port, 4);
  memcpy(msg + 20, &id, 4);
  trap::Ctx ctx{};
  ipc::MsgArgs a{};
  a.options = 1;  // MACH_SEND_MSG
  a.bits = bits;
  a.send_size = sz;
  a.remote = port;
  a.id = id;
  a.buf = reinterpret_cast<uint64_t>(msg);
  return ipc::mach_msg(ctx, a) == ipc::MACH_MSG_SUCCESS;
}

// Sends `right` (a name here, with `disposition`) in a port descriptor to `port` (MAKE_SEND).
static bool send_right(uint32_t port, uint32_t right, uint8_t disposition) {
  uint8_t msg[24 + 4 + 12] = {};
  uint32_t bits = 0x80000000u | 20, sz = sizeof msg, id = 0x7272, ndesc = 1;
  memcpy(msg, &bits, 4);
  memcpy(msg + 4, &sz, 4);
  memcpy(msg + 8, &port, 4);
  memcpy(msg + 20, &id, 4);
  memcpy(msg + 24, &ndesc, 4);
  memcpy(msg + 28, &right, 4);
  msg[28 + 10] = disposition;
  msg[28 + 11] = 0;  // MACH_MSG_PORT_DESCRIPTOR
  trap::Ctx ctx{};
  ipc::MsgArgs a{};
  a.options = 1;
  a.bits = bits;
  a.send_size = sz;
  a.remote = port;
  a.id = id;
  a.buf = reinterpret_cast<uint64_t>(msg);
  return ipc::mach_msg(ctx, a) == ipc::MACH_MSG_SUCCESS;
}

// A child process (task `child`, sharing the IPC tables) blocks receiving on a port of its
// own with no timeout; this process, as the broker, extracts that port's receive right. The
// child's receiver must wake, without another message, and find the name no longer its
// receive right: MACH_RCV_PORT_CHANGED, as XNU's receiver gets. Run before any helper thread
// starts, so the fork copies none mid-lock.
static void blocked_receiver_wakes() {
  const int me = ipc::current_task();
  const int32_t cpid = 612;
  int child = ipc::task_create_for_spawn(cpid, me);
  int named[2], done[2];
  if (child < 0 || pipe(named) || pipe(done)) {
    check(false, "xwake: a child task and pipes");
    return;
  }
  pid_t pid = fork();
  if (pid == 0) {
    ipc::become_task(child);
    uint32_t name = ipc::port_allocate(1);
    if (write(named[1], &name, sizeof name) != sizeof name) _exit(2);
    uint8_t rcv[128] = {};
    trap::Ctx ctx{};
    ipc::MsgArgs a{};
    a.options = 2;  // MACH_RCV_MSG, no timeout
    a.buf = reinterpret_cast<uint64_t>(rcv);
    a.rcv_size = sizeof rcv;
    a.rcv_name = name;
    uint64_t r = ipc::mach_msg(ctx, a);
    if (write(done[1], &r, sizeof r) != sizeof r) _exit(2);
    _exit(0);
  }
  // Only the child writes: a child that ends early is an end of file here, not a hang.
  close(named[1]);
  close(done[1]);
  uint32_t name = 0, out = 0, disp = 0;
  struct pollfd np = {named[0], POLLIN, 0};
  check(pid > 0 && poll(&np, 1, 2000) == 1 && read(named[0], &name, sizeof name) == sizeof name && name,
        "xwake: the child names its port");
  bool asleep = false;
  for (int i = 0; i < 400 && !asleep; ++i) {
    asleep = ipc::port_receive_waiters(child, name) > 0;
    if (!asleep) usleep(5000);
  }
  check(asleep, "xwake: the child's receiver is asleep on the port");
  check(ipc::port_extract_right(child, cpid, name, 16 /*MOVE_RECEIVE*/, &out, &disp) == 0 && disp == 16,
        "xwake: the broker extracts the receive right");
  uint64_t r = 0;
  struct pollfd pf = {done[0], POLLIN, 0};
  bool woke = poll(&pf, 1, 2000) == 1 && read(done[0], &r, sizeof r) == sizeof r;
  check(woke && r == ipc::MACH_RCV_PORT_CHANGED,
        "xwake: the child's blocked receiver returns MACH_RCV_PORT_CHANGED without a message");
  if (!woke) {
    send_empty(out, 0x7474);  // unblock it, to reap it
    poll(&pf, 1, 2000);
  }
  if (pid > 0) {
    int st = 0;
    if (!woke) kill(pid, SIGKILL);
    waitpid(pid, &st, 0);
  }
  ipc::port_destroy(me, out);
  ipc::task_destroy(child, cpid);
  close(named[0]); close(done[0]);
}

// The state letter of process `pid` in /proc (R running, S sleeping, T stopped), 0 if unknown.
static char proc_state(pid_t pid) {
  char path[64], buf[256] = {};
  snprintf(path, sizeof path, "/proc/%d/stat", pid);
  FILE* f = fopen(path, "re");
  if (!f) return 0;
  size_t n = fread(buf, 1, sizeof buf - 1, f);
  fclose(f);
  const char* close_paren = n ? strrchr(buf, ')') : nullptr;
  return close_paren && close_paren[1] == ' ' ? close_paren[2] : 0;
}

// As blocked_receiver_wakes, but the receive right comes back to the child under the same
// name (the child keeps a send right) before the child's receiver runs again: it is held
// stopped meanwhile. The right has left, so the receiver still gets MACH_RCV_PORT_CHANGED,
// rather than sleeping on as if nothing had happened.
static void blocked_receiver_round_trip() {
  const int me = ipc::current_task();
  const int32_t cpid = 613;
  int child = ipc::task_create_for_spawn(cpid, me);
  int named[2], done[2];
  if (child < 0 || pipe(named) || pipe(done)) {
    check(false, "xtrip: a child task and pipes");
    return;
  }
  auto cleanup = [&](pid_t pid) {
    if (pid > 0) {
      int st = 0;
      kill(pid, SIGKILL);  // no-op once it has exited; it is reaped either way
      waitpid(pid, &st, 0);
    }
    ipc::task_destroy(child, cpid);
    close(named[0]);
    close(done[0]);
  };
  pid_t pid = fork();
  if (pid < 0) {
    check(false, "xtrip: fork");
    close(named[1]);
    close(done[1]);
    cleanup(pid);
    return;
  }
  if (pid == 0) {
    close(named[0]);
    close(done[0]);
    ipc::become_task(child);
    uint32_t name = ipc::port_allocate(1);
    if (ipc::port_insert_right(name, name, 20 /*MAKE_SEND*/) != 0) _exit(2);
    if (write(named[1], &name, sizeof name) != sizeof name) _exit(2);
    uint8_t rcv[128] = {};
    trap::Ctx ctx{};
    ipc::MsgArgs a{};
    a.options = 2;  // MACH_RCV_MSG, no timeout
    a.buf = reinterpret_cast<uint64_t>(rcv);
    a.rcv_size = sizeof rcv;
    a.rcv_name = name;
    uint64_t r = ipc::mach_msg(ctx, a);
    if (write(done[1], &r, sizeof r) != sizeof r) _exit(2);
    _exit(0);
  }
  // Only the child writes: a child that ends early is an end of file here, not a hang.
  close(named[1]);
  close(done[1]);
  uint32_t name = 0, out = 0, disp = 0, refs = 0;
  struct pollfd np = {named[0], POLLIN, 0};
  bool named_ok = poll(&np, 1, 2000) == 1 && read(named[0], &name, sizeof name) == sizeof name && name;
  check(named_ok, "xtrip: the child names its port");
  if (!named_ok) {
    cleanup(pid);
    return;
  }
  // Asleep in its receive: counted as a waiter (under the IPC lock), then sleeping (past it).
  bool asleep = false;
  for (int i = 0; i < 400 && !asleep; ++i) {
    asleep = ipc::port_receive_waiters(child, name) > 0 && proc_state(pid) == 'S';
    if (!asleep) usleep(5000);
  }
  check(asleep, "xtrip: the child's receiver is asleep on the port");
  int st = 0;
  bool stopped = asleep && kill(pid, SIGSTOP) == 0 && waitpid(pid, &st, WUNTRACED) == pid && WIFSTOPPED(st);
  check(stopped, "xtrip: the child is stopped");
  if (!stopped) {
    cleanup(pid);
    return;
  }
  const uint32_t tp = ipc::task_port_name(child, cpid);
  check(ipc::port_extract_right(child, cpid, name, 16 /*MOVE_RECEIVE*/, &out, &disp) == 0 && disp == 16 &&
            ipc::port_insert_right_task(tp, name, out, 16 /*MOVE_RECEIVE*/) == 0 &&
            ipc::port_get_refs(child, name, 1, &refs) == 0 && refs == 1,
        "xtrip: the receive right leaves the child and comes back under the same name");
  kill(pid, SIGCONT);
  uint64_t r = 0;
  struct pollfd pf = {done[0], POLLIN, 0};
  bool woke = poll(&pf, 1, 2000) == 1 && read(done[0], &r, sizeof r) == sizeof r;
  check(woke && r == ipc::MACH_RCV_PORT_CHANGED,
        "xtrip: the child's blocked receiver returns MACH_RCV_PORT_CHANGED after the round trip");
  ipc::port_deallocate(tp);
  cleanup(pid);
}

// Keep the old bootstrap slot occupied across every lifecycle operation.
static void bootstrap_slot_lifecycle() {
  // A dead inherited bootstrap must never resolve to a recycled receiver.
  {
    constexpr int bootstrap = 4;
    const int parent = ipc::current_task();
    uint32_t old = ipc::port_allocate(1);
    check(old && !ipc::special_port_set(parent, bootstrap, old), "install bootstrap");
    int child = ipc::task_create_for_spawn(206, parent);
    if (child < 0) fatal("msgtest: no bootstrap client");
    // Place a recognisable free slot immediately before the old receiver
    // in the FIFO. The allocation after that sentinel is the exact old slot.
    uint32_t sentinel = ipc::semaphore_create(0);
    uint64_t sentinel_key = ipc::kobject_key(sentinel, mig::Kobj::kSemaphore);
    if (!sentinel_key || ipc::semaphore_destroy(sentinel)) fatal("msgtest: no recycle sentinel");
    check(!ipc::port_destruct(old, 0, 0), "bootstrap receiver exits");
    uint32_t name = 0;
    check(!ipc::special_port_get(child, bootstrap, &name) && name == UINT32_MAX,
          "inherited bootstrap is dead");

    // Cycle semaphores until the sentinel reappears. Destroying it puts it
    // behind the old receiver; keep the next normal receiver live throughout
    // all lookup, spawn, replacement and teardown assertions below.
    bool stayed_dead = true;
    uint32_t fresh = 0;
    for (int i = 0; i < 65536; ++i) {
      uint32_t probe = ipc::semaphore_create(0);
      uint64_t key = ipc::kobject_key(probe, mig::Kobj::kSemaphore);
      if (!key) fatal("msgtest: no temporary semaphore key");
      int err = ipc::special_port_get(child, bootstrap, &name);
      stayed_dead &= !err && name == UINT32_MAX;
      if (name && name != UINT32_MAX) ipc::port_deallocate(name);
      const bool found = static_cast<uint32_t>(key) == static_cast<uint32_t>(sentinel_key);
      if (ipc::semaphore_destroy(probe)) fatal("msgtest: release temporary semaphore");
      if (found) {
        fresh = ipc::port_allocate(1);
        break;
      }
    }
    if (!fresh) fatal("msgtest: bootstrap slot collision was not retained");
    check(!ipc::special_port_get(child, bootstrap, &name) && name == UINT32_MAX,
          "retained recycled receiver cannot reconnect the orphaned bootstrap");
    check(stayed_dead, "slot reuse never reconnects an orphaned bootstrap client");
    int late = ipc::task_create_for_spawn(207, parent);
    if (late < 0) fatal("msgtest: no later bootstrap client");
    check(!ipc::special_port_get(late, bootstrap, &name) && !name,
          "spawn skips an expired bootstrap");
    if (name && name != UINT32_MAX) ipc::port_deallocate(name);
    ipc::task_destroy(late, 207);
    auto has_send = [](uint32_t port) {
      int32_t st[10]{};
      uint32_t count = 10;
      return !ipc::port_get_attributes(port, 2, reinterpret_cast<uint64_t>(st),
                                       reinterpret_cast<uint64_t>(&count)) && st[6];
    };
    check(!ipc::special_port_set(parent, bootstrap, fresh) && has_send(fresh),
          "explicit bootstrap replacement holds a send right");
    ipc::task_destroy(child, 206);
    check(has_send(fresh), "old client exit leaves the replacement intact");
    check(!ipc::special_port_set(parent, bootstrap, 0) && !has_send(fresh),
          "only the current holder releases the replacement");
    ipc::port_destruct(fresh, 0, 0);
  }
}

// Synthetic messages only. The first case is exactly the HID wake header.
static void sender_test(uint32_t port) {
  const auto saved = proc::g_cred;
  proc::g_cred = {41, 42, 0, 51, 52, 0};
  const int32_t kernel_token[8] = {-1, 0, 0, 0, 0, 0, 100000, 1};
  const int32_t task_token[8] = {71, 42, 52, 41, 51, getpid(), 100011, 1};
  for (int n = 0; n < 4; ++n) {
    const bool task = n & 1;
    const uint32_t size = n < 2 ? 24 : 32;
    uint32_t msg[] = {20, size, port, 0, 0, n < 2 ? 0u : 5u, 123, 456};
    const auto prior = trap::queries.load();
    uint64_t result;
    if (task) {
      trap::Ctx ctx{};
      ipc::MsgArgs a{};
      a.options = 1;
      a.bits = msg[0];
      a.send_size = size;
      a.remote = port;
      a.id = msg[5];
      a.buf = reinterpret_cast<uint64_t>(msg);
      result = ipc::mach_msg(ctx, a);
    } else {
      result = ipc::kernel_send(port, 20, reinterpret_cast<const uint8_t*>(msg), size);
    }
    check(!result, "sender: send");
    check(trap::queries.load() - prior == (task ? 1u : 0u), task ? "task queries session" : "no kernel lookup");
    uint32_t out[32] = {}, got = 0;
    result = ipc::receive_into(port, 3ull << 24, reinterpret_cast<uint64_t>(out), sizeof out, &got);
    check(!result && got == size && out[1] == size && out[3] == port && out[5] == msg[5] &&
          !memcmp(out + 6, msg + 6, size - 24), "sender: header and body");
    check(out[size / 4 + 1] == 52 &&
          !memcmp(out + size / 4 + 5, task ? task_token : kernel_token, sizeof kernel_token),
          task ? "task audit trailer" : "kernel audit trailer");
  }
  proc::g_cred = saved;
}

// Hold the real watch thread at its entry, then leave an old id queued
// after replacing its hook and draining its message. A later marker proves
// that the watcher processed that exact prefix; no timing-based wait is used.
static bool stale_notification_ticket() {
  pid_t child = fork();
  if (child < 0) return false;
  if (!child) {
    alarm(10);
    if (sem_init(&ticket_entered, 0, 0) || sem_init(&ticket_resume, 0, 0) ||
        sem_init(&ticket_batch, 0, 0)) _exit(2);
    shm::init();
    ipc::init(static_cast<int32_t>(getpid()));
    const uint32_t port = ipc::port_allocate(1), marker = ipc::port_allocate(1);
    constexpr uint64_t old_cookie = 0x110001, new_cookie = 0x220001, marker_cookie = 0x330001;
    ipc::set_ready_batch_hook([](const uint64_t* cookies, int count) {
      bool marker_seen = false;
      for (int i = 0; i < count; ++i) {
        if (cookies[i] == new_cookie) ++stale_tickets;
        if (cookies[i] == marker_cookie) { ++marker_tickets; marker_seen = true; }
      }
      if (marker_seen) sem_post(&ticket_batch);
    });
    gate_next_helper = true;
    ipc::set_ready_hook(port, [](uint64_t) {}, old_cookie);
    ticket_wait(ticket_entered);
    uint32_t message[] = {20, 24, port, 0, 0, 71};
    if (ipc::kernel_send(port, 20, reinterpret_cast<uint8_t*>(message), sizeof message)) _exit(3);
    ipc::clear_ready_hook(port, old_cookie);
    ipc::set_ready_hook(port, [](uint64_t) {}, new_cookie);
    uint32_t received[32]{}, bytes = 0;
    if (ipc::receive_into(port, 2, reinterpret_cast<uint64_t>(received), sizeof received, &bytes) ||
        bytes != sizeof message || received[5] != message[5]) _exit(4);
    ipc::set_ready_hook(marker, [](uint64_t) {}, marker_cookie);
    message[2] = marker;
    if (ipc::kernel_send(marker, 20, reinterpret_cast<uint8_t*>(message), sizeof message)) _exit(5);
    sem_post(&ticket_resume);
    ticket_wait(ticket_batch);
    const bool ok = !stale_tickets.load() && marker_tickets.load() == 1;
    if (!ok) fprintf(stderr, "stale ticket callbacks: stale=%d marker=%d\n",
                     stale_tickets.load(), marker_tickets.load());
    ipc::clear_ready_hook(port, new_cookie);
    ipc::clear_ready_hook(marker, marker_cookie);
    _exit(ok ? 0 : 1);
  }
  int status = 0;
  return waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status);
}

int main(int argc, char** argv) {
  if (argc == 2 && !strcmp(argv[1], "--bootstrap-lifecycle-only")) {
    shm::init();
    ipc::init(static_cast<int32_t>(getpid()));
    bootstrap_slot_lifecycle();
    return failures ? 1 : 0;
  }
  if (argc == 2 && !strcmp(argv[1], "--stale-ticket-only")) {
    check(stale_notification_ticket(), "a retired ring ticket cannot notify the replacement hook");
    return failures ? 1 : 0;
  }
  check(stale_notification_ticket(), "a retired ring ticket cannot notify the replacement hook");
  shm::init();
  ipc::init(static_cast<int32_t>(getpid()));
  blocked_receiver_wakes();
  blocked_receiver_round_trip();
  uint32_t port = ipc::port_allocate(1);  // MACH_PORT_RIGHT_RECEIVE
  descriptor_validation(port);

  sender_test(port);
  Received virt = roundtrip(port, 1, 64);  // MACH_MSG_VIRTUAL_COPY
  check(virt.deallocate == 1, "virtual copy: receiver deallocates");

  Received phys = roundtrip(port, 0, 64);  // MACH_MSG_PHYSICAL_COPY
  check(phys.deallocate == 0, "physical copy: receiver keeps it");

  // A registry entry's port: one, whoever looks it up, until its last reference goes.
  {
    uint32_t a = ipc::io_object_port(7), b = ipc::io_object_port(7), c = ipc::io_object_port(8);
    uint64_t node = 0;
    check(a && a == b, "registry entry looked up again: the same name");
    check(c && c != a, "another entry: another name");
    check(ipc::kobject_of(b, &node) == mig::Kobj::kIoObject && node == 7, "the name is the entry's");
    ipc::port_deallocate(a);
    check(ipc::kobject_of(a, &node) == mig::Kobj::kIoObject, "released once, a reference is left");
    ipc::port_deallocate(a);
    check(ipc::kobject_of(a, nullptr) == mig::Kobj::kNone, "released twice, the name is gone");
    uint32_t d = ipc::io_object_port(7);
    check(d && ipc::kobject_of(d, &node) == mig::Kobj::kIoObject && node == 7, "looked up after that: a port again");
    // More lookups without a release than the table has ports (65536): fatal() ends this test
    // where each takes one.
    bool same = true;
    for (int i = 0; i < 100000; ++i) same &= ipc::io_object_port(7) == d;
    check(same, "100000 lookups without a release: still the one name");
    constexpr uint64_t reconnect = (1ULL << 32) | 7;
    uint32_t next = ipc::io_object_port(reconnect);
    check(next && next != d && ipc::io_object_port(reconnect) == next, "reconnected service reuses its own port");
    check(ipc::kobject_of(d, &node) == mig::Kobj::kIoObject && node == 7, "old right retains its generation");
    check(ipc::kobject_of(next, &node) == mig::Kobj::kIoObject && node == reconnect, "new right carries generation");
    check(ipc::io_object_port(7) == d, "delayed termination returns the original name");
    check(ipc::io_object_port(reconnect) == next, "termination lookup preserves the replacement name");
    for (int i = 0; i < 3; ++i) ipc::port_deallocate(next);
    check(ipc::io_object_port(7) == d, "releasing the replacement preserves the old port");
  }
  // A node past the fixed table the entry ports were once kept in (8192): it is one port too.
  {
    uint32_t a = ipc::io_object_port(40000), b = ipc::io_object_port(40000);
    uint64_t node = 0;
    check(a && a == b, "a registry entry past 8192: one name too");
    check(ipc::kobject_of(b, &node) == mig::Kobj::kIoObject && node == 40000, "and it is the entry");
    ipc::port_deallocate(a);
    ipc::port_deallocate(b);
  }

  // A watcher wins the race with failed-spawn cleanup. The parent then
  // attempts to tear down the same slot after another child has taken it.
  int first = ipc::task_create_for_spawn(101, ipc::current_task());
  check(first >= 0, "allocate first task");
  if (first >= 0) {
    ipc::task_destroy(first, 101);
    int next = ipc::task_create_for_spawn(102, ipc::current_task());
    check(next == first, "reuse task slot");
    ipc::task_destroy(first, 101);
    check(ipc::pid_of_task(next) == 102 && ipc::task_port_name(next, 102) != 0,
          "late cleanup preserves the new task and its port");
    if (next >= 0) ipc::task_destroy(next, 102);
    check(ipc::pid_of_task(next) == -1, "current owner can retire task");
  }

  {
    // bsdthread_terminate ends the thread whose port its name stands for, and nothing else:
    // a semaphore under that name (the thread's own name let go of and reused) lives on.
    uint32_t sem = ipc::semaphore_create(0);
    ipc::kobject_destroy(sem);
    check(ipc::kobject_of(sem) == mig::Kobj::kSemaphore, "a semaphore outlives kobject_destroy");
    check(ipc::semaphore_signal(sem, false) == 0, "the semaphore still signals");
    check(ipc::semaphore_wait(sem, 0) == 0, "and its count is still there to take");
    check(ipc::semaphore_destroy(sem) == 0, "its owner can still destroy it");
    uint32_t thread = ipc::kobject_port(mig::Kobj::kThread, 0);
    ipc::kobject_destroy(thread);
    check(ipc::kobject_of(thread) == mig::Kobj::kNone, "a thread's port dies with it");
  }

  // Handle-only kernel objects (kWorkInterval, kAuditSession) must drop their backing
  // port on last send-right release and on task teardown rather than leaking orphans.
  {
    uint32_t tsz = 0, inuse_before = 0, inuse_after = 0;
    check(ipc::port_space_basic_info(ipc::current_task(), tsz, inuse_before),
          "port_space_basic_info baseline");
    for (mig::Kobj kind : {mig::Kobj::kWorkInterval, mig::Kobj::kAuditSession}) {
      uint32_t name = ipc::kobject_port(kind, 123);
      uint64_t data = 0;
      check(name != 0 && ipc::kobject_of(name, &data) == kind && data == 123,
            "handle kobject created with expected kind and data");
      check(ipc::audit_session_has_port(123) == (kind == mig::Kobj::kAuditSession),
            "only a live session port pins its audit session");
      check(ipc::port_deallocate(name) == 0, "handle kobject first deallocate succeeds");
      check(!ipc::audit_session_has_port(123), "last session right releases its pin");
      check(ipc::kobject_of(name) == mig::Kobj::kNone, "handle kobject invalid after deallocate");
      check(ipc::port_deallocate(name) != 0, "handle kobject name removed from namespace");
      check(ipc::port_space_basic_info(ipc::current_task(), tsz, inuse_after) &&
                inuse_after == inuse_before,
            "handle kobject deallocate restores namespace inuse");

      name = ipc::kobject_port(kind, 456);
      check(name != 0 && ipc::port_mod_refs(name, 0 /*MACH_PORT_RIGHT_SEND*/, +1) == 0,
            "handle kobject retain send right");
      check(ipc::port_deallocate(name) == 0 && ipc::kobject_of(name, &data) == kind && data == 456,
            "handle kobject survives while extra send uref remains");
      check(ipc::port_mod_refs(name, 0 /*MACH_PORT_RIGHT_SEND*/, -1) == 0 &&
                ipc::kobject_of(name) == mig::Kobj::kNone,
            "handle kobject released when last send uref drops");
      check(ipc::port_space_basic_info(ipc::current_task(), tsz, inuse_after) &&
                inuse_after == inuse_before,
            "handle kobject mod_refs(-1) restores namespace inuse");

      // Exceed kMaxPorts (65,536) independently for each object type.
      bool churn_ok = true;
      for (int i = 0; i < 66000; ++i) {
        uint32_t p = ipc::kobject_port(kind, static_cast<uint64_t>(i));
        if (!p || ipc::port_deallocate(p) != 0) {
          churn_ok = false;
          break;
        }
      }
      check(churn_ok, "66000 independent alloc+dealloc cycles without exhausting ports");
      check(ipc::port_space_basic_info(ipc::current_task(), tsz, inuse_after) &&
                inuse_after == inuse_before,
            "independent churn leaves zero leaked namespace entries");
    }

    // Exercise task teardown with 70,000 unreleased handles (> kMaxPorts) across two tasks.
    const int orig = ipc::current_task();
    bool teardown_ok = true;
    int32_t cpid = 201;
    for (mig::Kobj kind : {mig::Kobj::kWorkInterval, mig::Kobj::kAuditSession}) {
      int ct = ipc::task_create_for_spawn(cpid, orig);
      if (ct < 0) {
        teardown_ok = false;
        break;
      }
      ipc::become_task(ct);
      for (int i = 0; i < 35000; ++i) {
        if (!ipc::kobject_port(kind, static_cast<uint64_t>(i))) {
          teardown_ok = false;
          break;
        }
      }
      ipc::become_task(orig);
      ipc::task_destroy(ct, cpid);
      if (ipc::pid_of_task(ct) != -1) teardown_ok = false;
      ++cpid;
    }
    check(teardown_ok, "task_destroy reclaims 70000 unreleased kWorkInterval/kAuditSession ports");
    check(ipc::port_space_basic_info(ipc::current_task(), tsz, inuse_after) &&
              inuse_after == inuse_before,
          "teardown leaves caller namespace intact");
  }

  // A session's only send right can outlive every task-space name while queued.
  // Reclaiming the audit table must count that object until receive/deallocate or
  // destruction of the queue releases it.
  {
    const int orig = ipc::current_task();
    uint32_t bridge = ipc::port_allocate(1);
    auto move_session = [&](uint32_t name) {
      uint8_t msg[24] = {};
      uint32_t bits = 20 /*MAKE_SEND*/ | (17u /*MOVE_SEND*/ << 8);
      uint32_t size = sizeof msg;
      memcpy(msg, &bits, 4);
      memcpy(msg + 4, &size, 4);
      memcpy(msg + 8, &bridge, 4);
      memcpy(msg + 12, &name, 4);
      trap::Ctx ctx{};
      ipc::MsgArgs args{};
      args.options = 1;
      args.bits = bits;
      args.send_size = size;
      args.remote = bridge;
      args.local = name;
      args.buf = reinterpret_cast<uint64_t>(msg);
      return ipc::mach_msg(ctx, args) == ipc::MACH_MSG_SUCCESS;
    };

    uint32_t pin = ipc::kobject_port(mig::Kobj::kAuditSession, 789);
    check(ipc::port_mod_refs(pin, 0 /*SEND*/, 1) == 0 && ipc::port_deallocate(pin) == 0 &&
              ipc::audit_session_has_port(789),
          "another send uref still pins the audit session");
    check(move_session(pin) && ipc::kobject_of(pin) == mig::Kobj::kNone &&
              ipc::audit_session_has_port(789),
          "the only session right pins its session while queued without a name");
    uint8_t received[64] = {};
    uint32_t size = 0, name = 0;
    check(ipc::receive_into(bridge, 2, reinterpret_cast<uint64_t>(received), sizeof received, &size) == 0,
          "receive the queued session right");
    memcpy(&name, received + 8, 4);
    uint64_t asid = 0;
    check(ipc::kobject_of(name, &asid) == mig::Kobj::kAuditSession && asid == 789 &&
              ipc::audit_session_has_port(789),
          "a received session right still pins the same session");
    check(ipc::port_deallocate(name) == 0 && !ipc::audit_session_has_port(789),
          "last received session right releases the pin");

    pin = ipc::kobject_port(mig::Kobj::kAuditSession, 790);
    check(move_session(pin) && ipc::audit_session_has_port(790), "queue a second session right");
    check(ipc::port_destroy(orig, bridge) == 0 && !ipc::audit_session_has_port(790),
          "destroying an undelivered message releases its session pin");

    int peer = ipc::task_create_for_spawn(302, orig);
    check(peer >= 0, "create task holding an audit session right");
    if (peer >= 0) {
      ipc::become_task(peer);
      ipc::kobject_port(mig::Kobj::kAuditSession, 791);
      ipc::become_task(orig);
      check(ipc::audit_session_has_port(791), "another task's right pins its session");
      ipc::task_destroy(peer, 302);
      check(!ipc::audit_session_has_port(791), "task teardown releases its session pin");
    }
  }

  // ipc::port_destroy (MIG 3205 mach_port_destroy): destroys all rights for a name.
  // Runs before the ready-hook and timer tests start background IPC helper threads.
  {
    const int orig = ipc::current_task();
    const int32_t orig_pid = ipc::pid_of_task(orig);
    uint32_t tsz = 0, base_inuse = 0, inuse = 0, type = 0, refs = 0;
    check(ipc::port_space_basic_info(orig, tsz, base_inuse), "port_destroy baseline inuse");

    // 1. Special names, invalid names, and invalid/mismatched tasks.
    check(ipc::port_destroy(orig, 0) == 0, "port_destroy MACH_PORT_NULL returns KERN_SUCCESS");
    check(ipc::port_destroy(orig, ~0u) == 0, "port_destroy MACH_PORT_DEAD returns KERN_SUCCESS");
    check(ipc::port_destroy(orig, 0x999903u) == 15, "port_destroy absent name returns KERN_INVALID_NAME");
    check(ipc::port_destroy(orig, 0x1234u) == 15, "port_destroy malformed name returns KERN_INVALID_NAME");
    check(ipc::port_destroy(-1, 0) == 16, "port_destroy invalid task returns KERN_INVALID_TASK");
    check(ipc::port_destroy(orig, 0, orig_pid + 1) == 16,
          "port_destroy pid mismatch returns KERN_INVALID_TASK even for MACH_PORT_NULL");
    check(ipc::port_destroy(orig, ~0u, orig_pid + 1) == 16,
          "port_destroy pid mismatch returns KERN_INVALID_TASK even for MACH_PORT_DEAD");

    // 2. Receive-only port: freed completely and invalid afterward.
    {
      uint32_t p = ipc::port_allocate(1);
      check(p != 0 && ipc::port_destroy(orig, p, orig_pid) == 0, "port_destroy receive-only succeeds");
      check(ipc::port_type(p, &type) == 15, "receive-only name invalid after port_destroy");
      check(ipc::port_destroy(orig, p) == 15, "second port_destroy returns KERN_INVALID_NAME");
      check(ipc::port_space_basic_info(orig, tsz, inuse) && inuse == base_inuse,
            "receive-only port_destroy restores inuse");
    }

    // 3. Receive + multiple send urefs on one name, with NO_SENDERS armed.
    {
      uint32_t p = ipc::port_allocate(1);
      uint32_t ns_rx = ipc::port_allocate(1);
      uint32_t prev = 0;
      check(ipc::port_insert_right(p, p, 20 /*MAKE_SEND*/) == 0 &&
                ipc::port_mod_refs(p, 0, +2) == 0,
            "build combined receive + 3 send entry");
      check(ipc::port_request_notification(p, 70 /*NO_SENDERS*/, 1, ns_rx, 21 /*MAKE_SEND_ONCE*/, &prev) == 0 &&
                prev == 0,
            "arm NO_SENDERS on combined entry");
      check(ipc::port_destroy(orig, p) == 0, "port_destroy combined entry succeeds");
      check(ipc::port_type(p, &type) == 15, "combined name invalid after port_destroy");
      uint8_t nbuf[64] = {};
      uint32_t nsz = 0, nid = 0;
      check(ipc::receive_into(ns_rx, 2, reinterpret_cast<uint64_t>(nbuf), sizeof nbuf, &nsz) == 0 &&
                nsz >= 24 && (memcpy(&nid, nbuf + 20, 4), nid == 70),
            "port_destroy combined entry fires NO_SENDERS");
      check(ipc::port_destroy(orig, ns_rx) == 0, "cleanup ns_rx");
      check(ipc::port_space_basic_info(orig, tsz, inuse) && inuse == base_inuse,
            "combined port_destroy restores inuse");
    }

    // 3b. Combined receive + send entry with both PORT_DESTROYED and NO_SENDERS on the
    // same notify port must deliver 69 (rescued receive right) before 70 (NO_SENDERS).
    {
      uint32_t p = ipc::port_allocate(1);
      uint32_t notify_rx = ipc::port_allocate(1);
      uint32_t prev = 0;
      check(ipc::port_insert_right(p, p, 20 /*MAKE_SEND*/) == 0 &&
                ipc::port_insert_right(p, p, 20 /*MAKE_SEND*/) == 0,
            "build combined receive + 2 MAKE_SEND entry for rescue ordering");
      check(ipc::port_request_notification(p, 69 /*PORT_DESTROYED*/, 0, notify_rx, 21 /*MAKE_SEND_ONCE*/, &prev) == 0 &&
                prev == 0,
            "arm PORT_DESTROYED on shared notify port");
      check(ipc::port_request_notification(p, 70 /*NO_SENDERS*/, 1, notify_rx, 21 /*MAKE_SEND_ONCE*/, &prev) == 0 &&
                prev == 0,
            "arm NO_SENDERS on shared notify port");
      check(ipc::port_destroy(orig, p) == 0, "port_destroy rescued combined entry succeeds");
      check(ipc::port_type(p, &type) == 15, "original name invalid after rescued port_destroy");

      uint8_t nbuf[64] = {};
      uint32_t nsz = 0, nid = 0, rescued = 0, mscount = 0;
      check(ipc::receive_into(notify_rx, 2, reinterpret_cast<uint64_t>(nbuf), sizeof nbuf, &nsz) == 0 &&
                nsz >= 40 && (memcpy(&nid, nbuf + 20, 4), memcpy(&rescued, nbuf + 28, 4),
                              nid == 69 && rescued != 0),
            "PORT_DESTROYED (69) arrives before NO_SENDERS (70)");
      check(ipc::port_type(rescued, &type) == 0 && type == ipc::TYPE_RECEIVE,
            "rescued receive right is valid after PORT_DESTROYED");
      check(ipc::receive_into(notify_rx, 2, reinterpret_cast<uint64_t>(nbuf), sizeof nbuf, &nsz) == 0 &&
                nsz >= 36 && (memcpy(&nid, nbuf + 20, 4), memcpy(&mscount, nbuf + 32, 4),
                              nid == 70 && mscount == 2),
            "NO_SENDERS (70) arrives second with preserved mscount");
      check(ipc::port_destroy(orig, rescued) == 0 && ipc::port_destroy(orig, notify_rx) == 0,
            "cleanup rescued port and notify_rx");
      check(ipc::port_space_basic_info(orig, tsz, inuse) && inuse == base_inuse,
            "rescued combined port_destroy restores inuse");
    }

    // 4. Send-only right (multiple urefs), send-once right (live and stale), and PORT_DELETED.
    {
      const int32_t peer_pid = 301;
      int peer = ipc::task_create_for_spawn(peer_pid, orig);
      check(peer >= 0, "create peer task for cross-task port_destroy tests");
      if (peer >= 0) {
        auto send_right = [](uint32_t bridge_tx, uint32_t right_port, uint32_t disp) {
          uint8_t msg[24] = {};
          uint32_t bits = 19 /*COPY_SEND*/ | (disp << 8);
          uint32_t sz = sizeof msg, id = 0x5501;
          memcpy(msg, &bits, 4);
          memcpy(msg + 4, &sz, 4);
          memcpy(msg + 8, &bridge_tx, 4);
          memcpy(msg + 12, &right_port, 4);
          memcpy(msg + 20, &id, 4);
          trap::Ctx ctx{};
          ipc::MsgArgs a{};
          a.options = 1;
          a.bits = bits;
          a.send_size = sz;
          a.remote = bridge_tx;
          a.local = right_port;
          a.id = id;
          a.buf = reinterpret_cast<uint64_t>(msg);
          return ipc::mach_msg(ctx, a) == ipc::MACH_MSG_SUCCESS;
        };
        auto recv_right = [](uint32_t bridge_rx, uint32_t* out_name) {
          uint8_t rcv[64] = {};
          uint32_t osz = 0;
          if (ipc::receive_into(bridge_rx, 2, reinterpret_cast<uint64_t>(rcv), sizeof rcv, &osz) != 0)
            return false;
          memcpy(out_name, rcv + 8, 4);
          return *out_name != 0;
        };

        uint32_t bridge_rx = ipc::port_allocate(1);
        check(ipc::special_port_set(peer, 4, bridge_rx) == 0, "publish bridge to peer");
        ipc::become_task(peer);
        uint32_t bridge_tx = 0;
        check(ipc::special_port_get(peer, 4, &bridge_tx) == 0 && bridge_tx != 0, "peer gets bridge");
        check(ipc::special_port_set(peer, 4, 0) == 0, "clear bridge special slot");

        uint32_t peer_rx = ipc::port_allocate(1);
        uint32_t peer_ns = ipc::port_allocate(1);
        uint32_t prev = 0;
        check(send_right(bridge_tx, peer_rx, 20 /*MAKE_SEND*/), "peer sends send right");
        check(ipc::port_request_notification(peer_rx, 70 /*NO_SENDERS*/, 1, peer_ns, 21 /*MAKE_SEND_ONCE*/, &prev) == 0,
              "peer arms NO_SENDERS");

        ipc::become_task(orig);
        uint32_t orig_send = 0;
        check(recv_right(bridge_rx, &orig_send) && ipc::port_mod_refs(orig_send, 0, +2) == 0,
              "orig receives send right and bumps to 3 urefs");
        check(ipc::port_destroy(orig, orig_send) == 0, "orig port_destroy send-only right succeeds");
        check(ipc::port_type(orig_send, &type) == 15, "orig send-only name invalid after port_destroy");

        ipc::become_task(peer);
        uint8_t nbuf[64] = {};
        uint32_t nsz = 0, nid = 0;
        check(ipc::receive_into(peer_ns, 2, reinterpret_cast<uint64_t>(nbuf), sizeof nbuf, &nsz) == 0 &&
                  nsz >= 24 && (memcpy(&nid, nbuf + 20, 4), nid == 70),
              "dropping last send urefs via port_destroy fires peer NO_SENDERS");
        check(ipc::port_type(peer_rx, &type) == 0 && type == ipc::TYPE_RECEIVE,
              "peer receive right stays alive after sender port_destroy");

        // Dead-name notification armed on a send right -> PORT_DELETED on port_destroy.
        check(send_right(bridge_tx, peer_rx, 20 /*MAKE_SEND*/), "peer sends second send right");
        ipc::become_task(orig);
        uint32_t orig_dn = 0;
        uint32_t dn_rx = ipc::port_allocate(1);
        check(recv_right(bridge_rx, &orig_dn) &&
                  ipc::port_request_notification(orig_dn, 72 /*DEAD_NAME*/, 0, dn_rx, 21 /*MAKE_SEND_ONCE*/, &prev) == 0,
              "orig arms DEAD_NAME on send right");
        check(ipc::port_destroy(orig, orig_dn) == 0, "orig destroys send right with DEAD_NAME armed");
        uint32_t del_id = 0, del_name = 0;
        check(ipc::receive_into(dn_rx, 2, reinterpret_cast<uint64_t>(nbuf), sizeof nbuf, &nsz) == 0 &&
                  nsz >= 36 && (memcpy(&del_id, nbuf + 20, 4), memcpy(&del_name, nbuf + 32, 4),
                                del_id == 65 && del_name == orig_dn),
              "port_destroy delivers MACH_NOTIFY_PORT_DELETED for armed DEAD_NAME");
        check(ipc::port_destroy(orig, dn_rx) == 0, "cleanup dn_rx");

        // Send-once right: live port receives MACH_NOTIFY_SEND_ONCE; dead port cleans up safely.
        ipc::become_task(peer);
        check(send_right(bridge_tx, peer_rx, 21 /*MAKE_SEND_ONCE*/), "peer sends live send-once");
        uint32_t peer_die = ipc::port_allocate(1);
        check(send_right(bridge_tx, peer_die, 21 /*MAKE_SEND_ONCE*/), "peer sends send-once to dying port");
        ipc::become_task(orig);
        uint32_t orig_so = 0, orig_stale_so = 0;
        check(recv_right(bridge_rx, &orig_so) && recv_right(bridge_rx, &orig_stale_so),
              "orig receives live and stale send-once rights");
        check(ipc::port_destroy(orig, orig_so) == 0 && ipc::port_type(orig_so, &type) == 15,
              "orig destroys live send-once right");
        ipc::become_task(peer);
        check(ipc::receive_into(peer_rx, 2, reinterpret_cast<uint64_t>(nbuf), sizeof nbuf, &nsz) == 0 &&
                  nsz >= 24 && (memcpy(&nid, nbuf + 20, 4), nid == 71),
              "port_destroy send-once fires MACH_NOTIFY_SEND_ONCE");
        check(ipc::port_destroy(peer, peer_die) == 0, "peer destroys second port before stale send-once");
        uint32_t peer_target = ipc::port_allocate(1);

        ipc::become_task(orig);
        check(ipc::port_destroy(orig, orig_stale_so) == 0 && ipc::port_type(orig_stale_so, &type) == 15,
              "port_destroy stale send-once succeeds cleanly");
        // Cross-task port_destroy targeting peer's space.
        check(ipc::port_destroy(peer, peer_target, peer_pid) == 0, "cross-task port_destroy succeeds");
        ipc::become_task(peer);
        check(ipc::port_type(peer_target, &type) == 15, "cross-task destroyed name invalid in peer");
        check(ipc::port_destroy(peer, peer_ns) == 0 && ipc::port_destroy(peer, peer_rx) == 0 &&
                  ipc::port_destroy(peer, bridge_tx) == 0,
              "peer cleanup");

        ipc::become_task(orig);
        ipc::task_destroy(peer, peer_pid);
        check(ipc::port_destroy(peer, 0) == 16, "port_destroy dead task returns KERN_INVALID_TASK");
        check(ipc::port_destroy(orig, bridge_rx) == 0, "cleanup bridge_rx");
        check(ipc::port_space_basic_info(orig, tsz, inuse) && inuse == base_inuse,
              "cross-task tests restore orig inuse");
      }
    }

    // 5. Port set: removes members and frees port set while preserving members and other sets.
    {
      uint32_t pset1 = ipc::port_allocate(3);
      uint32_t pset2 = ipc::port_allocate(3);
      uint32_t m1 = ipc::port_allocate(1);
      uint32_t m2 = ipc::port_allocate(1);
      check(ipc::port_insert_member(m1, pset1) == 0 && ipc::port_insert_member(m1, pset2) == 0 &&
                ipc::port_insert_member(m2, pset1) == 0,
            "populate port sets for port_destroy");
      check(ipc::port_destroy(orig, pset1) == 0, "port_destroy port set succeeds");
      check(ipc::port_type(pset1, &type) == 15, "destroyed port set name invalid");
      check(ipc::port_type(m1, &type) == 0 && type == ipc::TYPE_RECEIVE &&
                ipc::port_type(m2, &type) == 0 && type == ipc::TYPE_RECEIVE,
            "port set members survive port_destroy");
      check(ipc::port_extract_member(m1, pset2) == 0, "member remains in second port set");
      check(ipc::port_destroy(orig, pset2) == 0 && ipc::port_destroy(orig, m1) == 0 &&
                ipc::port_destroy(orig, m2) == 0,
            "cleanup port set test ports");
      check(ipc::port_space_basic_info(orig, tsz, inuse) && inuse == base_inuse,
            "port set port_destroy restores inuse");
    }

    // 6. Dead-name entry with multiple urefs removed in one call.
    {
      uint32_t dead = ipc::port_allocate(4);
      check(dead != 0 && ipc::port_mod_refs(dead, 4, +3) == 0, "create dead name with 4 urefs");
      check(ipc::port_destroy(orig, dead) == 0, "port_destroy dead name succeeds");
      check(ipc::port_type(dead, &type) == 15, "dead name invalid immediately after port_destroy");
      check(ipc::port_space_basic_info(orig, tsz, inuse) && inuse == base_inuse,
            "dead name port_destroy restores inuse");
    }

    // 7. Constructed unguarded port with send right inserted.
    {
      uint32_t flags = 0x10u /*MPO_INSERT_SEND_RIGHT*/;
      uint32_t gp = ipc::port_construct(reinterpret_cast<uint64_t>(&flags), 0);
      check(gp != 0 && ipc::port_destroy(orig, gp) == 0 && ipc::port_type(gp, &type) == 15,
            "port_destroy constructed unguarded port frees receive and send rights");
      check(ipc::port_space_basic_info(orig, tsz, inuse) && inuse == base_inuse,
            "constructed port_destroy restores inuse");
    }

    // 8. Handle kobject with multiple send urefs and fixed task/host ports.
    {
      uint32_t wk = ipc::kobject_port(mig::Kobj::kWorkInterval, 777);
      check(wk != 0 && ipc::port_mod_refs(wk, 0, +2) == 0 && ipc::port_destroy(orig, wk) == 0 &&
                ipc::kobject_of(wk) == mig::Kobj::kNone && ipc::port_type(wk, &type) == 15,
            "port_destroy handle kobject drops all send urefs and frees backing port");
      uint32_t task_refs = 0;
      check(ipc::port_get_refs(orig, ipc::kTaskName, 0, &task_refs) == 0 &&
                ipc::port_destroy(orig, ipc::kTaskName) == 20 &&
                ipc::port_get_refs(orig, ipc::kTaskName, 0, &refs) == 0 && refs == task_refs &&
                ipc::kobject_of(ipc::kTaskName) == mig::Kobj::kTask,
            "port_destroy on pinned task self port returns KERN_INVALID_CAPABILITY");
      check(ipc::port_mod_refs(ipc::kHostName, 0, +2) == 0 &&
                ipc::port_destroy(orig, ipc::kHostName) == 0 &&
                ipc::port_get_refs(orig, ipc::kHostName, 0, &refs) == 0 && refs == 1 &&
                ipc::kobject_of(ipc::kHostName) == mig::Kobj::kHost,
            "port_destroy on fixed host port clamps extra urefs and keeps fixed entry");
      check(ipc::port_space_basic_info(orig, tsz, inuse) && inuse == base_inuse,
            "handle and fixed port tests restore inuse");
    }

    // 9. Churn > kMaxPorts (65,536) allocate + port_destroy cycles to prove zero port leaks.
    {
      bool churn_ok = true;
      for (int i = 0; i < 66000; ++i) {
        uint32_t p = ipc::port_allocate(1);
        if (!p || ipc::port_destroy(orig, p) != 0) {
          churn_ok = false;
          break;
        }
      }
      check(churn_ok, "66000 allocate+port_destroy cycles without exhausting port table");
      check(ipc::port_space_basic_info(orig, tsz, inuse) && inuse == base_inuse,
            "66000 port_destroy churn leaves zero leaked namespace entries");
    }
  }

  // mig::kKobjCount must include mig::Kobj::kTaskName (the last kernel-object kind).
  static_assert(static_cast<int>(mig::Kobj::kTaskName) < mig::kKobjCount,
                "mig::kKobjCount must cover mig::Kobj::kTaskName");
  static_assert(mig::kKobjCount == static_cast<int>(mig::Kobj::kCount));

  // MACH_NOTIFY_PORT_DESTROYED (69): replacing or cancelling returns the previous send-once right
  // (or MACH_PORT_DEAD if the previous notify port died).
  {
    const int orig = ipc::current_task();
    uint32_t tsz = 0, base_inuse = 0, inuse = 0, type = 0;
    check(ipc::port_space_basic_info(orig, tsz, base_inuse), "port_destroyed previous baseline");

    uint32_t target = ipc::port_allocate(1);
    uint32_t np1 = ipc::port_allocate(1);
    uint32_t np2 = ipc::port_allocate(1);
    uint32_t np3 = ipc::port_allocate(1);
    uint32_t prev = 0x1234u;
    check(ipc::port_request_notification(target, 69 /*PORT_DESTROYED*/, 0, np1, 21 /*MAKE_SEND_ONCE*/,
                                         &prev) == 0 &&
              prev == 0,
          "PORT_DESTROYED initial arm returns previous == MACH_PORT_NULL");

    // Replacing returns the previous send-once right to np1.
    prev = 0;
    check(ipc::port_request_notification(target, 69, 0, np2, 21 /*MAKE_SEND_ONCE*/, &prev) == 0 &&
              prev != 0 && prev != ~0u && ipc::port_type(prev, &type) == 0 && type == ipc::TYPE_SEND_ONCE,
          "PORT_DESTROYED replace returns previous send-once right");
    check(ipc::port_deallocate(prev) == 0, "deallocate previous PORT_DESTROYED send-once right");
    uint8_t nbuf[64] = {};
    uint32_t nsz = 0, nid = 0;
    check(ipc::receive_into(np1, 2, reinterpret_cast<uint64_t>(nbuf), sizeof nbuf, &nsz) == 0 &&
              nsz >= 24 && (memcpy(&nid, nbuf + 20, 4), nid == 71 /*MACH_NOTIFY_SEND_ONCE*/),
          "deallocating replaced PORT_DESTROYED previous notifies np1 with SEND_ONCE");
    check(ipc::receive_into(np2, 2, reinterpret_cast<uint64_t>(nbuf), sizeof nbuf, &nsz) ==
              ipc::MACH_RCV_TIMED_OUT,
          "np2 remains empty while armed as current PORT_DESTROYED target");

    // Cancelling with MACH_PORT_NULL returns the previous send-once right to np2.
    prev = 0;
    check(ipc::port_request_notification(target, 69, 0, 0, 18 /*MOVE_SEND_ONCE*/, &prev) == 0 &&
              prev != 0 && prev != ~0u && ipc::port_type(prev, &type) == 0 && type == ipc::TYPE_SEND_ONCE,
          "PORT_DESTROYED cancel returns previous send-once right");
    check(ipc::port_deallocate(prev) == 0, "deallocate cancelled PORT_DESTROYED send-once right");
    check(ipc::receive_into(np2, 2, reinterpret_cast<uint64_t>(nbuf), sizeof nbuf, &nsz) == 0 &&
              nsz >= 24 && (memcpy(&nid, nbuf + 20, 4), nid == 71 /*MACH_NOTIFY_SEND_ONCE*/),
          "deallocating cancelled PORT_DESTROYED previous notifies np2 with SEND_ONCE");

    // Cancelling again when disarmed returns MACH_PORT_NULL.
    prev = 0x5678u;
    check(ipc::port_request_notification(target, 69, 0, 0, 18 /*MOVE_SEND_ONCE*/, &prev) == 0 &&
              prev == 0,
          "PORT_DESTROYED cancel when unarmed returns MACH_PORT_NULL");

    // If the armed notify port died before cancel, previous is MACH_PORT_DEAD.
    prev = 0;
    check(ipc::port_request_notification(target, 69, 0, np3, 21 /*MAKE_SEND_ONCE*/, &prev) == 0 &&
              prev == 0,
          "PORT_DESTROYED arm np3");
    check(ipc::port_destruct(np3, 0, 0) == 0, "destroy np3 while armed for PORT_DESTROYED");
    check(ipc::port_request_notification(target, 69, 0, 0, 18 /*MOVE_SEND_ONCE*/, &prev) == 0 &&
              prev == ~0u,
          "PORT_DESTROYED cancel after notify port died returns MACH_PORT_DEAD");
    check(ipc::port_deallocate(prev) == 0, "deallocate MACH_PORT_DEAD previous");

    // Target is disarmed: destroying it kills it instead of rescuing to np1/np2.
    check(ipc::port_destruct(target, 0, 0) == 0, "destroy disarmed target port");
    check(ipc::receive_into(np1, 2, reinterpret_cast<uint64_t>(nbuf), sizeof nbuf, &nsz) ==
                  ipc::MACH_RCV_TIMED_OUT &&
              ipc::receive_into(np2, 2, reinterpret_cast<uint64_t>(nbuf), sizeof nbuf, &nsz) ==
                  ipc::MACH_RCV_TIMED_OUT,
          "disarmed target destruction sends no stray PORT_DESTROYED");
    check(ipc::port_destruct(np1, 0, 0) == 0 && ipc::port_destruct(np2, 0, 0) == 0,
          "cleanup PORT_DESTROYED test ports");
    check(ipc::port_space_basic_info(orig, tsz, inuse) && inuse == base_inuse,
          "PORT_DESTROYED previous tests restore inuse");

    // Full-namespace PORT_DESTROYED (69) cancel and replace must return KERN_NO_SPACE
    // instead of aborting, keep the existing registration intact, and dispose rejected
    // incoming send-once rights cleanly.
    const int32_t pid_full = 404;
    int task_full = ipc::task_create_for_spawn(pid_full, orig);
    check(task_full >= 0, "create task for full-namespace notification test");
    if (task_full >= 0) {
      ipc::become_task(task_full);
      uint32_t ft = ipc::port_allocate(1);
      uint32_t fnp1 = ipc::port_allocate(1);
      uint32_t fnp2 = ipc::port_allocate(1);
      uint32_t fnp3 = ipc::port_allocate(1);
      prev = 0x1234u;
      check(ipc::port_request_notification(ft, 69 /*PORT_DESTROYED*/, 0, fnp1, 21 /*MAKE_SEND_ONCE*/,
                                           &prev) == 0 &&
                prev == 0,
            "full-namespace test arms initial PORT_DESTROYED on fnp1");
      check(ipc::port_insert_right(fnp2, fnp2, 21 /*MAKE_SEND_ONCE*/) == 0,
            "insert send-once right on fnp2 for MOVE_SEND_ONCE replace test");

      // Exhaust the task's name table with dead names (no global Port table pressure).
      uint32_t saved_dead[2] = {};
      int saved_count = 0;
      int dkr = 0;
      while (true) {
        dkr = -1;
        uint32_t dn = ipc::port_allocate(4 /*DEAD_NAME*/, &dkr);
        if (!dn) break;
        if (saved_count < 2) saved_dead[saved_count++] = dn;
      }
      uint32_t full_inuse = 0;
      check(dkr == 3 /*KERN_NO_SPACE*/ && saved_count == 2 &&
                ipc::port_space_basic_info(task_full, tsz, full_inuse),
            "dead-name fill exhausts task namespace with KERN_NO_SPACE");

      // Cancel (notify == 0) while full fails with KERN_NO_SPACE and keeps fnp1 armed.
      prev = 0x1234u;
      check(ipc::port_request_notification(ft, 69, 0, 0, 18 /*MOVE_SEND_ONCE*/, &prev) ==
                    3 /*KERN_NO_SPACE*/ &&
                prev == 0,
            "full-namespace PORT_DESTROYED cancel returns KERN_NO_SPACE without aborting");
      check(ipc::receive_into(fnp1, 2, reinterpret_cast<uint64_t>(nbuf), sizeof nbuf, &nsz) ==
                    ipc::MACH_RCV_TIMED_OUT &&
                ipc::port_space_basic_info(task_full, tsz, inuse) && inuse == full_inuse,
            "failed full-namespace PORT_DESTROYED cancel keeps fnp1 quiet and inuse intact");

      // Replace (notify == fnp2, MAKE_SEND_ONCE) while full returns KERN_NO_SPACE and
      // disposes the rejected incoming send-once right via MACH_NOTIFY_SEND_ONCE.
      prev = 0x5678u;
      check(ipc::port_request_notification(ft, 69, 0, fnp2, 21 /*MAKE_SEND_ONCE*/, &prev) ==
                    3 /*KERN_NO_SPACE*/ &&
                prev == 0,
            "full-namespace PORT_DESTROYED replace (MAKE_SEND_ONCE) returns KERN_NO_SPACE");
      check(ipc::receive_into(fnp2, 2, reinterpret_cast<uint64_t>(nbuf), sizeof nbuf, &nsz) == 0 &&
                nsz >= 24 && (memcpy(&nid, nbuf + 20, 4), nid == 71 /*MACH_NOTIFY_SEND_ONCE*/),
            "failed MAKE_SEND_ONCE PORT_DESTROYED replace disposes incoming right via SEND_ONCE");
      check(ipc::receive_into(fnp2, 2, reinterpret_cast<uint64_t>(nbuf), sizeof nbuf, &nsz) ==
                    ipc::MACH_RCV_TIMED_OUT &&
                ipc::receive_into(fnp1, 2, reinterpret_cast<uint64_t>(nbuf), sizeof nbuf, &nsz) ==
                    ipc::MACH_RCV_TIMED_OUT &&
                ipc::port_space_basic_info(task_full, tsz, inuse) && inuse == full_inuse,
            "failed MAKE_SEND_ONCE PORT_DESTROYED replace preserves fnp1 and leaks nothing");

      // Replace (notify == fnp2, MOVE_SEND_ONCE on shared recv+sonce name) while full
      // consumes and disposes the moved send-once right without leaking it.
      prev = 0x9abcu;
      uint32_t so_refs = 99;
      check(ipc::port_request_notification(ft, 69, 0, fnp2, 18 /*MOVE_SEND_ONCE*/, &prev) ==
                    3 /*KERN_NO_SPACE*/ &&
                prev == 0,
            "full-namespace PORT_DESTROYED replace (MOVE_SEND_ONCE) returns KERN_NO_SPACE");
      check(ipc::port_get_refs(task_full, fnp2, 2 /*SEND_ONCE*/, &so_refs) == 0 && so_refs == 0,
            "failed MOVE_SEND_ONCE PORT_DESTROYED replace consumed incoming send-once uref");
      check(ipc::receive_into(fnp2, 2, reinterpret_cast<uint64_t>(nbuf), sizeof nbuf, &nsz) == 0 &&
                nsz >= 24 && (memcpy(&nid, nbuf + 20, 4), nid == 71 /*MACH_NOTIFY_SEND_ONCE*/),
            "failed MOVE_SEND_ONCE PORT_DESTROYED replace disposes incoming right via SEND_ONCE");
      check(ipc::receive_into(fnp1, 2, reinterpret_cast<uint64_t>(nbuf), sizeof nbuf, &nsz) ==
                ipc::MACH_RCV_TIMED_OUT,
            "failed MOVE_SEND_ONCE PORT_DESTROYED replace preserves fnp1");

      // Free space and destroy ft: the preserved fnp1 registration must still rescue ft.
      check(ipc::port_deallocate(saved_dead[0]) == 0, "free one dead name in full task");
      check(ipc::port_destruct(ft, 0, 0) == 0, "destroy ft with preserved PORT_DESTROYED");
      uint8_t rbuf[96] = {};
      uint32_t rsz = 0, rid = 0, rescued = 0;
      check(ipc::receive_into(fnp1, 2, reinterpret_cast<uint64_t>(rbuf), sizeof rbuf, &rsz) == 0 &&
                rsz >= 40 && (memcpy(&rid, rbuf + 20, 4), rid == 69 /*PORT_DESTROYED*/) &&
                (memcpy(&rescued, rbuf + 28, 4), rescued != 0) &&
                ipc::port_type(rescued, &type) == 0 && type == ipc::TYPE_RECEIVE,
            "preserved PORT_DESTROYED still rescues ft to fnp1 after freeing space");
      check(ipc::receive_into(fnp2, 2, reinterpret_cast<uint64_t>(nbuf), sizeof nbuf, &nsz) ==
                ipc::MACH_RCV_TIMED_OUT,
            "rejected fnp2 receives no stray PORT_DESTROYED rescue");

      // Dead or null previous rights need no namespace slot, even when completely full.
      prev = 0;
      check(ipc::port_request_notification(rescued, 69, 0, fnp3, 21 /*MAKE_SEND_ONCE*/, &prev) == 0 &&
                prev == 0,
            "arm PORT_DESTROYED with fnp3 before dead-previous full-namespace check");
      check(ipc::port_destruct(fnp3, 0, 0) == 0, "destroy fnp3 while armed");
      while (ipc::port_allocate(4 /*DEAD_NAME*/, &dkr) != 0) {}
      check(dkr == 3 /*KERN_NO_SPACE*/, "refill task namespace to capacity");
      prev = 0;
      check(ipc::port_request_notification(rescued, 69, 0, 0, 18, &prev) == 0 && prev == ~0u,
            "full-namespace PORT_DESTROYED cancel with dead previous succeeds with MACH_PORT_DEAD");
      prev = 0x5678u;
      check(ipc::port_request_notification(rescued, 69, 0, 0, 18, &prev) == 0 && prev == 0,
            "full-namespace PORT_DESTROYED cancel when unarmed succeeds with MACH_PORT_NULL");

      // NO_SENDERS (70) and DEAD_NAME (72) share the same non-fatal previous-right path.
      prev = 0;
      check(ipc::port_request_notification(rescued, 70 /*NO_SENDERS*/, 1, fnp1, 21, &prev) == 0 &&
                prev == 0,
            "full-namespace initial NO_SENDERS arm succeeds without needing a slot");
      prev = 0x1111u;
      check(ipc::port_request_notification(rescued, 70 /*NO_SENDERS*/, 1, 0, 18, &prev) ==
                    3 /*KERN_NO_SPACE*/ &&
                prev == 0,
            "full-namespace NO_SENDERS cancel returns KERN_NO_SPACE without aborting");
      prev = 0;
      check(ipc::port_request_notification(rescued, 72 /*DEAD_NAME*/, 0, fnp1, 21, &prev) == 0 &&
                prev == 0,
            "full-namespace initial DEAD_NAME arm succeeds without needing a slot");
      prev = 0x2222u;
      check(ipc::port_request_notification(rescued, 72 /*DEAD_NAME*/, 0, 0, 18, &prev) ==
                    3 /*KERN_NO_SPACE*/ &&
                prev == 0,
            "full-namespace DEAD_NAME cancel returns KERN_NO_SPACE without aborting");
      check(ipc::receive_into(fnp1, 2, reinterpret_cast<uint64_t>(nbuf), sizeof nbuf, &nsz) ==
                ipc::MACH_RCV_TIMED_OUT,
            "failed full-namespace NO_SENDERS/DEAD_NAME cancels keep fnp1 quiet");

      ipc::become_task(orig);
      ipc::task_destroy(task_full, pid_full);
      check(ipc::pid_of_task(task_full) == -1 &&
                ipc::port_space_basic_info(orig, tsz, inuse) && inuse == base_inuse,
            "full-namespace notification task cleanup restores orig inuse");
    }
  }

  // Per-task Kind::kNormal receive-port containment (kMaxTaskRecvPorts): non-pid-1 tasks hit
  // KERN_NO_SPACE (3) without leaking names or ports, other tasks and pid 1 (launchd) keep
  // allocating, and every receive-right destroy/transfer path decrements recv_ports accurately.
  {
    const int orig = ipc::current_task();
    uint32_t tsz = 0, orig_base = 0, inuse = 0, type = 0;
    check(ipc::port_space_basic_info(orig, tsz, orig_base), "recv-cap baseline inuse");

    int kr = -1;
    check(ipc::port_allocate(99, &kr) == 0 && kr == 4 /*KERN_INVALID_ARGUMENT*/,
          "port_allocate unknown right returns KERN_INVALID_ARGUMENT");

    auto send_port_desc = [](uint32_t dest_tx, uint32_t right_name, uint32_t disp, uint32_t msgid) {
      uint8_t buf[24 + 4 + 12] = {};
      uint32_t bits = 0x80000000u | 19 /*COPY_SEND*/;
      uint32_t sz = sizeof buf, count = 1;
      memcpy(buf, &bits, 4);
      memcpy(buf + 4, &sz, 4);
      memcpy(buf + 8, &dest_tx, 4);
      memcpy(buf + 20, &msgid, 4);
      memcpy(buf + 24, &count, 4);
      memcpy(buf + 28, &right_name, 4);
      buf[28 + 10] = static_cast<uint8_t>(disp);
      buf[28 + 11] = 0;  // MACH_MSG_PORT_DESCRIPTOR
      trap::Ctx ctx{};
      ipc::MsgArgs a{};
      a.options = 1;
      a.bits = bits;
      a.send_size = sz;
      a.remote = dest_tx;
      a.id = msgid;
      a.buf = reinterpret_cast<uint64_t>(buf);
      return ipc::mach_msg(ctx, a) == ipc::MACH_MSG_SUCCESS;
    };
    auto recv_port_desc = [](uint32_t rx, uint32_t* out_id, uint32_t* out_port) {
      uint8_t rcv[96] = {};
      uint32_t osz = 0;
      if (ipc::receive_into(rx, 2, reinterpret_cast<uint64_t>(rcv), sizeof rcv, &osz) != 0 || osz < 40)
        return false;
      if (out_id) memcpy(out_id, rcv + 20, 4);
      memcpy(out_port, rcv + 28, 4);
      return *out_port != 0;
    };

    const int32_t pid_a = 401, pid_b = 402;
    int task_a = ipc::task_create_for_spawn(pid_a, orig);
    int task_b = ipc::task_create_for_spawn(pid_b, orig);
    int task_init = ipc::task_create_for_spawn(1 /*launchd*/, orig);
    check(task_a >= 0 && task_b >= 0 && task_init >= 0, "create tasks for recv-port cap test");
    if (task_a >= 0 && task_b >= 0 && task_init >= 0) {
      ipc::set_task_comm(task_a, "/usr/libexec/homed");
      ipc::set_task_comm(task_b, "/usr/libexec/peer");
      ipc::set_task_comm(task_init, "/sbin/launchd");

      static uint32_t a_ports[ipc::kMaxTaskRecvPorts];
      static uint32_t b_ports[ipc::kMaxTaskRecvPorts];

      // 1. Fill task_a (pid 401) to exact kMaxTaskRecvPorts using port_allocate + port_construct.
      ipc::become_task(task_a);
      uint32_t a_base = 0;
      check(ipc::port_space_basic_info(task_a, tsz, a_base), "task_a baseline inuse");
      bool fill_a_ok = true;
      for (uint32_t i = 0; i < ipc::kMaxTaskRecvPorts - 1; ++i) {
        kr = -1;
        a_ports[i] = ipc::port_allocate(1, &kr);
        if (!a_ports[i] || kr != 0) { fill_a_ok = false; break; }
      }
      uint32_t cflags = 0x10u;  // MPO_INSERT_SEND_RIGHT
      kr = -1;
      a_ports[ipc::kMaxTaskRecvPorts - 1] =
          ipc::port_construct(reinterpret_cast<uint64_t>(&cflags), 0x1234ull, &kr);
      if (!a_ports[ipc::kMaxTaskRecvPorts - 1] || kr != 0) fill_a_ok = false;
      check(fill_a_ok, "non-pid-1 task allocates up to kMaxTaskRecvPorts normal receive ports");
      check(ipc::port_space_basic_info(task_a, tsz, inuse) &&
                inuse == a_base + ipc::kMaxTaskRecvPorts,
            "task_a namespace count matches kMaxTaskRecvPorts");

      // Next port_allocate(1) and port_construct fail with KERN_NO_SPACE (3) and leak no names.
      kr = -1;
      check(ipc::port_allocate(1, &kr) == 0 && kr == 3 /*KERN_NO_SPACE*/,
            "port_allocate(1) at cap returns KERN_NO_SPACE");
      kr = -1;
      check(ipc::port_construct(0, 0, &kr) == 0 && kr == 3 /*KERN_NO_SPACE*/,
            "port_construct at cap returns KERN_NO_SPACE");
      check(ipc::port_space_basic_info(task_a, tsz, inuse) &&
                inuse == a_base + ipc::kMaxTaskRecvPorts,
            "rejected port_allocate/port_construct leave zero leaked names");

      // Port sets and dead names remain allowed when Kind::kNormal receive ports are capped.
      kr = -1;
      uint32_t a_pset = ipc::port_allocate(3, &kr);
      check(a_pset != 0 && kr == 0, "port set allocation still succeeds when receive ports are capped");
      kr = -1;
      uint32_t a_dead = ipc::port_allocate(4, &kr);
      check(a_dead != 0 && kr == 0, "dead name allocation still succeeds when receive ports are capped");
      check(ipc::port_destroy(task_a, a_pset) == 0 && ipc::port_destroy(task_a, a_dead) == 0,
            "cleanup task_a port set and dead name");

      // 2. Another non-pid-1 task (task_b) can still allocate while task_a is capped.
      ipc::become_task(task_b);
      kr = -1;
      uint32_t b_bridge = ipc::port_allocate(1, &kr);
      check(b_bridge != 0 && kr == 0, "sibling task allocates receive port while task_a is capped");
      kr = -1;
      uint32_t b_pd = ipc::port_construct(0, 0, &kr);
      check(b_pd != 0 && kr == 0, "sibling task constructs receive port while task_a is capped");

      // 3. pid 1 (launchd) is exempt from the per-task cap.
      ipc::become_task(task_init);
      bool init_ok = true;
      for (uint32_t i = 0; i < ipc::kMaxTaskRecvPorts + 16; ++i) {
        kr = -1;
        uint32_t p = ipc::port_allocate(1, &kr);
        if (!p || kr != 0) { init_ok = false; break; }
      }
      check(init_ok, "pid 1 (launchd) is exempt and allocates past kMaxTaskRecvPorts");
      ipc::become_task(orig);
      ipc::task_destroy(task_init, 1);
      check(ipc::pid_of_task(task_init) == -1, "task_destroy reclaims pid 1 test ports");

      // Helper: while task_a is 1 below cap, allocating 1 succeeds and the next fails KERN_NO_SPACE.
      auto refill_exact = [&](uint32_t& slot, bool use_construct, const char* label) {
        int r1 = -1, r2 = -1;
        slot = use_construct ? ipc::port_construct(0, 0, &r1) : ipc::port_allocate(1, &r1);
        uint32_t extra = use_construct ? ipc::port_construct(0, 0, &r2) : ipc::port_allocate(1, &r2);
        check(slot != 0 && r1 == 0 && extra == 0 && r2 == 3 /*KERN_NO_SPACE*/, label);
      };

      // 4. port_destruct decrements recv_ports by exactly 1.
      ipc::become_task(task_a);
      check(ipc::port_destruct(a_ports[0], 0, 0) == 0, "task_a port_destruct frees one slot");
      refill_exact(a_ports[0], false, "port_destruct decremented recv_ports by exactly 1");

      // 5. port_mod_refs(RECEIVE, -1) decrements recv_ports by exactly 1.
      check(ipc::port_mod_refs(a_ports[1], 1 /*RECEIVE*/, -1) == 0,
            "task_a port_mod_refs(RECEIVE, -1) frees one slot");
      refill_exact(a_ports[1], true, "port_mod_refs(RECEIVE, -1) decremented recv_ports by exactly 1");

      // 6. Same-task port_destroy decrements recv_ports by exactly 1.
      check(ipc::port_destroy(task_a, a_ports[2]) == 0, "task_a port_destroy frees one slot");
      refill_exact(a_ports[2], false, "same-task port_destroy decremented recv_ports by exactly 1");

      // 7. Cross-task port_destroy decrements target task's recv_ports by exactly 1.
      ipc::become_task(task_b);
      check(ipc::port_destroy(task_a, a_ports[3], pid_a) == 0,
            "cross-task port_destroy frees one slot in task_a");
      ipc::become_task(task_a);
      refill_exact(a_ports[3], false, "cross-task port_destroy decremented recv_ports by exactly 1");

      // 8. MOVE_RECEIVE transfer task_a -> task_b decrements task_a immediately (while in transit)
      //    and increments task_b upon receive.
      ipc::become_task(task_b);
      check(ipc::special_port_set(task_a, 4, b_bridge) == 0, "publish b_bridge to task_a");
      ipc::become_task(task_a);
      uint32_t a_to_b = 0;
      check(ipc::special_port_get(task_a, 4, &a_to_b) == 0 && a_to_b != 0 &&
                ipc::special_port_set(task_a, 4, 0) == 0,
            "task_a retrieves b_bridge send right");
      check(send_port_desc(a_to_b, a_ports[4], 16 /*MOVE_RECEIVE*/, 0x7001),
            "task_a moves receive right in transit to task_b");
      refill_exact(a_ports[4], false, "in-transit MOVE_RECEIVE decremented task_a recv_ports by 1");
      ipc::become_task(task_b);
      uint32_t got_id = 0, moved_b = 0;
      check(recv_port_desc(b_bridge, &got_id, &moved_b) && got_id == 0x7001 &&
                ipc::port_type(moved_b, &type) == 0 && type == ipc::TYPE_RECEIVE,
            "task_b receives transferred receive right");

      // 9. MOVE_RECEIVE destroyed unread in transit does not double-decrement task_a.
      kr = -1;
      uint32_t b_drop = ipc::port_allocate(1, &kr);
      check(b_drop != 0 && kr == 0 && ipc::special_port_set(task_a, 4, b_drop) == 0,
            "publish transient drop queue to task_a");
      ipc::become_task(task_a);
      uint32_t a_to_drop = 0;
      check(ipc::special_port_get(task_a, 4, &a_to_drop) == 0 && a_to_drop != 0 &&
                ipc::special_port_set(task_a, 4, 0) == 0,
            "task_a retrieves drop queue send right");
      check(send_port_desc(a_to_drop, a_ports[5], 16 /*MOVE_RECEIVE*/, 0x7002),
            "task_a moves receive right to soon-destroyed queue");
      check(ipc::port_deallocate(a_to_drop) == 0, "task_a releases drop queue send right");
      ipc::become_task(task_b);
      check(ipc::port_destruct(b_drop, 0, 0) == 0,
            "task_b destroys queue holding unread MOVE_RECEIVE message");
      ipc::become_task(task_a);
      refill_exact(a_ports[5], false,
                   "destroying unread MOVE_RECEIVE does not double-decrement task_a recv_ports");

      // 10. PORT_DESTROYED rescue from task_a to task_b decrements task_a and increments task_b.
      // Use a_ports[6] itself to receive a send-once right to task_b's b_pd.
      check(ipc::special_port_set(task_b, 4, a_ports[6]) == 0, "publish a_ports[6] to task_b");
      ipc::become_task(task_b);
      uint32_t b_to_a6 = 0;
      check(ipc::special_port_get(task_b, 4, &b_to_a6) == 0 && b_to_a6 != 0 &&
                ipc::special_port_set(task_b, 4, 0) == 0,
            "task_b retrieves send right to a_ports[6]");
      check(send_port_desc(b_to_a6, b_pd, 21 /*MAKE_SEND_ONCE*/, 0x7003),
            "task_b sends MAKE_SEND_ONCE of b_pd to task_a");
      check(ipc::port_deallocate(b_to_a6) == 0, "task_b drops send right to a_ports[6]");
      ipc::become_task(task_a);
      uint32_t a_pd_so = 0, prev_pd = 0;
      check(recv_port_desc(a_ports[6], &got_id, &a_pd_so) && got_id == 0x7003,
            "task_a receives send-once right to b_pd");
      check(ipc::port_request_notification(a_ports[6], 69 /*PORT_DESTROYED*/, 0, a_pd_so,
                                           18 /*MOVE_SEND_ONCE*/, &prev_pd) == 0 &&
                prev_pd == 0,
            "task_a arms PORT_DESTROYED targeting task_b's b_pd");
      check(ipc::port_destruct(a_ports[6], 0, 0) == 0,
            "task_a destroys port with PORT_DESTROYED rescue");
      refill_exact(a_ports[6], false, "PORT_DESTROYED rescue decremented task_a recv_ports by 1");

      // Verify task_b receives the rescued port and BOTH moved_b + rescued_b count toward task_b's cap.
      ipc::become_task(task_b);
      uint32_t rescued_b = 0;
      check(recv_port_desc(b_pd, &got_id, &rescued_b) && got_id == 69 &&
                ipc::port_type(rescued_b, &type) == 0 && type == ipc::TYPE_RECEIVE,
            "task_b receives rescued receive right via PORT_DESTROYED");
      // task_b currently holds 4 live Kind::kNormal receive ports: b_bridge, b_pd, moved_b, rescued_b.
      constexpr uint32_t kExistingB = 4;
      bool fill_b_ok = true;
      for (uint32_t i = 0; i < ipc::kMaxTaskRecvPorts - kExistingB; ++i) {
        kr = -1;
        b_ports[i] = ipc::port_allocate(1, &kr);
        if (!b_ports[i] || kr != 0) { fill_b_ok = false; break; }
      }
      kr = -1;
      uint32_t b_over = ipc::port_allocate(1, &kr);
      check(fill_b_ok && b_over == 0 && kr == 3 /*KERN_NO_SPACE*/,
            "transferred and rescued receive rights count accurately toward receiver's cap");

      // 10a. Incoming MOVE_RECEIVE into task_b already at kMaxTaskRecvPorts still delivers
      //      (recv_ports becomes kMaxTaskRecvPorts + 1), local allocations stay blocked, and
      //      destroying two receive rights restores allocation headroom with zero drift.
      ipc::become_task(task_a);
      check(send_port_desc(a_to_b, a_ports[7], 16 /*MOVE_RECEIVE*/, 0x7004),
            "task_a sends MOVE_RECEIVE to task_b already at kMaxTaskRecvPorts");
      refill_exact(a_ports[7], false, "over-cap MOVE_RECEIVE decremented task_a recv_ports by 1");
      check(ipc::port_deallocate(a_to_b) == 0, "task_a drops b_bridge send right");

      ipc::become_task(task_b);
      uint32_t moved_over_b = 0;
      check(recv_port_desc(b_bridge, &got_id, &moved_over_b) && got_id == 0x7004 &&
                ipc::port_type(moved_over_b, &type) == 0 && type == ipc::TYPE_RECEIVE,
            "task_b at kMaxTaskRecvPorts preserves incoming MOVE_RECEIVE delivery");
      kr = -1;
      int kr_c = -1;
      check(ipc::port_allocate(1, &kr) == 0 && kr == 3 /*KERN_NO_SPACE*/ &&
                ipc::port_construct(0, 0, &kr_c) == 0 && kr_c == 3 /*KERN_NO_SPACE*/,
            "local allocations remain blocked at kMaxTaskRecvPorts + 1 after MOVE_RECEIVE");
      check(ipc::port_destruct(moved_over_b, 0, 0) == 0,
            "task_b destroys first receive right from kMaxTaskRecvPorts + 1");
      kr = -1;
      check(ipc::port_allocate(1, &kr) == 0 && kr == 3 /*KERN_NO_SPACE*/,
            "destroying one port from kMaxTaskRecvPorts + 1 returns to exact threshold");
      check(ipc::port_destruct(rescued_b, 0, 0) == 0,
            "task_b destroys second receive right to restore allocation headroom");
      kr = -1;
      uint32_t b_after1 = ipc::port_allocate(1, &kr);
      int kr2 = -1;
      uint32_t b_over2 = ipc::port_allocate(1, &kr2);
      check(b_after1 != 0 && kr == 0 && b_over2 == 0 && kr2 == 3 /*KERN_NO_SPACE*/,
            "destroying two receive rights after over-cap MOVE_RECEIVE restores 1 slot with zero drift");

      // 10b. Incoming PORT_DESTROYED rescue into task_b already at kMaxTaskRecvPorts also
      //      preserves delivery and exact recv_ports accounting.
      ipc::become_task(task_a);
      check(ipc::special_port_set(task_b, 4, a_ports[8]) == 0, "publish a_ports[8] to task_b");
      ipc::become_task(task_b);
      uint32_t b_to_a8 = 0;
      check(ipc::special_port_get(task_b, 4, &b_to_a8) == 0 && b_to_a8 != 0 &&
                ipc::special_port_set(task_b, 4, 0) == 0,
            "task_b retrieves send right to a_ports[8]");
      check(send_port_desc(b_to_a8, b_pd, 21 /*MAKE_SEND_ONCE*/, 0x7005),
            "task_b sends MAKE_SEND_ONCE of b_pd to task_a for over-cap rescue");
      check(ipc::port_deallocate(b_to_a8) == 0, "task_b drops send right to a_ports[8]");
      ipc::become_task(task_a);
      uint32_t a_pd_so2 = 0, prev_pd2 = 0;
      check(recv_port_desc(a_ports[8], &got_id, &a_pd_so2) && got_id == 0x7005,
            "task_a receives send-once right to b_pd for over-cap rescue");
      check(ipc::port_request_notification(a_ports[8], 69 /*PORT_DESTROYED*/, 0, a_pd_so2,
                                           18 /*MOVE_SEND_ONCE*/, &prev_pd2) == 0 &&
                prev_pd2 == 0,
            "task_a arms PORT_DESTROYED targeting capped task_b");
      check(ipc::port_destruct(a_ports[8], 0, 0) == 0,
            "task_a destroys port triggering PORT_DESTROYED rescue into capped task_b");
      refill_exact(a_ports[8], false, "over-cap PORT_DESTROYED rescue decremented task_a recv_ports by 1");

      ipc::become_task(task_b);
      uint32_t rescued_over_b = 0;
      check(recv_port_desc(b_pd, &got_id, &rescued_over_b) && got_id == 69 &&
                ipc::port_type(rescued_over_b, &type) == 0 && type == ipc::TYPE_RECEIVE,
            "task_b at kMaxTaskRecvPorts preserves incoming PORT_DESTROYED rescue");
      kr = -1;
      check(ipc::port_allocate(1, &kr) == 0 && kr == 3 /*KERN_NO_SPACE*/,
            "local port_allocate remains blocked at kMaxTaskRecvPorts + 1 after PORT_DESTROYED rescue");
      check(ipc::port_destruct(rescued_over_b, 0, 0) == 0,
            "task_b destroys over-cap rescued port");
      kr = -1;
      check(ipc::port_allocate(1, &kr) == 0 && kr == 3 /*KERN_NO_SPACE*/,
            "destroying over-cap rescued port returns task_b to exact threshold");
      check(ipc::port_destruct(moved_b, 0, 0) == 0,
            "task_b destroys second port after over-cap rescue");
      kr = -1;
      uint32_t b_after2 = ipc::port_allocate(1, &kr);
      kr2 = -1;
      uint32_t b_over3 = ipc::port_allocate(1, &kr2);
      check(b_after2 != 0 && kr == 0 && b_over3 == 0 && kr2 == 3 /*KERN_NO_SPACE*/,
            "destroying two ports after over-cap PORT_DESTROYED rescue restores 1 slot with zero drift");

      // 10c. Cross-task port_allocate_task, port_extract_right(MOVE_RECEIVE), and
      //      port_insert_right_task(MOVE_RECEIVE) keep Task::recv_ports exact.
      ipc::become_task(orig);
      uint32_t tp_a = ipc::task_port_name(task_a, pid_a);
      uint32_t tp_b = ipc::task_port_name(task_b, pid_b);
      uint32_t xname = 0x1234u, xpset = 0, xout = 0, xdisp = 0, xalloc = 0, xover = 0;
      check(tp_a != 0 && tp_b != 0, "acquire task ports for cross-task recv-cap test");
      check(ipc::port_allocate_task(tp_a, 1, &xname) == 3 /*KERN_NO_SPACE*/ && xname == 0,
            "port_allocate_task(RECEIVE) on capped task returns KERN_NO_SPACE");
      check(ipc::port_allocate_task(tp_a, 3, &xpset) == 0 && xpset != 0 &&
                ipc::port_destroy(task_a, xpset, pid_a) == 0,
            "port_allocate_task(PORT_SET) still succeeds on capped task");
      check(ipc::port_extract_right(task_a, pid_a, a_ports[9], 16 /*MOVE_RECEIVE*/, &xout, &xdisp) == 0 &&
                xout != 0 && xdisp == 16,
            "port_extract_right(MOVE_RECEIVE) takes receive right out of capped task_a");
      check(ipc::port_allocate_task(tp_a, 1, &xalloc) == 0 && xalloc != 0 &&
                ipc::port_allocate_task(tp_a, 1, &xover) == 3 /*KERN_NO_SPACE*/ && xover == 0,
            "port_extract_right(MOVE_RECEIVE) decremented task_a recv_ports by exactly 1");
      constexpr uint32_t kCrossInsertName = 0xF00003u;
      check(ipc::port_insert_right_task(tp_b, kCrossInsertName, xout, 16 /*MOVE_RECEIVE*/) == 0,
            "port_insert_right_task(MOVE_RECEIVE) delivers into capped task_b");
      check(ipc::port_allocate_task(tp_b, 1, &xover) == 3 /*KERN_NO_SPACE*/ && xover == 0,
            "port_allocate_task remains blocked at kMaxTaskRecvPorts + 1 after cross-task insert");
      check(ipc::port_mod_refs_task(tp_b, kCrossInsertName, 1 /*RECEIVE*/, -1) == 0,
            "destroy cross-task inserted receive right in task_b");
      check(ipc::port_allocate_task(tp_b, 1, &xover) == 3 /*KERN_NO_SPACE*/ && xover == 0,
            "destroying cross-task inserted port returns task_b to exact threshold");
      check(ipc::port_mod_refs_task(tp_b, b_after2, 1 /*RECEIVE*/, -1) == 0 &&
                ipc::port_allocate_task(tp_b, 1, &b_after2) == 0 && b_after2 != 0 &&
                ipc::port_allocate_task(tp_b, 1, &xover) == 3 /*KERN_NO_SPACE*/ && xover == 0,
            "destroying two ports after cross-task MOVE_RECEIVE insert restores 1 slot with zero drift");

      ipc::become_task(task_b);
      check(ipc::port_destruct(b_after1, 0, 0) == 0 && ipc::port_destruct(b_after2, 0, 0) == 0 &&
                ipc::port_destruct(b_bridge, 0, 0) == 0 && ipc::port_destruct(b_pd, 0, 0) == 0,
            "cleanup task_b named ports");

      // 11. task_destroy reclaims all ports and resets slot state for reuse.
      ipc::become_task(orig);
      ipc::task_destroy(task_a, pid_a);
      ipc::task_destroy(task_b, pid_b);
      check(ipc::port_deallocate(tp_a) == 0 && ipc::port_deallocate(tp_b) == 0,
            "release dead task ports after destroying task_a and task_b");
      check(ipc::pid_of_task(task_a) == -1 && ipc::pid_of_task(task_b) == -1,
            "task_destroy tears down capped tasks cleanly");
      int task_reused = ipc::task_create_for_spawn(403, orig);
      check(task_reused >= 0, "create task reusing retired slot");
      if (task_reused >= 0) {
        ipc::become_task(task_reused);
        kr = -1;
        uint32_t rp = ipc::port_allocate(1, &kr);
        check(rp != 0 && kr == 0, "reused task slot starts with recv_ports == 0 and allocates cleanly");
        ipc::become_task(orig);
        ipc::task_destroy(task_reused, 403);
      }
    }
    check(ipc::port_space_basic_info(orig, tsz, inuse) && inuse == orig_base,
          "recv-port containment tests restore orig inuse");
  }

  // A signal has given the wait its answer by the time the semaphore is destroyed, whether or
  // not the waiter has run since. Only who was not signaled is terminated.
  check_sem_rounds(1, [](uint32_t sem) { ipc::semaphore_signal(sem, false); ipc::semaphore_destroy(sem); }, 1, 0,
                   "semaphore signaled, then destroyed: the waiter succeeds");
  check_sem_rounds(3, [](uint32_t sem) { ipc::semaphore_signal(sem, true); ipc::semaphore_destroy(sem); }, 3, 0,
                   "semaphore signaled for all, then destroyed: every waiter succeeds");
  check_sem_rounds(2, [](uint32_t sem) { ipc::semaphore_signal(sem, false); ipc::semaphore_destroy(sem); }, 1, 1,
                   "semaphore signaled once, then destroyed: one of two waiters succeeds");
  check_sem_rounds(2, [](uint32_t sem) { ipc::semaphore_destroy(sem); }, 0, 2,
                   "semaphore destroyed: its waiters are terminated");

  // A POSIX signal ends the wait, and a semaphore's signal after it is for the next one.
  {
    struct sigaction sa {};
    sa.sa_handler = [](int) {};  // no SA_RESTART
    sigaction(SIGUSR2, &sa, nullptr);
    static uint32_t sem;
    static std::atomic<bool> done;
    int bad = 0;
    for (int i = 0; i < 100; ++i) {
      sem = ipc::semaphore_create(0);
      done = false;
      pthread_t t;
      if (pthread_create(&t, nullptr, [](void*) -> void* {
            uint64_t r = ipc::semaphore_wait(sem, 3000000000ll);
            done = true;
            return reinterpret_cast<void*>(r);
          }, nullptr) != 0)
        fatal("msgtest: no thread");
      while (ipc::semaphore_waiters(sem) < 1) usleep(50);
      // Again until it is done: the first may come before the thread is asleep.
      while (!done) { pthread_kill(t, SIGUSR2); usleep(50); }
      void* r;
      pthread_join(t, &r);
      ipc::semaphore_signal(sem, false);
      bad += reinterpret_cast<uint64_t>(r) != 14 || ipc::semaphore_wait(sem, 0) != 0;
      ipc::semaphore_destroy(sem);
    }
    check(bad == 0, "a wait interrupted by a POSIX signal is aborted, and the next takes the semaphore's");
  }

  // Batched port-ready notification and receive_into queue state.
  {
    // The two hooks count apart: with a batch hook set, watch_main must not fall back to
    // the single hook, and the port set is empty at registration, so no direct call either.
    static std::atomic<int> batch_hits{0}, single_hits{0};
    static std::atomic<uint64_t> last_cookie{0};
    ipc::set_ready_batch_hook([](const uint64_t* cookies, int count) {
      if (count > 0) last_cookie.store(cookies[count - 1], std::memory_order_release);
      batch_hits.fetch_add(count, std::memory_order_release);
    });
    uint32_t pset = ipc::port_allocate(3);  // MACH_PORT_RIGHT_PORT_SET
    uint32_t m1 = ipc::port_allocate(1);
    uint32_t m2 = ipc::port_allocate(1);
    ipc::port_insert_member(m1, pset);
    ipc::port_insert_member(m2, pset);
    ipc::set_ready_hook(pset, [](uint64_t) { single_hits.fetch_add(1, std::memory_order_release); },
                        0xfeedfaceULL);

    trap::Ctx ctx{};
    for (uint32_t dest : {m1, m1, m2}) {
      uint8_t msg[24] = {};
      uint32_t bits = 20, sz = sizeof msg, id = 0x1111;
      memcpy(msg, &bits, 4);
      memcpy(msg + 4, &sz, 4);
      memcpy(msg + 8, &dest, 4);
      memcpy(msg + 20, &id, 4);
      ipc::MsgArgs a{};
      a.options = 1;
      a.bits = bits;
      a.send_size = sz;
      a.remote = dest;
      a.id = id;
      a.buf = reinterpret_cast<uint64_t>(msg);
      check(ipc::mach_msg(ctx, a) == ipc::MACH_MSG_SUCCESS, "send to pset member");
    }
    for (int w = 0; w < 50 && batch_hits.load(std::memory_order_acquire) == 0; ++w) usleep(2000);
    check(batch_hits.load(std::memory_order_acquire) >= 1 &&
              last_cookie.load(std::memory_order_acquire) == 0xfeedfaceULL,
          "batch ready hook delivered port-set readiness");
    check(single_hits.load(std::memory_order_acquire) == 0,
          "single ready hook unused while a batch hook is set");

    uint8_t rcv[64] = {};
    uint32_t osz = 0, omember = 0;
    bool omore = false;
    check(ipc::receive_into(pset, 2, reinterpret_cast<uint64_t>(rcv), sizeof rcv, &osz, &omember,
                            &omore) == 0 &&
              omember == m1 && omore,
          "receive_into reports first member and remaining queue state");
    check(ipc::receive_into(pset, 2, reinterpret_cast<uint64_t>(rcv), sizeof rcv, &osz, &omember,
                            &omore) == 0 &&
              omember == m1 && omore,
          "receive_into reports second member and remaining queue state");
    check(ipc::receive_into(pset, 2, reinterpret_cast<uint64_t>(rcv), sizeof rcv, &osz, &omember,
                            &omore) == 0 &&
              omember == m2 && !omore,
          "receive_into reports final member and drained state");
    ipc::clear_ready_hook(pset, 0xfeedfaceULL);
  }

  // mk_timer_arm must still kick timer_main after CNTVCT_EL0 advances across suspend
  // (both when the cached deadline elapsed and when partial suspend leaves mono behind).
  {
    constexpr uint64_t kHz = 24000000ull;
    auto mono_ms = []() {
      struct timespec ts;
      clock_gettime(CLOCK_MONOTONIC, &ts);
      return static_cast<uint64_t>(ts.tv_sec) * 1000ull + static_cast<uint64_t>(ts.tv_nsec) / 1000000ull;
    };
    uint32_t t1 = ipc::mk_timer_create();
    uint32_t t2 = ipc::mk_timer_create();
    check(t1 != 0 && t2 != 0, "create mk_timers");

    // Case 1: full elapsed cached deadline across suspend.
    g_test_abs_time.store(100 * kHz, std::memory_order_release);
    check(ipc::mk_timer_arm(t1, 160 * kHz) == 0, "arm long timer before suspend");
    usleep(20000);
    // Simulate 120s suspend jump in hardware counter while CLOCK_MONOTONIC stayed frozen.
    g_test_abs_time.store(220 * kHz, std::memory_order_release);
    check(ipc::mk_timer_arm(t2, 220 * kHz + kHz / 100) == 0, "arm short timer after full suspend");
    usleep(15000);
    g_test_abs_time.store(220 * kHz + kHz / 50, std::memory_order_release);
    bool fired = false;
    for (int w = 0; w < 100; ++w) {
      uint32_t sz = 0;
      if (ipc::peek(t2, &sz) && sz > 0) { fired = true; break; }
      usleep(5000);
    }
    check(fired, "short timer after suspend fires promptly despite stale deadline");
    uint8_t drain[128];
    uint32_t osz = 0;
    ipc::receive_into(t1, 2 | 0x100 /*RCV_TIMEOUT*/, reinterpret_cast<uint64_t>(drain), sizeof drain, &osz);
    ipc::receive_into(t2, 2 | 0x100 /*RCV_TIMEOUT*/, reinterpret_cast<uint64_t>(drain), sizeof drain, &osz);

    // Case 2: partial suspend jump (cached cntvct deadline > new cntvct deadline, but mono wake > want).
    g_test_abs_time.store(300 * kHz, std::memory_order_release);
    check(ipc::mk_timer_arm(t1, 300 * kHz + (kHz / 5)) == 0, "arm 200ms timer before partial suspend");
    usleep(20000);
    uint64_t t_arm = mono_ms();
    g_test_abs_time.store(300 * kHz + (kHz * 150 / 1000), std::memory_order_release);
    // +80ms from jumped time = 300.23s (> 300.20s cached), yet only 80ms away vs 180ms mono remaining.
    check(ipc::mk_timer_arm(t2, 300 * kHz + (kHz * 230 / 1000)) == 0, "arm timer after partial suspend");
    usleep(85000);
    g_test_abs_time.store(300 * kHz + (kHz * 235 / 1000), std::memory_order_release);
    fired = false;
    for (int w = 0; w < 40; ++w) {
      uint32_t sz = 0;
      if (ipc::peek(t2, &sz) && sz > 0) { fired = true; break; }
      usleep(2000);
    }
    uint64_t elapsed_ms = mono_ms() - t_arm;
    check(fired && elapsed_ms < 160, "partial-suspend skew wakes on CLOCK_MONOTONIC bound");
    ipc::mk_timer_destroy(t1);
    ipc::mk_timer_destroy(t2);
  }

  // Overflow the timer list. The tail must still fire while it doesn't fit, then
  // survive a rebuild, including when it is unarmed during that scan.
  {
    uint32_t timers[258];
    for (auto& t : timers) t = ipc::mk_timer_create();
    auto fires = [](uint32_t t) {
      if (ipc::mk_timer_arm(t, g_test_abs_time.load())) return false;
      uint8_t buf[128];
      trap::Ctx ctx{};
      ipc::MsgArgs m{};
      m.options = 2 | 0x100;  // MACH_RCV_MSG | MACH_RCV_TIMEOUT
      m.buf = reinterpret_cast<uint64_t>(buf);
      m.rcv_size = sizeof buf;
      m.rcv_name = t;
      m.timeout_ms = 1000;
      return ipc::mach_msg(ctx, m) == ipc::MACH_MSG_SUCCESS && !ipc::peek(t, nullptr);
    };
    check(fires(timers[257]) && fires(timers[256]), "timer ports past the list still fire");
    ipc::mk_timer_destroy(timers[0]);
    ipc::mk_timer_destroy(timers[1]);
    check(fires(timers[2]) && fires(timers[257]), "unarmed timer survives timer list rebuild");
    for (int i = 2; i < 257; ++i) ipc::mk_timer_destroy(timers[i]);
    uint32_t added = ipc::mk_timer_create();
    check(fires(added) && fires(timers[257]), "new and surviving timers fire after churn");
    ipc::mk_timer_destroy(added);
    ipc::mk_timer_destroy(timers[257]);
  }

  // Destination send-right accounting (p.srights) across mach_msg, kernel_send,
  // MACH_RCV_TOO_LARGE, copyin_msg failure, kill_port, and synthetic kernel messages.
  {
    auto recv_status = [](uint32_t p, int32_t out[10]) -> bool {
      uint32_t cnt = 10;
      memset(out, 0, 10 * sizeof(int32_t));
      return ipc::port_get_attributes(p, 2 /*MACH_PORT_RECEIVE_STATUS*/,
                                      reinterpret_cast<uint64_t>(out),
                                      reinterpret_cast<uint64_t>(&cnt)) == 0 &&
             cnt == 10;
    };
    auto send_msg = [](uint32_t dest, uint32_t remote_disp, uint32_t msgid, uint32_t local = 0,
                       uint32_t local_disp = 0, uint32_t body_bytes = 0) -> uint64_t {
      uint8_t buf[128] = {};
      uint32_t bits = remote_disp | (local_disp << 8);
      uint32_t sz = 24 + body_bytes;
      memcpy(buf, &bits, 4);
      memcpy(buf + 4, &sz, 4);
      memcpy(buf + 8, &dest, 4);
      memcpy(buf + 12, &local, 4);
      memcpy(buf + 20, &msgid, 4);
      memset(buf + 24, static_cast<int>(body_bytes), body_bytes);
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
    };
    auto recv_nonblock = [](uint32_t p, uint32_t cap, uint32_t* out_id = nullptr,
                            uint32_t* out_val = nullptr, uint8_t* raw_out = nullptr) -> uint64_t {
      uint8_t buf[256] = {};
      trap::Ctx ctx{};
      ipc::MsgArgs b{};
      b.options = 2 | 0x100;  // MACH_RCV_MSG | MACH_RCV_TIMEOUT
      b.buf = reinterpret_cast<uint64_t>(buf);
      b.rcv_size = cap;
      b.rcv_name = p;
      b.timeout_ms = 0;
      uint64_t r = ipc::mach_msg(ctx, b);
      if (r == ipc::MACH_MSG_SUCCESS) {
        uint32_t id = 0, sz = 0;
        memcpy(&sz, buf + 4, 4);
        memcpy(&id, buf + 20, 4);
        if (out_id) *out_id = id;
        if (out_val) {
          *out_val = 0;
          if (sz >= 36) memcpy(out_val, buf + 32, 4);
        }
        if (raw_out) memcpy(raw_out, buf, cap < sizeof buf ? cap : sizeof buf);
      }
      return r;
    };

    // Mix inline and separately allocated bodies in a queue. Neither may refer back
    // to the sender's buffer, or get freed twice on normal receive or port death.
    {
      uint32_t p = ipc::port_allocate(1);
      for (uint32_t len : {12u, 24u, 28u})
        check(send_msg(p, 20, len, 0, 0, len) == 0, "queue patterned body");
      for (uint32_t len : {12u, 24u, 28u}) {
        uint8_t raw[128], expected[28];
        memset(expected, static_cast<int>(len), len);
        uint32_t size = 0;
        check(ipc::receive_into(p, 2, reinterpret_cast<uint64_t>(raw), sizeof raw, &size) == 0 &&
                  size == 24 + len && !memcmp(raw + 24, expected, len),
              "queued body survives sender buffer reuse");
      }
      check(send_msg(p, 20, 1, 0, 0, 24) == 0 && send_msg(p, 20, 2, 0, 0, 28) == 0 &&
                ipc::port_destruct(p, 0, 0) == 0, "release unread bodies on port death");
    }

    // 1. COPY_SEND, MAKE_SEND, and MOVE_SEND all release their destination send right on receive,
    //    so mps_srights returns to 0 and NO_SENDERS armed afterwards fires immediately.
    {
      uint32_t p = ipc::port_allocate(1), np = ipc::port_allocate(1), prev = 0;
      int32_t st[10];
      check(recv_status(p, st) && st[6] == 0, "fresh receive port starts with mps_srights == 0");
      check(ipc::port_insert_right(p, p, 20 /*MAKE_SEND*/) == 0, "insert initial send right");
      check(send_msg(p, 19 /*COPY_SEND*/, 0x101) == 0 && send_msg(p, 19, 0x102) == 0,
            "send COPY_SEND messages");
      check(send_msg(p, 20 /*MAKE_SEND*/, 0x103) == 0 && send_msg(p, 20, 0x104) == 0,
            "send MAKE_SEND messages");
      uint32_t got_id = 0, got_val = 0;
      for (uint32_t want : {0x101u, 0x102u, 0x103u, 0x104u}) {
        check(recv_nonblock(p, 128, &got_id) == 0 && got_id == want,
              "receive COPY_SEND/MAKE_SEND message");
      }
      check(recv_status(p, st) && st[6] == 1 && st[2] == 3,
            "inserted send right still present after receiving COPY_SEND/MAKE_SEND");
      check(send_msg(p, 17 /*MOVE_SEND*/, 0x105) == 0, "send MOVE_SEND message");
      uint32_t send_refs = 99;
      check(ipc::port_get_refs(ipc::current_task(), p, 0, &send_refs) == 0 && send_refs == 0,
            "MOVE_SEND consumed task send uref");
      check(recv_status(p, st) && st[6] == 1,
            "queued MOVE_SEND message keeps mps_srights == 1 while unread");
      check(recv_nonblock(p, 128, &got_id) == 0 && got_id == 0x105u, "receive MOVE_SEND message");
      check(recv_status(p, st) && st[6] == 0,
            "mps_srights drops to 0 once COPY_SEND/MAKE_SEND/MOVE_SEND messages are received");
      check(ipc::port_request_notification(p, 70 /*NO_SENDERS*/, 0, np, 21 /*MAKE_SEND_ONCE*/,
                                           &prev) == 0 &&
                prev == 0,
            "arm NO_SENDERS after receive");
      check(recv_nonblock(np, 128, &got_id, &got_val) == 0 && got_id == 70 && got_val == 3,
            "NO_SENDERS fires immediately with mscount after receive");
      ipc::port_destruct(p, 0, 0);
      ipc::port_destruct(np, 0, 0);
    }

    // 2. NO_SENDERS armed before send waits until queued R_SEND messages are received,
    //    and receive_into reports out_more == true when self-notifying NO_SENDERS is enqueued.
    {
      uint32_t p = ipc::port_allocate(1), np = ipc::port_allocate(1), prev = 0;
      int32_t st[10];
      uint32_t got_id = 0, got_val = 0;
      check(ipc::port_insert_right(p, p, 20 /*MAKE_SEND*/) == 0, "insert send right");
      check(ipc::port_request_notification(p, 70, 0, np, 21, &prev) == 0 && prev == 0,
            "arm NO_SENDERS before send");
      check(send_msg(p, 19 /*COPY_SEND*/, 0x201) == 0, "send COPY_SEND while armed");
      check(ipc::port_deallocate(p) == 0, "deallocate client send right while message is queued");
      check(recv_status(p, st) && st[6] == 1 && st[8] == 1,
            "queued COPY_SEND keeps mps_srights == 1 and NO_SENDERS armed");
      check(recv_nonblock(np, 128) == ipc::MACH_RCV_TIMED_OUT,
            "NO_SENDERS does not fire while COPY_SEND message is unread");
      check(recv_nonblock(p, 128, &got_id) == 0 && got_id == 0x201u, "receive queued COPY_SEND");
      check(recv_status(p, st) && st[6] == 0 && st[8] == 0,
            "mps_srights drops to 0 and disarms NO_SENDERS on receive");
      check(recv_nonblock(np, 128, &got_id, &got_val) == 0 && got_id == 70 && got_val == 1,
            "NO_SENDERS fires once last queued R_SEND message is received");
      ipc::port_destruct(p, 0, 0);
      ipc::port_destruct(np, 0, 0);

      // MAKE_SEND with NO_SENDERS armed at sync = 1.
      p = ipc::port_allocate(1);
      np = ipc::port_allocate(1);
      check(ipc::port_request_notification(p, 70, 1, np, 21, &prev) == 0,
            "arm NO_SENDERS with sync=1");
      check(recv_nonblock(np, 128) == ipc::MACH_RCV_TIMED_OUT, "sync=1 waits for MAKE_SEND");
      check(send_msg(p, 20 /*MAKE_SEND*/, 0x202) == 0, "send MAKE_SEND");
      check(recv_nonblock(np, 128) == ipc::MACH_RCV_TIMED_OUT,
            "NO_SENDERS waits while MAKE_SEND message is unread");
      check(recv_nonblock(p, 128, &got_id) == 0 && got_id == 0x202u, "receive MAKE_SEND");
      check(recv_nonblock(np, 128, &got_id, &got_val) == 0 && got_id == 70 && got_val == 1,
            "NO_SENDERS fires with mscount=1 after MAKE_SEND receive");
      ipc::port_destruct(p, 0, 0);
      ipc::port_destruct(np, 0, 0);

      // Self-notifying port received via receive_into reports out_more == true for NO_SENDERS.
      p = ipc::port_allocate(1);
      check(ipc::port_insert_right(p, p, 20) == 0, "insert send right for self-notify");
      check(ipc::port_request_notification(p, 70, 0, p, 21, &prev) == 0,
            "arm self-notifying NO_SENDERS");
      check(send_msg(p, 17 /*MOVE_SEND*/, 0x203) == 0, "send MOVE_SEND to self-notifying port");
      uint8_t rbuf[128] = {};
      uint32_t osz = 0;
      bool omore = false;
      check(ipc::receive_into(p, 2, reinterpret_cast<uint64_t>(rbuf), sizeof rbuf, &osz, nullptr,
                              &omore) == 0 &&
                omore,
            "receive_into reports out_more == true when receive triggers self NO_SENDERS");
      check(ipc::receive_into(p, 2, reinterpret_cast<uint64_t>(rbuf), sizeof rbuf, &osz, nullptr,
                              &omore) == 0 &&
                !omore,
            "second receive_into drains self NO_SENDERS");
      memcpy(&got_id, rbuf + 20, 4);
      check(got_id == 70, "drained message is MACH_NOTIFY_NO_SENDERS");
      ipc::port_destruct(p, 0, 0);
    }

    // 3. MACH_RCV_TOO_LARGE discard (without MACH_RCV_LARGE) drops R_SEND and triggers
    //    NO_SENDERS, while quietly consuming R_SEND_ONCE without a spurious SEND_ONCE notify.
    {
      uint32_t p = ipc::port_allocate(1), np = ipc::port_allocate(1), prev = 0;
      int32_t st[10];
      uint32_t got_id = 0, got_val = 0;
      check(ipc::port_insert_right(p, p, 20) == 0, "insert send right for TOO_LARGE");
      check(ipc::port_request_notification(p, 70, 0, np, 21, &prev) == 0, "arm NO_SENDERS");
      check(send_msg(p, 17 /*MOVE_SEND*/, 0x301, 0, 0, 40) == 0, "send 64B MOVE_SEND");
      check(recv_nonblock(p, 24) == ipc::MACH_RCV_TOO_LARGE, "discard on TOO_LARGE");
      check(recv_status(p, st) && st[6] == 0, "TOO_LARGE discard drops mps_srights to 0");
      check(recv_nonblock(np, 128, &got_id, &got_val) == 0 && got_id == 70 && got_val == 1,
            "TOO_LARGE discard triggers NO_SENDERS");

      check(send_msg(p, 21 /*MAKE_SEND_ONCE*/, 0x302, 0, 0, 40) == 0, "send 64B MAKE_SEND_ONCE");
      check(recv_nonblock(p, 24) == ipc::MACH_RCV_TOO_LARGE, "discard SEND_ONCE on TOO_LARGE");
      check(recv_nonblock(p, 128) == ipc::MACH_RCV_TIMED_OUT,
            "TOO_LARGE discard of SEND_ONCE does not emit spurious MACH_NOTIFY_SEND_ONCE");
      ipc::port_destruct(p, 0, 0);
      ipc::port_destruct(np, 0, 0);
    }

    // 4. copyin_msg body failure releases destination R_SEND and R_SEND_ONCE in mach_msg and kernel_send.
    {
      auto send_bad_body = [](uint32_t dest, uint32_t remote_disp, uint32_t msgid) -> uint64_t {
        uint8_t buf[24 + 4 + 12] = {};
        uint32_t bits = 0x80000000u | remote_disp;
        uint32_t sz = sizeof buf, count = 1, bad_name = 0xdead03u;
        memcpy(buf, &bits, 4);
        memcpy(buf + 4, &sz, 4);
        memcpy(buf + 8, &dest, 4);
        memcpy(buf + 20, &msgid, 4);
        memcpy(buf + 24, &count, 4);
        memcpy(buf + 28, &bad_name, 4);
        buf[28 + 10] = 19;  // COPY_SEND
        buf[28 + 11] = 0;   // MACH_MSG_PORT_DESCRIPTOR
        trap::Ctx ctx{};
        ipc::MsgArgs a{};
        a.options = 1;  // MACH_SEND_MSG
        a.bits = bits;
        a.send_size = sz;
        a.remote = dest;
        a.id = msgid;
        a.buf = reinterpret_cast<uint64_t>(buf);
        return ipc::mach_msg(ctx, a);
      };
      uint32_t p = ipc::port_allocate(1), np = ipc::port_allocate(1), prev = 0;
      int32_t st[10];
      uint32_t got_id = 0, got_val = 0;
      check(ipc::port_insert_right(p, p, 20) == 0, "insert send right for copyin_msg fail");
      check(ipc::port_request_notification(p, 70, 0, np, 21, &prev) == 0, "arm NO_SENDERS");
      // Invalid port descriptor in the message body fails copyin_msg after header copyin,
      // matching XNU ipc_kmsg_clean_partial -> ipc_object_destroy_dest.
      check(send_bad_body(p, 19 /*COPY_SEND*/, 0x401) == ipc::MACH_SEND_INVALID_RIGHT,
            "mach_msg COPY_SEND with invalid body port fails");
      check(recv_status(p, st) && st[6] == 1 && recv_nonblock(np, 128) == ipc::MACH_RCV_TIMED_OUT,
            "failed COPY_SEND leaves only the task send right");
      check(send_bad_body(p, 17 /*MOVE_SEND*/, 0x402) == ipc::MACH_SEND_INVALID_RIGHT,
            "mach_msg MOVE_SEND with invalid body port fails");
      check(recv_status(p, st) && st[6] == 0, "failed MOVE_SEND releases destination send right");
      check(recv_nonblock(np, 128, &got_id, &got_val) == 0 && got_id == 70 && got_val == 1,
            "failed MOVE_SEND triggers NO_SENDERS");
      check(send_bad_body(p, 21 /*MAKE_SEND_ONCE*/, 0x403) == ipc::MACH_SEND_INVALID_RIGHT,
            "mach_msg MAKE_SEND_ONCE with invalid body port fails");
      check(recv_nonblock(p, 128, &got_id) == 0 && got_id == 71 /*MACH_NOTIFY_SEND_ONCE*/,
            "failed MAKE_SEND_ONCE delivers MACH_NOTIFY_SEND_ONCE");

      // kernel_send with MAKE_SEND: both normal receive and copyin_msg failure release srights.
      check(ipc::port_request_notification(p, 70, 2, np, 21, &prev) == 0,
            "arm NO_SENDERS for kernel_send");
      uint32_t kmsg[6] = {20 /*MAKE_SEND*/, 24, p, 0, 0, 0x404};
      check(ipc::kernel_send(p, 20, reinterpret_cast<const uint8_t*>(kmsg), sizeof kmsg) == 0,
            "kernel_send MAKE_SEND succeeds");
      check(recv_status(p, st) && st[6] == 1 && recv_nonblock(np, 128) == ipc::MACH_RCV_TIMED_OUT,
            "unread kernel_send holds destination send right");
      check(recv_nonblock(p, 128, &got_id) == 0 && got_id == 0x404u, "receive kernel_send message");
      check(recv_status(p, st) && st[6] == 0, "kernel_send receive drops mps_srights to 0");
      check(recv_nonblock(np, 128, &got_id, &got_val) == 0 && got_id == 70 && got_val == 2,
            "kernel_send receive triggers NO_SENDERS");

      check(ipc::port_request_notification(p, 70, 3, np, 21, &prev) == 0,
            "arm NO_SENDERS for failing kernel_send");
      uint32_t bad_kmsg[7] = {0x80000000u | 20, 28, p, 0, 0, 0x405, 2000 /*more than the message holds*/};
      check(ipc::kernel_send(p, 20, reinterpret_cast<const uint8_t*>(bad_kmsg), sizeof bad_kmsg) ==
                ipc::MACH_SEND_MSG_TOO_SMALL,
            "kernel_send with excessive descriptor count fails");
      check(recv_status(p, st) && st[6] == 0, "failed kernel_send releases destination send right");
      check(recv_nonblock(np, 128, &got_id, &got_val) == 0 && got_id == 70 && got_val == 3,
            "failed kernel_send triggers NO_SENDERS");
      ipc::port_destruct(p, 0, 0);
      ipc::port_destruct(np, 0, 0);
    }

    // 5. kill_port with unread R_SEND messages does not fire spurious NO_SENDERS or double-free;
    //    an armed external NO_SENDERS port gets MACH_NOTIFY_SEND_ONCE instead.
    {
      uint32_t p = ipc::port_allocate(1), np = ipc::port_allocate(1), prev = 0;
      uint32_t got_id = 0;
      check(ipc::port_request_notification(p, 70, 1, np, 21, &prev) == 0,
            "arm external NO_SENDERS before kill_port");
      check(send_msg(p, 20, 0x501) == 0 && send_msg(p, 20, 0x502) == 0 &&
                send_msg(p, 20, 0x503) == 0,
            "queue unread MAKE_SEND messages");
      check(ipc::port_destruct(p, 0, 0) == 0, "destroy port with unread R_SEND messages");
      check(recv_nonblock(np, 128, &got_id) == 0 && got_id == 71 /*MACH_NOTIFY_SEND_ONCE*/,
            "kill_port sends MACH_NOTIFY_SEND_ONCE instead of spurious NO_SENDERS");
      check(recv_nonblock(np, 128) == ipc::MACH_RCV_TIMED_OUT,
            "no extra notification after kill_port");
      ipc::port_destruct(np, 0, 0);

      // Self-notifying dying port with unread R_SEND messages tears down cleanly.
      uint32_t sp = ipc::port_allocate(1), sptype = 0;
      check(ipc::port_request_notification(sp, 70, 1, sp, 21, &prev) == 0,
            "arm self NO_SENDERS before kill_port");
      check(send_msg(sp, 20, 0x504) == 0 && send_msg(sp, 20, 0x505) == 0,
            "queue unread MAKE_SEND on self-notifying port");
      check(ipc::port_destruct(sp, 0, 0) == 0 && ipc::port_type(sp, &sptype) == 15,
            "destroy self-notifying port with unread R_SEND messages");
    }

    // 6. Synthetic R_SEND messages (mk_timer and io_interest_notify) do not underflow p.srights.
    {
      constexpr uint64_t kHz = 24000000ull;
      uint32_t t = ipc::mk_timer_create(), np = ipc::port_allocate(1), prev = 0;
      int32_t st[10];
      uint32_t got_id = 0, got_val = 0;
      check(ipc::port_insert_right(t, t, 20 /*MAKE_SEND*/) == 0, "insert send right on mk_timer");
      check(ipc::port_request_notification(t, 70, 0, np, 21, &prev) == 0,
            "arm NO_SENDERS on mk_timer");
      for (int i = 0; i < 2; ++i) {
        uint64_t now = (400 + static_cast<uint64_t>(i)) * kHz;
        g_test_abs_time.store(now, std::memory_order_release);
        check(ipc::mk_timer_arm(t, now) == 0, "arm immediate mk_timer");
        bool fired = false;
        for (int w = 0; w < 100; ++w) {
          uint32_t sz = 0;
          if (ipc::peek(t, &sz) && sz > 0) { fired = true; break; }
          usleep(2000);
        }
        uint8_t raw[128], zero[24] = {};
        uint32_t size = 0;
        check(fired && ipc::receive_into(t, 2, reinterpret_cast<uint64_t>(raw), sizeof raw, &size) == 0 &&
                  size == 48 && !memcmp(raw + 24, zero, sizeof zero), "receive zero-filled mk_timer expiry");
      }
      check(recv_status(t, st) && st[6] == 1 && recv_nonblock(np, 128) == ipc::MACH_RCV_TIMED_OUT,
            "mk_timer expiries do not decrement p.srights");
      check(ipc::port_deallocate(t) == 0, "deallocate mk_timer send right");
      check(recv_status(t, st) && st[6] == 0, "mk_timer mps_srights drops to 0 on deallocate");
      check(recv_nonblock(np, 128, &got_id, &got_val) == 0 && got_id == 70 && got_val == 1,
            "mk_timer fires NO_SENDERS only when real send right drops");
      ipc::mk_timer_destroy(t);
      ipc::port_destruct(np, 0, 0);

      // io_interest_notify pending replacement, active delivery, and drop_io_callbacks cleanup.
      uint32_t wake = ipc::port_allocate(1), reply = ipc::port_allocate(1);
      np = ipc::port_allocate(1);
      uint64_t key = ipc::io_interest_create(wake, 42);
      check(key != 0, "create io_interest registration");
      check(ipc::port_request_notification(wake, 70, 0, np, 21, &prev) == 0,
            "arm NO_SENDERS on io_interest wake port");
      uint8_t body[16] = {1, 2, 3, 4};
      check(ipc::io_interest_notify(key, 53, body, sizeof body), "queue first pending io_interest");
      check(ipc::io_interest_notify(key, 53, body, sizeof body),
            "replace pending io_interest (destroys prior synthetic R_SEND)");
      check(recv_status(wake, st) && st[6] == 1 &&
                recv_nonblock(np, 128) == ipc::MACH_RCV_TIMED_OUT,
            "replacing pending io_interest does not decrement wake srights");

      // Deliver registration reply to activate the notifier and transfer its send right.
      uint8_t reg[24 + 4 + 12] = {};
      uint32_t rbits = 0x80000000u, rsz = sizeof reg, rid = 0x601, rndesc = 1;
      memcpy(reg, &rbits, 4);
      memcpy(reg + 4, &rsz, 4);
      memcpy(reg + 20, &rid, 4);
      memcpy(reg + 24, &rndesc, 4);
      reg[28 + 10] = 17;  // MOVE_SEND placeholder replaced by reply_notifier
      reg[28 + 11] = 0;   // MACH_MSG_PORT_DESCRIPTOR
      check(ipc::kernel_send(reply, 21 /*MAKE_SEND_ONCE*/, reg, sizeof reg, key) == 0,
            "send io_interest registration reply");
      uint8_t raw[256] = {};
      check(recv_nonblock(reply, 128, &got_id, nullptr, raw) == 0 && got_id == 0x601u,
            "receive registration reply");
      uint32_t notifier_name = 0;
      memcpy(&notifier_name, raw + 28, 4);
      check(notifier_name != 0, "registration reply delivered notifier send right");

      // Receive the activated pending callback and one live callback.
      for (int i = 0; i < 2; ++i) {
        if (i == 1) check(ipc::io_interest_notify(key, 53, body, sizeof body), "send live io_interest");
        check(recv_nonblock(wake, 256, &got_id, nullptr, raw) == 0 && got_id == 53,
              "receive io_interest callback");
        uint32_t cb_notifier = 0, cb_service = 0;
        memcpy(&cb_notifier, raw + 8, 4);
        memcpy(&cb_service, raw + 28, 4);
        if (cb_notifier) ipc::port_deallocate(cb_notifier);
        if (cb_service) ipc::port_deallocate(cb_service);
      }
      check(recv_status(wake, st) && st[6] == 1 &&
                recv_nonblock(np, 128) == ipc::MACH_RCV_TIMED_OUT,
            "delivering io_interest callbacks does not decrement wake srights");

      // Queue one unread callback and release the registration; drop_io_callbacks + drop_send(wake).
      check(ipc::io_interest_notify(key, 53, body, sizeof body), "queue unread io_interest callback");
      check(ipc::port_deallocate(notifier_name) == 0, "release io_interest notifier right");
      check(recv_status(wake, st) && st[6] == 0,
            "releasing io_interest drops wake mps_srights to 0");
      check(recv_nonblock(np, 128, &got_id, &got_val) == 0 && got_id == 70 && got_val == 0,
            "releasing io_interest triggers NO_SENDERS on wake port");
      ipc::port_destruct(wake, 0, 0);
      ipc::port_destruct(reply, 0, 0);
      ipc::port_destruct(np, 0, 0);
    }
  }

  // mach_port_allocate and mach_port_extract_right on another task's task port, as Firefox's
  // IPC broker does to its content processes (ipc_channel_posix.cc TransferMachPorts).
  {
    const int me = ipc::current_task();
    const int32_t cpid = 501;
    uint32_t tsz = 0, me_inuse = 0, ch_inuse = 0, inuse = 0, refs = 0, n = 0, out = 0, disp = 0;
    uint64_t data = 0;
    int child = ipc::task_create_for_spawn(cpid, me);
    check(child >= 0 && child != me, "xtask: create a child task");
    uint32_t tp = ipc::task_port_name(child, cpid);
    check(tp && ipc::kobject_of(tp, &data) == mig::Kobj::kTask && data == static_cast<uint64_t>(child),
          "xtask: the child's task port is named here");
    check(ipc::port_space_basic_info(me, tsz, me_inuse) && ipc::port_space_basic_info(child, tsz, ch_inuse),
          "xtask: space baselines");

    // Allocation lands in the space of the task named.
    check(ipc::port_allocate_task(tp, 1, &n) == 0 && n, "xtask: allocate a receive right in the child");
    check(ipc::port_get_refs(child, n, 1, &refs) == 0 && refs == 1, "xtask: the child holds the receive right");
    check(ipc::port_space_basic_info(me, tsz, inuse) && inuse == me_inuse,
          "xtask: nothing was allocated in the caller's space");
    uint32_t own = 0;
    check(ipc::port_allocate_task(ipc::kTaskName, 1, &own) == 0 && own &&
              ipc::port_get_refs(me, own, 1, &refs) == 0 && refs == 1 && ipc::port_destroy(me, own) == 0,
          "xtask: mach_task_self allocates in the caller's own space");
    uint32_t ps = 0, dn = 0, bad = 0;
    check(ipc::port_allocate_task(tp, 3, &ps) == 0 && ipc::port_get_refs(child, ps, 3, &refs) == 0 && refs == 1,
          "xtask: a port set in the child");
    check(ipc::port_allocate_task(tp, 4, &dn) == 0 && ipc::port_get_refs(child, dn, 4, &refs) == 0 && refs == 1,
          "xtask: a dead name in the child");
    check(ipc::port_allocate_task(tp, 2, &bad) == 4, "xtask: no other right is allocated (KERN_INVALID_ARGUMENT)");

    // Extraction takes the right out of the child's space with the disposition given.
    check(ipc::port_extract_right(child, cpid, n, 20 /*MAKE_SEND*/, &out, &disp) == 0 && disp == 17 &&
              ipc::port_get_refs(me, out, 0, &refs) == 0 && refs == 1 &&
              ipc::port_get_refs(child, n, 1, &refs) == 0 && refs == 1,
          "xtask: MAKE_SEND brings a send right here and leaves the child its receive right");
    uint32_t send_here = out;
    check(ipc::port_extract_right(child, cpid, n, 19 /*COPY_SEND*/, &out, &disp) == 17,
          "xtask: COPY_SEND of a name with no send right is KERN_INVALID_RIGHT");
    check(ipc::port_extract_right(child, cpid, 0xFFFF03, 19, &out, &disp) == 15,
          "xtask: a name the child does not have is KERN_INVALID_NAME");
    check(ipc::port_extract_right(child, cpid + 7, n, 16, &out, &disp) == 16 &&
              ipc::port_get_refs(child, n, 1, &refs) == 0 && refs == 1,
          "xtask: another pid for the slot is KERN_INVALID_TASK and takes nothing");
    check(ipc::port_extract_right(child, cpid, n, 16 /*MOVE_RECEIVE*/, &out, &disp) == 0 && disp == 16 &&
              out == send_here && ipc::port_get_refs(me, out, 1, &refs) == 0 && refs == 1 &&
              ipc::port_get_refs(child, n, 1, &refs) == 15,
          "xtask: MOVE_RECEIVE moves the receive right here and out of the child");
    check(ipc::port_destroy(me, out) == 0, "xtask: drop the moved port");
    uint32_t so_src = 0;
    check(ipc::port_allocate_task(tp, 1, &so_src) == 0 &&
              ipc::port_extract_right(child, cpid, so_src, 21 /*MAKE_SEND_ONCE*/, &out, &disp) == 0 &&
              disp == 18 && ipc::port_get_refs(me, out, 2, &refs) == 0 && refs == 1,
          "xtask: MAKE_SEND_ONCE brings a send-once right here");
    check(ipc::port_destroy(me, out) == 0 && ipc::port_destroy(child, so_src, cpid) == 0,
          "xtask: drop the send-once right and its port");

    // Another thread of this process keeps its own task while cross-task calls run.
    {
      XtaskRace race;
      race.me = me;
      race.child = child;
      race.child_pid = cpid;
      race.child_port = tp;
      race.rounds = 20000;
      pthread_t a, b;
      pthread_create(&a, nullptr, xtask_cross, &race);
      pthread_create(&b, nullptr, xtask_self, &race);
      race.go.store(true, std::memory_order_release);
      pthread_join(a, nullptr);
      pthread_join(b, nullptr);
      check(race.cross_failures.load() == 0, "xtask race: every cross-task allocate and extract succeeds");
      check(race.self_failures.load() == 0,
            "xtask race: the other thread's task and allocations stay its own");
      check(ipc::port_space_basic_info(me, tsz, inuse) && inuse == me_inuse,
            "xtask race: the caller's space is back where it was");
    }

    // The child ends and another task takes its slot: the old task port acts on neither.
    ipc::task_destroy(child, cpid);
    check(ipc::port_allocate_task(tp, 1, &n) == ipc::MACH_SEND_INVALID_DEST,
          "xtask: the ended child's task port (a dead name) is MACH_SEND_INVALID_DEST");
    const int32_t npid = 502;
    int next = ipc::task_create_for_spawn(npid, me);
    check(next == child, "xtask: a new task reuses the slot");
    uint32_t next_inuse = 0;
    check(ipc::port_space_basic_info(next, tsz, next_inuse), "xtask: new task's space baseline");
    check(ipc::port_allocate_task(tp, 1, &n) == ipc::MACH_SEND_INVALID_DEST &&
              ipc::port_space_basic_info(next, tsz, inuse) &&
              inuse == next_inuse,
          "xtask: the old task port allocates nothing in the slot's new task");
    uint32_t ntp = ipc::task_port_name(next, npid), nr = 0;
    check(ntp && ntp != tp && ipc::port_allocate_task(ntp, 1, &nr) == 0 &&
              ipc::port_get_refs(next, nr, 1, &refs) == 0 && refs == 1,
          "xtask: the new task's own task port allocates in it");
    check(ipc::port_extract_right(next, cpid, nr, 16, &out, &disp) == 16 &&
              ipc::port_get_refs(next, nr, 1, &refs) == 0 && refs == 1,
          "xtask: extraction with the ended child's pid takes nothing from the slot's new task");
    ipc::task_destroy(next, npid);
    ipc::port_deallocate(ntp);
    ipc::port_deallocate(tp);
  }


  // A receive right that leaves its space and comes back (sent in a message to this task while
  // the task keeps a send right, so it returns under the same name) keeps its kevent watch:
  // a message after the round trip still reaches the ready hook.
  {
    static std::atomic<uint64_t> seen{0};
    ipc::set_ready_batch_hook([](const uint64_t* cookies, int count) {
      for (int i = 0; i < count; ++i)
        if (cookies[i] == 0xb0b0ULL) seen.store(cookies[i], std::memory_order_release);
    });
    uint32_t q = ipc::port_allocate(1), carrier = ipc::port_allocate(1), type = 0;
    check(ipc::port_insert_right(q, q, 20 /*MAKE_SEND*/) == 0, "hook trip: a port with a send right kept");
    ipc::set_ready_hook(q, [](uint64_t) {}, 0xb0b0ULL);
    check(send_right(carrier, q, 16 /*MOVE_RECEIVE*/) && ipc::port_type(q, &type) == 0 &&
              type == ipc::TYPE_SEND,
          "hook trip: the receive right leaves in a message");
    uint8_t rcv[128] = {};
    uint32_t osz = 0, back = 0;
    check(ipc::receive_into(carrier, 2, reinterpret_cast<uint64_t>(rcv), sizeof rcv, &osz) == 0 &&
              (memcpy(&back, rcv + 28, 4), back == q) && ipc::port_type(q, &type) == 0 &&
              type == (ipc::TYPE_SEND | ipc::TYPE_RECEIVE),
          "hook trip: it comes back under the same name");
    seen.store(0, std::memory_order_release);
    check(send_empty(q, 0x7373), "hook trip: a message after the round trip");
    for (int w = 0; w < 100 && seen.load(std::memory_order_acquire) == 0; ++w) usleep(2000);
    check(seen.load(std::memory_order_acquire) == 0xb0b0ULL, "hook trip: the ready hook still hears of it");
    check(ipc::receive_into(q, 2, reinterpret_cast<uint64_t>(rcv), sizeof rcv, &osz) == 0,
          "hook trip: and the message is received");
    ipc::clear_ready_hook(q, 0xb0b0ULL);
    ipc::port_destroy(ipc::current_task(), q);
    ipc::port_destroy(ipc::current_task(), carrier);
  }

  // A receive right that leaves with no send right to keep its name comes back under another:
  // the hook of the knote that watched the old name goes, and is not woken for the port.
  {
    static std::atomic<uint64_t> seen{0};
    ipc::set_ready_batch_hook([](const uint64_t* cookies, int count) {
      for (int i = 0; i < count; ++i)
        if (cookies[i] == 0xc0c0ULL) seen.store(cookies[i], std::memory_order_release);
    });
    uint32_t q = ipc::port_allocate(1), carrier = ipc::port_allocate(1), type = 0;
    ipc::set_ready_hook(q, [](uint64_t) {}, 0xc0c0ULL);
    check(send_right(carrier, q, 16 /*MOVE_RECEIVE*/) && ipc::port_type(q, &type) == 15,
          "hook rename: the receive right leaves, and its name with it");
    uint8_t rcv[128] = {};
    uint32_t osz = 0, back = 0;
    check(ipc::receive_into(carrier, 2, reinterpret_cast<uint64_t>(rcv), sizeof rcv, &osz) == 0 &&
              (memcpy(&back, rcv + 28, 4), back != 0 && back != q) && ipc::port_type(back, &type) == 0 &&
              type == ipc::TYPE_RECEIVE,
          "hook rename: it comes back under another name");
    seen.store(0, std::memory_order_release);
    check(send_empty(back, 0x7575), "hook rename: a message to it");
    usleep(100000);
    check(seen.load(std::memory_order_acquire) == 0, "hook rename: the old name's hook is not woken");
    check(ipc::receive_into(back, 2, reinterpret_cast<uint64_t>(rcv), sizeof rcv, &osz) == 0,
          "hook rename: the message is received by the new name");
    ipc::port_destroy(ipc::current_task(), back);
    ipc::port_destroy(ipc::current_task(), carrier);
  }

  // A receiver blocked on a receive right or a port set of this task that is destroyed under
  // it gets MACH_RCV_PORT_CHANGED, as XNU's does.
  {
    struct Blocked {
      uint32_t name;
      std::atomic<uint64_t> r{~0ull};
    };
    auto block = [](void* arg) -> void* {
      Blocked& b = *static_cast<Blocked*>(arg);
      uint8_t rcv[128] = {};
      trap::Ctx ctx{};
      ipc::MsgArgs a{};
      a.options = 2;  // MACH_RCV_MSG, no timeout
      a.buf = reinterpret_cast<uint64_t>(rcv);
      a.rcv_size = sizeof rcv;
      a.rcv_name = b.name;
      b.r.store(ipc::mach_msg(ctx, a), std::memory_order_release);
      return nullptr;
    };
    auto wait_result = [](Blocked& b) {
      for (int i = 0; i < 400 && b.r.load(std::memory_order_acquire) == ~0ull; ++i) usleep(5000);
      return b.r.load(std::memory_order_acquire);
    };
    const int me = ipc::current_task();
    Blocked b1;
    b1.name = ipc::port_allocate(1);
    check(ipc::port_insert_right(b1.name, b1.name, 20 /*MAKE_SEND*/) == 0, "rcv changed: a port with a send right");
    pthread_t t1;
    pthread_create(&t1, nullptr, block, &b1);
    for (int i = 0; i < 400 && ipc::port_receive_waiters(me, b1.name) <= 0; ++i) usleep(5000);
    check(ipc::port_mod_refs(b1.name, 1 /*RECEIVE*/, -1) == 0 && wait_result(b1) == ipc::MACH_RCV_PORT_CHANGED,
          "rcv changed: destroying the receive right under a blocked receiver");
    pthread_join(t1, nullptr);
    ipc::port_deallocate(b1.name);

    Blocked b2;
    b2.name = ipc::port_allocate(3);
    pthread_t t2;
    pthread_create(&t2, nullptr, block, &b2);
    bool set_waiting = false;
    for (int i = 0; i < 400 && !set_waiting; ++i) {
      set_waiting = ipc::port_receive_waiters(me, b2.name) > 0;
      if (!set_waiting) usleep(5000);
    }
    check(set_waiting, "rcv changed: a receiver asleep on a port set");
    check(ipc::port_mod_refs(b2.name, 3 /*PORT_SET*/, -1) == 0 && wait_result(b2) == ipc::MACH_RCV_PORT_CHANGED,
          "rcv changed: destroying a port set under a blocked receiver");
    pthread_join(t2, nullptr);
  }

  // A broker (a fresh task, so that its names and its child's both start at index 0x10) works
  // on names in its child's space: the name-taking calls act there and never on the broker's
  // own port of the same number. Then a receive right extracted from the child leaves the
  // child's port set with it.
  {
    const int me = ipc::current_task();
    const int32_t bpid = 601, cpid = 602;
    constexpr int kNoDest = static_cast<int>(ipc::MACH_SEND_INVALID_DEST);
    uint32_t refs = 0, type = 0, out = 0, disp = 0;
    int broker = ipc::task_create_for_spawn(bpid, me);
    int child = ipc::task_create_for_spawn(cpid, me);
    check(broker >= 0 && child >= 0, "xname: a broker and its child");
    ipc::become_task(broker);
    // The broker's own: 0x1003 (receive + send) and 0x1103 (receive + send).
    uint32_t own1 = ipc::port_allocate(1), own2 = ipc::port_allocate(1);
    check(ipc::port_insert_right(own1, own1, 20 /*MAKE_SEND*/) == 0 &&
              ipc::port_insert_right(own2, own2, 20 /*MAKE_SEND*/) == 0,
          "xname: the broker's own ports");
    uint32_t tp = ipc::task_port_name(child, cpid);
    uint32_t c_recv = 0, c_dead = 0;
    check(ipc::port_allocate_task(tp, 1, &c_recv) == 0 && ipc::port_allocate_task(tp, 4, &c_dead) == 0,
          "xname: a receive right and a dead name in the child");
    check(c_recv == own1 && c_dead == own2, "xname: the child's names are the broker's own numbers");

    check(ipc::port_type_task(tp, c_recv, &type) == 0 && type == ipc::TYPE_RECEIVE,
          "xname: mach_port_type reads the child's name");
    check(ipc::port_type_task(ipc::kTaskName, own1, &type) == 0 &&
              type == (ipc::TYPE_RECEIVE | ipc::TYPE_SEND),
          "xname: mach_port_type on mach_task_self reads the broker's own");
    check(ipc::port_deallocate_task(tp, c_dead) == 0 && ipc::port_get_refs(child, c_dead, 4, &refs) == 15,
          "xname: mach_port_deallocate frees the child's dead name");
    check(ipc::port_get_refs(broker, own2, 0, &refs) == 0 && refs == 1 &&
              ipc::port_get_refs(broker, own2, 1, &refs) == 0 && refs == 1,
          "xname: the broker's port of the same name keeps its send and receive rights");
    check(ipc::port_mod_refs_task(tp, c_recv, 1 /*RECEIVE*/, -1) == 0 &&
              ipc::port_get_refs(child, c_recv, 1, &refs) == 15,
          "xname: mach_port_mod_refs(RECEIVE, -1) destroys the child's port");
    check(ipc::port_get_refs(broker, own1, 1, &refs) == 0 && refs == 1 &&
              ipc::port_type(own1, &type) == 0 && type == (ipc::TYPE_RECEIVE | ipc::TYPE_SEND),
          "xname: the broker's port of the same name keeps its receive right");
    check(ipc::port_mod_refs_task(ipc::kTaskName, own1, 0 /*SEND*/, +1) == 0 &&
              ipc::port_get_refs(broker, own1, 0, &refs) == 0 && refs == 2 &&
              ipc::port_get_refs(child, own1, 0, &refs) == 15,
          "xname: mach_port_mod_refs on mach_task_self acts on the broker's own");

    // insert_right: a right from the broker's space goes in at the child's name.
    const uint32_t at = 0x5003;
    check(ipc::port_insert_right_task(tp, at, own1, 19 /*COPY_SEND*/) == 0 &&
              ipc::port_get_refs(child, at, 0, &refs) == 0 && refs == 1 &&
              ipc::port_get_refs(broker, own1, 0, &refs) == 0 && refs == 2 &&
              ipc::port_get_refs(broker, at, 0, &refs) == 15,
          "xname: mach_port_insert_right puts a send right at the child's name");
    check(ipc::port_insert_right_task(tp, at, own1, 20 /*MAKE_SEND*/) == 0 &&
              ipc::port_get_refs(child, at, 0, &refs) == 0 && refs == 2,
          "xname: another send right to the same port adds a reference there");
    check(ipc::port_insert_right_task(tp, at, own2, 20) == 13 &&
              ipc::port_insert_right_task(tp, 0x6003, own1, 20) == 21 &&
              ipc::port_insert_right_task(tp, 0x6003, 0x7703, 20) == 15,
          "xname: insert_right errors (name taken, right has a name, no such poly)");
    uint32_t prev = 0;
    check(ipc::port_request_notification_task(tp, at, 72 /*DEAD_NAME*/, 0, own2, 21 /*MAKE_SEND_ONCE*/, &prev) == 0 &&
              prev == 0,
          "xname: mach_port_request_notification arms on the child's name");
    check(ipc::port_deallocate_task(tp, at) == 0 && ipc::port_deallocate_task(tp, at) == 0 &&
              ipc::port_get_refs(child, at, 0, &refs) == 15 &&
              ipc::port_get_refs(broker, own1, 0, &refs) == 0 && refs == 2,
          "xname: deallocating the child's send rights leaves the broker's alone");

    // The child's port set: a member extracted MOVE_RECEIVE leaves it.
    ipc::become_task(child);
    uint32_t cset = ipc::port_allocate(3), cmem = ipc::port_allocate(1);
    check(ipc::port_insert_member(cmem, cset) == 0, "xset: a port in the child's set");
    ipc::become_task(broker);
    check(ipc::port_extract_right(child, cpid, cmem, 16 /*MOVE_RECEIVE*/, &out, &disp) == 0 && disp == 16,
          "xset: the broker extracts the member's receive right");
    int32_t attr[10] = {};
    uint32_t cnt = 10;
    check(ipc::port_get_attributes(out, 2 /*MACH_PORT_RECEIVE_STATUS*/, reinterpret_cast<uint64_t>(attr),
                                   reinterpret_cast<uint64_t>(&cnt)) == 0 && attr[0] == 0,
          "xset: the extracted port is in no set");
    check(send_empty(out, 0x7171), "xset: a message to the extracted port");
    ipc::become_task(child);
    uint8_t rcv[128] = {};
    uint32_t osz = 0;
    check(!ipc::peek(cset, nullptr) &&
              ipc::receive_into(cset, 2, reinterpret_cast<uint64_t>(rcv), sizeof rcv, &osz) ==
                  ipc::MACH_RCV_TIMED_OUT,
          "xset: the child's set no longer receives the extracted port's messages");
    ipc::become_task(broker);
    check(ipc::receive_into(out, 2, reinterpret_cast<uint64_t>(rcv), sizeof rcv, &osz) == 0,
          "xset: the broker receives it");

    // A right the broker holds that is no task control port is no task (XNU: KERN_INVALID_TASK
    // for a send right, MACH_SEND_INVALID_DEST for none): the call acts nowhere, and never on
    // the broker's own port of the same name.
    uint32_t tn = ipc::task_name_port_name(child, cpid), n2 = 0;
    check(tn && ipc::port_mod_refs_task(tn, own1, 1 /*RECEIVE*/, -1) == 16 &&
              ipc::port_allocate_task(tn, 1, &n2) == 16 && ipc::port_type_task(tn, own1, &type) == 16 &&
              ipc::port_deallocate_task(tn, own2) == 16 && ipc::port_insert_right_task(tn, 0x6003, own1, 20) == 16 &&
              ipc::port_get_refs(broker, own1, 1, &refs) == 0 && refs == 1 &&
              ipc::port_get_refs(broker, own2, 0, &refs) == 0 && refs == 1,
          "xtaskarg: the child's task name port is KERN_INVALID_TASK, the broker's ports stay");
    check(ipc::port_mod_refs_task(own2, own1, 1, -1) == 16 && ipc::port_get_refs(broker, own1, 1, &refs) == 0 &&
              refs == 1,
          "xtaskarg: an ordinary port's send right is KERN_INVALID_TASK");
    uint32_t ronly = ipc::port_allocate(1), bset = ipc::port_allocate(3);
    check(ipc::port_type_task(ronly, own1, &type) == kNoDest && ipc::port_type_task(bset, own1, &type) == kNoDest &&
              ipc::port_type_task(0x7f7f03, own1, &type) == kNoDest,
          "xtaskarg: a receive right, a port set, or a name not held is MACH_SEND_INVALID_DEST");
    ipc::port_destroy(broker, ronly);
    ipc::port_destroy(broker, bset);

    // mach_port_extract_right's checks (XNU's ipc_right_copyin).
    uint32_t cr = 0, cd = 0;
    check(ipc::port_allocate_task(tp, 1, &cr) == 0 && ipc::port_allocate_task(tp, 4, &cd) == 0 &&
              ipc::port_mod_refs_task(tp, cd, 4 /*DEAD_NAME*/, 2) == 0,
          "xextract: a receive right and a dead name (three references) in the child");
    check(ipc::port_extract_right(child, cpid, cr, 5, &out, &disp) == 18 &&
              ipc::port_extract_right(child, cpid, 0, 5, &out, &disp) == 18,
          "xextract: no right's disposition is KERN_INVALID_VALUE");
    check(ipc::port_extract_right(child, cpid, 0, 19, &out, &disp) == 17 &&
              ipc::port_extract_right(child, cpid, 0xFFFFFFFFu, 19, &out, &disp) == 17,
          "xextract: MACH_PORT_NULL and MACH_PORT_DEAD are KERN_INVALID_RIGHT");
    check(ipc::port_extract_right(child, cpid, cd, 20, &out, &disp) == 17 &&
              ipc::port_extract_right(child, cpid, cd, 16, &out, &disp) == 17 &&
              ipc::port_extract_right(child, cpid, cd, 21, &out, &disp) == 17 &&
              ipc::port_get_refs(child, cd, 4, &refs) == 0 && refs == 3,
          "xextract: MAKE_SEND, MOVE_RECEIVE and MAKE_SEND_ONCE of a dead name are KERN_INVALID_RIGHT");
    bool dead_ok = ipc::port_extract_right(child, cpid, cd, 19, &out, &disp) == 0 && out == 0xFFFFFFFFu &&
                   disp == 17 && ipc::port_get_refs(child, cd, 4, &refs) == 0 && refs == 3;
    dead_ok = dead_ok && ipc::port_extract_right(child, cpid, cd, 17, &out, &disp) == 0 && out == 0xFFFFFFFFu &&
              disp == 17 && ipc::port_get_refs(child, cd, 4, &refs) == 0 && refs == 2;
    dead_ok = dead_ok && ipc::port_extract_right(child, cpid, cd, 18, &out, &disp) == 0 && out == 0xFFFFFFFFu &&
              disp == 18 && ipc::port_get_refs(child, cd, 4, &refs) == 0 && refs == 1;
    check(dead_ok, "xextract: COPY_SEND, MOVE_SEND and MOVE_SEND_ONCE of a dead name give MACH_PORT_DEAD (a move takes a reference)");
    check(ipc::port_extract_right(child, cpid, cr, 17, &out, &disp) == 17 &&
              ipc::port_extract_right(child, cpid, cr, 18, &out, &disp) == 17 &&
              ipc::port_get_refs(child, cr, 1, &refs) == 0 && refs == 1,
          "xextract: MOVE_SEND and MOVE_SEND_ONCE of a receive right alone are KERN_INVALID_RIGHT");
    check(ipc::port_extract_right(child, cpid, ipc::kTaskName, 20, &out, &disp) == 17 &&
              ipc::port_extract_right(child, cpid, ipc::kTaskName, 21, &out, &disp) == 17,
          "xextract: MAKE_SEND and MAKE_SEND_ONCE of the child's own task port are KERN_INVALID_RIGHT");
    check(ipc::port_extract_right(child, cpid, ipc::kTaskName, 19, &out, &disp) == 0 && disp == 17 && out == tp &&
              ipc::port_deallocate(out) == 0,
          "xextract: COPY_SEND of it brings a send right to the child's task port");
    uint32_t pinned_new = 0;
    check(ipc::port_extract_right(child, cpid, ipc::kTaskName, 17 /*MOVE_SEND*/, &out, &disp) == 20 &&
              ipc::port_get_refs(child, ipc::kTaskName, 0, &refs) == 0 && refs == 1,
          "xextract: MOVE_SEND of the child's last reference to its own task port is KERN_INVALID_CAPABILITY");
    ipc::become_task(child);
    check(ipc::port_allocate_task(ipc::kTaskName, 1, &pinned_new) == 0 && pinned_new &&
              ipc::port_destroy(child, pinned_new) == 0,
          "xextract: and the child still allocates through it");
    ipc::become_task(broker);

    // insert_right: no right's disposition is KERN_INVALID_RIGHT; a right that cannot go in
    // is destroyed, as XNU destroys it; send references peg at MACH_PORT_UREFS_MAX.
    check(ipc::port_insert_right_task(tp, 0x6103, own1, 5) == 17 &&
              ipc::port_insert_right_task(tp, 0, own1, 20) == 18,
          "xinsert: a bad disposition is KERN_INVALID_RIGHT, MACH_PORT_NULL KERN_INVALID_VALUE");
    uint32_t mv = ipc::port_allocate(1);
    check(ipc::port_insert_right_task(tp, cr, mv, 16 /*MOVE_RECEIVE*/) == 13 && ipc::port_type(mv, &type) == 15,
          "xinsert: a receive right refused for a name taken there (KERN_NAME_EXISTS) is destroyed");
    uint32_t sr0 = 0, sr1 = 0;
    check(ipc::port_insert_right_task(tp, 0x7003, own1, 19 /*COPY_SEND*/) == 0 &&
              ipc::port_get_refs(broker, own1, 0, &sr0) == 0 &&
              ipc::port_insert_right_task(tp, 0x7103, own1, 17 /*MOVE_SEND*/) == 21 &&
              ipc::port_get_refs(broker, own1, 0, &sr1) == 0 && sr1 == sr0 - 1 &&
              ipc::port_get_refs(child, 0x7103, 0, &refs) == 15,
          "xinsert: a send right refused where the port has another name (KERN_RIGHT_EXISTS) is destroyed");
    check(ipc::port_mod_refs_task(tp, 0x7003, 0 /*SEND*/, 0xfffe - 1) == 0 &&
              ipc::port_insert_right_task(tp, 0x7003, own1, 19) == 0 &&
              ipc::port_insert_right_task(tp, 0x7003, own1, 19) == 0 &&
              ipc::port_get_refs(child, 0x7003, 0, &refs) == 0 && refs == 0xffff,
          "xinsert: send references peg at MACH_PORT_UREFS_MAX");
    ipc::port_mod_refs_task(tp, 0x7003, 0, -0xffff);
    ipc::port_destroy(child, cr, cpid);

    // The child ends: its old task port is a dead name, MACH_SEND_INVALID_DEST as a task (XNU's
    // trap fails, and so does the MIG message libsyscall falls back to), and nothing of the
    // broker's goes.
    ipc::task_destroy(child, cpid);
    check(ipc::port_deallocate_task(tp, own2) == kNoDest && ipc::port_mod_refs_task(tp, own1, 1, -1) == kNoDest &&
              ipc::port_insert_right_task(tp, at, own1, 20) == kNoDest &&
              ipc::port_type_task(tp, own1, &type) == kNoDest &&
              ipc::port_get_refs(broker, own1, 1, &refs) == 0 && refs == 1 &&
              ipc::port_get_refs(broker, own2, 1, &refs) == 0 && refs == 1,
          "xname: the ended child's task port is MACH_SEND_INVALID_DEST");
    // Its dead name released too: the task name is gone from the broker's space, and a
    // cleanup on it still must not land on the broker's port of that number.
    check(ipc::port_get_refs(broker, tp, 4, &refs) == 0 && refs > 0 &&
              ipc::port_mod_refs(tp, 4 /*DEAD_NAME*/, -static_cast<int32_t>(refs)) == 0 &&
              ipc::port_get_refs(broker, tp, 4, &refs) == 15,
          "xname: the broker releases the ended child's task name");
    check(ipc::port_mod_refs_task(tp, own1, 1 /*RECEIVE*/, -1) == kNoDest &&
              ipc::port_deallocate_task(tp, own2) == kNoDest &&
              ipc::port_get_refs(broker, own1, 1, &refs) == 0 && refs == 1 &&
              ipc::port_get_refs(broker, own2, 0, &refs) == 0 && refs == 1,
          "xname: a released task name is MACH_SEND_INVALID_DEST, the broker's ports stay");
    check(ipc::port_mod_refs_task(0, own1, 1, -1) == kNoDest && ipc::port_get_refs(broker, own1, 1, &refs) == 0 &&
              refs == 1,
          "xname: MACH_PORT_NULL as the task is MACH_SEND_INVALID_DEST");
    ipc::become_task(me);
    ipc::task_destroy(broker, bpid);
  }

  bootstrap_slot_lifecycle();

  // The reply buffer belongs to the kobject handler. Delivery must still
  // reach the receive phase after that handler returns.
  {
    trap::Ctx ctx{};
    uint32_t buf[mig::kTestSize / 4 + 2]{};
    ipc::MsgArgs a{};
    a.options = 1 | 2 | 0x100;  // send, receive, zero timeout
    a.bits = 19 | (21 << 8);  // COPY_SEND, MAKE_SEND_ONCE
    a.remote = ipc::kobject_port(mig::Kobj::kIoObject, 42);
    a.rcv_name = a.local = ipc::port_allocate(1);
    a.send_size = 24;
    a.buf = reinterpret_cast<uint64_t>(buf);
    a.rcv_size = sizeof buf;
    check(ipc::mach_msg(ctx, a) == ipc::MACH_SEND_INVALID_DATA, "kobject parse error precedes receive");
    a.id = mig::kTestRequest;
    bool ok = !ipc::mach_msg(ctx, a) && buf[1] == mig::kTestSize && buf[5] == a.id + 100;
    for (uint32_t i = 6; i < mig::kTestSize / 4; ++i) ok &= buf[i] == 0x12121212;
    check(ok, "full kobject reply survives handler return");
    ipc::port_deallocate(a.remote);
    ipc::port_destruct(a.local, 0, 0);
  }

  // A full name space or a full port table is an error for the caller, not the end of the process.
  {
    const int me = ipc::current_task();
    // The receive right of a port that leaves this task in a message queued on `port`: receiving
    // it needs a new name here.
    uint32_t carried = ipc::port_allocate(1);
    check(carried && send_right(port, carried, 16 /*MOVE_RECEIVE*/), "full tables: a message carrying a receive right is queued");
    std::vector<uint32_t> dead, sets;
    int kr = 0;
    for (;;) {
      uint32_t n = ipc::port_allocate(4 /*DEAD_NAME*/, &kr);
      if (!n) break;
      dead.push_back(n);
    }
    check(kr == 3 /*KERN_NO_SPACE*/ && dead.size() > 60000, "names used up: KERN_NO_SPACE");
    uint32_t again = ipc::port_allocate(1, &kr);
    check(again == 0 && kr == 3, "names used up: a new port is KERN_NO_SPACE too");
    uint8_t rcv[512 + 68] = {};
    trap::Ctx ctx{};
    ipc::MsgArgs b{};
    b.options = 2 | 0x100;
    b.buf = reinterpret_cast<uint64_t>(rcv);
    b.rcv_size = sizeof rcv;
    b.rcv_name = port;
    uint32_t got = 0;
    uint64_t rr = ipc::mach_msg(ctx, b);
    memcpy(&got, rcv + 28, 4);
    check(rr == 0 && got == 0xFFFFFFFFu, "names used up: a received right arrives as a dead name, no abort");
    for (uint32_t n : dead) ipc::port_mod_refs(n, 4, -1);
    dead.clear();

    // Ports are fewer than names: fill this task's names with sets, then a child's, until the
    // table itself is full.
    const int32_t cpid = 614;
    int child = ipc::task_create_for_spawn(cpid, me);
    uint32_t ctp = child >= 0 ? ipc::task_port_name(child, cpid) : 0;
    check(child >= 0 && ctp, "full tables: a child task to hold more ports");
    std::vector<uint32_t> csets;
    for (;;) {
      uint32_t n = ipc::port_allocate(3 /*PORT_SET*/, &kr);
      if (!n) break;
      sets.push_back(n);
    }
    if (kr == 3) {
      for (;;) {
        uint32_t n = 0;
        kr = ipc::port_allocate_task(ctp, 3, &n);
        if (kr != 0) break;
        csets.push_back(n);
      }
    }
    check(kr == 6 /*KERN_RESOURCE_SHORTAGE*/ && sets.size() > 1000, "ports used up: a port set is KERN_RESOURCE_SHORTAGE");
    uint32_t n1 = 0;
    check(ipc::port_allocate_task(ctp, 1, &n1) == 6 && n1 == 0, "ports used up: a receive right in the child too");
    int mine = 0;
    ipc::port_allocate(1, &mine);
    check(mine == 6 || mine == 3, "ports used up: and in this task");
    for (int i = 0; i < 100 && mine == 6; ++i) ipc::port_allocate(1, &mine);
    check(mine == 6 || mine == 3, "ports used up: asked again and again, the same answer");
    check(ipc::mk_timer_create() == 0, "ports used up: a timer is MACH_PORT_NULL");
    if (!csets.empty()) {
      for (int i = 0; i < 10 && !csets.empty(); ++i) {
        ipc::port_destroy(child, csets.back(), cpid);
        csets.pop_back();
      }
      uint32_t back = 0;
      check(ipc::port_allocate_task(ctp, 3, &back) == 0 && back != 0, "ports freed: a port again");
    }
    for (uint32_t n : sets) ipc::port_destroy(me, n);
    ipc::task_destroy(child, cpid);
  }

  if (failures) {
    fprintf(stderr, "msgtest: %d failed\n", failures);
    return 1;
  }
  printf("msgtest: all ok\n");
  return 0;
}
