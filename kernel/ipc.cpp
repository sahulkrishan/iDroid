// SPDX-License-Identifier: GPL-3.0-or-later

#include "signals.h"
#include "ipc.h"

#include <cstdlib>
#include <pthread.h>
#include <unistd.h>

#include <atomic>
#include <climits>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <vector>
#include <ctime>

#include "commpage.h"
#include "fileport.h"
#include "gpu.h"
#include "iosurface.h"
#include "lock.h"
#include "log.h"
#include "memobj.h"
#include "proc.h"
#include "shm.h"
#include "threads.h"
#include "vm.h"

namespace idroid::ipc {
namespace {

// ---- shared tables ---------------------------------------------------------------------

enum class Kind : uint8_t { kNormal, kSet, kTimer, kKobj };

enum : uint8_t {  // right types carried by messages (as the receiver sees them)
  R_NONE = 0, R_RECEIVE = 16, R_SEND = 17, R_SEND_ONCE = 18,
};

constexpr uint32_t kDead = UINT32_MAX;

struct Desc {
  uint8_t type;      // 0 port, 1 OOL, 2 OOL ports, 3 OOL volatile, 4 guarded port
  uint8_t right;
  uint8_t copy, dealloc;
  uint32_t port;     // port id (0: null, kDead: dead)
  uint32_t count;
  uint64_t size;
  uint8_t* data;     // OOL bytes (shared arena)
  uint32_t* ports;   // OOL ports (shared arena)
  uint8_t* rights;
  uint64_t guard_ctx;
  uint16_t guard_flags;
};

struct Msg {
  Msg* next;
  uint32_t bits;
  uint32_t id;
  uint32_t reply_port;
  uint32_t dest_send_port;  // destination port whose srights ref this message owns (0 if none)
  uint64_t io_notifier;  // the weak notifier reference carried by an IOKit callback
  uint32_t ndesc;
  uint8_t dest_right, reply_right;
  bool starts_io_interest;  // the first descriptor owns the registration right
  Desc* descs;
  uint8_t* body;
  uint32_t body_len;
  int32_t sender_pid;
  uint32_t sender_uid, sender_gid;    // effective, at send time
  uint32_t sender_ruid, sender_rgid;  // real, at send time
  int32_t sender_auid;                // audit user id at send time
  int32_t sender_asid;                // audit session id at send time

  // A short MIG reply, a port notification or a timer expiry fits in the same arena
  // block as the message. Avoid taking a second size-class lock under the IPC lock.
  uint8_t small_body[24];

  void init_body(uint32_t len) {
    body_len = len;
    body = len <= sizeof small_body ? small_body : static_cast<uint8_t*>(shm::alloc_raw(len));
  }

  void free_body() {
    if (body && body != small_body) shm::free(body);
  }
};
static_assert(sizeof(Msg) <= 112);  // shm's 128-byte class includes a 16-byte header

struct NotifyRef {
  uint32_t port;
  uint32_t gen;
  explicit operator bool() const { return port != 0; }
};

struct SoDnRef {
  uint32_t task;
  uint32_t idx;
};

// One port-set membership edge connecting a receive port and a port set.
// Hot fields sit in the first 48 bytes so enqueue and receive stay in one cache line.
struct SetLink {
  uint32_t port;
  uint32_t set;
  SetLink* ready_next;
  SetLink* ready_prev;
  SetLink* port_next;
  bool in_ready;
  SetLink* port_prev;
  SetLink* set_prev;
  SetLink* set_next;
};
static_assert(sizeof(SetLink) <= 64);

struct Port {
  // Preserved atomically across port slot reuse: a thread waking from shm::wait(&seq)
  // may still touch seq/waiters after this slot is recycled; gen distinguishes slot reuse.
  std::atomic<uint32_t> seq;      // bumped on every arrival (shared futex)
  std::atomic<uint32_t> waiters;  // receivers and semaphore waiters on &seq
  uint32_t gen;                   // bumped on every alloc_port(); distinguishes recycled slots
  bool used;
  bool alive;
  Kind kind;
  mig::Kobj kobj;
  uint64_t kobj_data;
  uint32_t io_next;  // another live attachment of the same registry node
  uint64_t interest_wake;     // generation-tagged wake port for IOKit notifications
  uint32_t interest_service;  // retained provider port for kIoInterest
  bool interest_active;       // the registration reply has been received
  Msg* interest_pending;      // latest change waiting for that reply
  bool interest_queued;       // a callback waits unread at the wake port: it says it all
  int32_t recv_task;    // task holding the receive right (-1: none, in transit or kernel)
  uint32_t recv_moves;  // bumped each time the receive right leaves its holder (or dies)
  uint32_t nsets;       // number of port sets containing this port
  Msg* head;
  Msg* tail;
  uint32_t count;
  uint32_t seqno;
  // Port sets. A port can be a member of several (CFRunLoop puts its wake-up port into
  // the set of every mode): `sets` links the sets containing this port, `members` links
  // a set's members, and `ready_head`/`ready_tail` keep a FIFO ready queue of members
  // with queued messages for O(1) receive, peek, and out_more checks.
  SetLink* sets;
  SetLink* members;
  SetLink* ready_head;
  SetLink* ready_tail;
  // Send-once names (not in rev(t)[id]) that have an armed dn_notify on this port.
  SoDnRef* so_dn;
  uint32_t nso_dn, cap_so_dn;
  int32_t srights;
  uint32_t mscount;
  NotifyRef ns_notify;
  uint64_t context;
  int32_t hook_task;          // task whose kevent watches this port (-1: none)
  uint32_t hook_name;         // the name it watches it by there (its knote's ident)
  uint64_t hook_cookie;
  bool hook_posted;           // it is in that task's ring, not yet taken out by the watcher
  uint64_t deadline;
  bool armed;
  // An eventlink's end (kobj_data: its count): the other end; how a thread is associated
  // with this one (kEventlink*: ipc.h), and the association's generation, which each
  // disassociation moves on; and whether a wait is pending on it.
  uint32_t el_peer, el_peer_gen;
  uint8_t el_assoc;
  uint32_t el_assoc_gen;
  bool el_waiting;
  NotifyRef pd_notify;  // MACH_NOTIFY_PORT_DESTROYED: where the receive right goes when it would die
  int32_t owner_task;  // kernel objects that are a task's (its threads, its semaphores): that
                       // task; they end with it. -1: none
  uint32_t owner_prev, owner_next;  // intrusive list on owner_task's owned_head
  // Tasks currently holding a rev(t)[id] entry for this port. Most ports have 1-2 holders,
  // so kill_port() touches only those instead of scanning all task_hi rev tables.
  static constexpr uint8_t kInlineRefTasks = 8;
  int16_t ref_tasks[kInlineRefTasks];
  uint8_t nref_tasks;
  bool ref_overflow;
};

struct Entry {
  bool used;
  bool recv;
  bool pset;
  uint32_t port;
  uint32_t port_gen;
  uint32_t send_urefs;
  uint32_t sonce;
  uint32_t dead_urefs;
  NotifyRef dn_notify;
  uint32_t was_port;   // a dead name: the port it named (diagnostics)
};

constexpr uint32_t kMaxPorts = 1u << 16;
constexpr uint32_t kMaxNames = 1u << 16;
constexpr int kRing = 1024;

struct Task {
  bool used;
  int32_t pid;
  uint32_t task_port;           // port id of its task port
  uint32_t task_name_port;      // port id of its restricted task_name port
  uint64_t special[16];         // special ports (port keys, a send right each)
  uint32_t registered[3];       // mach_ports_register / PSPA_REGISTERED_PORTS
  uint32_t name_next;
  uint32_t name_hi;             // one past highest name index ever allocated in this task
  std::atomic<uint32_t> events; // kevent notifications for this task (shared futex)
  std::atomic<uint32_t> waiters; // watch_main threads currently sleeping on &events
  uint32_t ring[kRing];         // ports whose watcher must be told (by port id), each once
  uint32_t ring_head, ring_tail;
  bool ring_overflow;           // one did not fit: the watcher looks at every port it watches
  bool fileports_pending;       // another task released a fileport we hold
  uint32_t owned;               // ports with owner_task == this task
  uint32_t owned_head;          // head of intrusive doubly-linked list of owned ports
  uint32_t recv_ports;          // live Kind::kNormal ports with recv_task == this task (incoming transfers may exceed kMaxTaskRecvPorts)
  bool recv_limit_logged;       // per-task receive-port allocation threshold warning already logged
  char comm[17];                // basename of executable for diagnostics (p_comm)
  uint64_t reclaim_addr;        // guest VA of deferred reclamation ring (0 if none)
  uint64_t reclaim_size;        // mapped byte size of deferred reclamation ring
  bool ever_used;               // slot has been allocated at least once
};

// Registry entries that have one port each. A node id is an index into the registry, and
// the table is the port table's size: a registry with more entries than the port space
// could ever give ports is not one this kernel can serve anyway. Every entry must be
// here, not just the first few thousand: an entry past the table gets a new port at
// every lookup, which is the leak of #1524 over again.
constexpr uint32_t kMaxIoObjects = kMaxPorts;

struct Ipc {
  shm::Lock lock;
  uint32_t port_hi;             // one past highest port id ever allocated (1..kMaxPorts)
  uint32_t port_free_head;      // FIFO ring head of recycled port ids
  uint32_t port_free_tail;      // FIFO ring tail of recycled port ids
  uint32_t task_hi;             // one past highest task slot ever allocated
  uint32_t host_port, host_priv_port, clock_port;
  uint32_t host_special[64];  // host special ports set by launchd (port ids, a send right each)
  uint32_t io_object[kMaxIoObjects];  // head of each node's live registry ports under the IPC lock
  uint32_t port_free_q[kMaxPorts];  // O(1) FIFO reuse maximizes reuse distance (avoids send-once/queued ABA)
  Port ports[kMaxPorts];
  Task tasks[kMaxTasks];
};

Ipc* g;                // shared
Entry* g_names_all;    // [kMaxTasks][kMaxNames], shared
uint32_t* g_rev_all;   // [kMaxTasks][kMaxPorts]: port id -> name index of its send/receive entry
int g_task = -1;       // this process's task

// Collects futex words to wake AFTER g->lock is released so SYS_futex(FUTEX_WAKE) never
// runs inside the global critical section and woken threads don't convoy onto g->lock.
struct WakeBatch {
  static constexpr int kMax = 32;
  struct Item { std::atomic<uint32_t>* addr; bool all; };
  Item items[kMax];
  int n = 0;
  void push(std::atomic<uint32_t>* w, bool all = true) {
    for (int i = 0; i < n; ++i) {
      if (items[i].addr == w) {
        if (all) items[i].all = true;
        return;
      }
    }
    if (n < kMax) items[n++] = {w, all};
    else if (all) shm::futex_wake_all(w);
    else shm::futex_wake_one(w);
  }
  void flush() {
    for (int i = 0; i < n; ++i) {
      if (items[i].all) shm::futex_wake_all(items[i].addr);
      else shm::futex_wake_one(items[i].addr);
    }
    n = 0;
  }
};
thread_local WakeBatch* g_wakes = nullptr;

// Releasing either handle can take other locks or block on a host call.
// Defer it until after dropping the IPC lock.
struct GoneHandles {
  static constexpr int kInline = 16;
  static constexpr uint64_t kFileport = 1ull << 63;
  uint64_t ids[kInline];
  int n = 0;
  std::vector<uint64_t> extra;
  static void release(uint64_t id) {
    if (id & kFileport) fileport::port_gone(id & ~kFileport);
    else iosurface::port_gone(static_cast<uint32_t>(id));
  }
  void push(uint64_t id) {
    if (n < kInline) ids[n++] = id;
    else extra.push_back(id);
  }
  void flush() {
    for (int i = 0; i < n; ++i) release(ids[i]);
    for (uint64_t id : extra) release(id);
    n = 0;
    extra.clear();
  }
};
thread_local GoneHandles* g_gone_handles = nullptr;

struct IpcHold {
  WakeBatch batch;
  GoneHandles handles;
  IpcHold() {
    g->lock.lock();
    g_wakes = &batch;
    g_gone_handles = &handles;
  }
  ~IpcHold() {
    shm::QuiesceGuard deferred;
    g_wakes = nullptr;
    g_gone_handles = nullptr;
    g->lock.unlock();
    batch.flush();
    handles.flush();
  }
  IpcHold(const IpcHold&) = delete;
  IpcHold& operator=(const IpcHold&) = delete;
};

Entry* names(int t) { return g_names_all + static_cast<size_t>(t) * kMaxNames; }
uint32_t* rev(int t) { return g_rev_all + static_cast<size_t>(t) * kMaxPorts; }

void note_rev_task(Port& p, int t) {
  if (p.ref_overflow) return;
  for (uint8_t i = 0; i < p.nref_tasks; ++i)
    if (p.ref_tasks[i] == t) return;
  if (p.nref_tasks < Port::kInlineRefTasks) {
    p.ref_tasks[p.nref_tasks++] = static_cast<int16_t>(t);
  } else {
    p.ref_overflow = true;
  }
}

void remove_rev_task(Port& p, int t) {
  if (p.ref_overflow) return;
  for (uint8_t i = 0; i < p.nref_tasks; ++i) {
    if (p.ref_tasks[i] == t) {
      p.ref_tasks[i] = p.ref_tasks[--p.nref_tasks];
      return;
    }
  }
}

void set_rev(int t, uint32_t id, uint32_t idx) {
  rev(t)[id] = idx;
  note_rev_task(g->ports[id], t);
}

void clear_rev(int t, uint32_t id, uint32_t expected_idx) {
  if (id && id != kDead && rev(t)[id] == expected_idx) {
    rev(t)[id] = 0;
    if (g->ports[id].used) remove_rev_task(g->ports[id], t);
  }
}

uint32_t name_of(uint32_t index) { return (index << 8) | 3; }
uint32_t index_of(uint32_t name) { return name >> 8; }

Entry* entry_in(int t, uint32_t name) {
  if (!name || name == kDead || (name & 0xFF) != 3) return nullptr;
  uint32_t i = index_of(name);
  return i < kMaxNames && names(t)[i].used ? &names(t)[i] : nullptr;
}
Entry* entry(uint32_t name) { return entry_in(g_task, name); }

void set_recv_task(Port& p, int32_t new_task) {
  const int32_t old_task = p.recv_task;
  if (old_task == new_task) return;
  if (p.kind == Kind::kNormal) {
    if (old_task >= 0 && old_task < kMaxTasks && g->tasks[old_task].recv_ports > 0)
      g->tasks[old_task].recv_ports--;
    if (new_task >= 0 && new_task < kMaxTasks)
      g->tasks[new_task].recv_ports++;
  }
  p.recv_task = new_task;
}

// Per-task allocation threshold enforced on port_allocate and port_construct.
// Incoming MOVE_RECEIVE and PORT_DESTROYED transfers bypass this check so copyout
// does not drop in-flight receive rights.
bool check_recv_port_limit(int t) {
  if (t < 0 || t >= kMaxTasks) return false;
  Task& tk = g->tasks[t];
  if (tk.pid == 1 || tk.recv_ports < kMaxTaskRecvPorts) return true;
  if (!tk.recv_limit_logged) {
    tk.recv_limit_logged = true;
    logf("ikernel: task %d pid %d (%s) reached per-task receive port limit (%u); returning KERN_NO_SPACE",
         t, tk.pid, tk.comm[0] ? tk.comm : "?", kMaxTaskRecvPorts);
  }
  return false;
}

void free_port(uint32_t id) {
  Port& p = g->ports[id];
  if (!p.used) return;
  uint32_t index = static_cast<uint32_t>(p.kobj_data);
  if (p.kobj == mig::Kobj::kIoObject && index < kMaxIoObjects) {
    uint32_t* link = &g->io_object[index];
    while (*link && *link != id) link = &g->ports[*link].io_next;
    if (*link) *link = p.io_next;
  }
  set_recv_task(p, -1);
  p.used = false;
  g->port_free_q[g->port_free_tail] = id;
  g->port_free_tail = (g->port_free_tail + 1) & (kMaxPorts - 1);
}

// Cold OOM diagnostic helper kept out of alloc_port()'s stack frame.
[[noreturn]] __attribute__((noinline, cold)) void oom_ports(Kind kind) {
  // Who holds the table: ports by kind and kernel-object type, orphans, and top holder tasks.
  constexpr int kKobjCount = mig::kKobjCount;
  static_assert(static_cast<int>(mig::Kobj::kTaskName) < kKobjCount);
  uint32_t by[4][kKobjCount] = {}, orphans = 0;
  uint32_t task_recv[kMaxTasks] = {}, task_owned[kMaxTasks] = {};
  for (uint32_t pid = 1; pid < kMaxPorts; ++pid) {
    const Port& p = g->ports[pid];
    if (!p.used) continue;
    const int o = static_cast<int>(p.kobj);
    if (o >= 0 && o < kKobjCount) by[static_cast<int>(p.kind) & 3][o]++;
    if (p.srights == 0 && p.recv_task < 0) ++orphans;
    if (p.recv_task >= 0 && p.recv_task < kMaxTasks) task_recv[p.recv_task]++;
    if (p.owner_task >= 0 && p.owner_task < kMaxTasks) task_owned[p.owner_task]++;
  }
  const int caller = g_task;
  const bool caller_ok = caller >= 0 && caller < kMaxTasks && g->tasks[caller].used;
  logf("ikernel: out of ports (caller task %d pid %d %s, kind %d)", caller,
       caller_ok ? g->tasks[caller].pid : -1,
       caller_ok && g->tasks[caller].comm[0] ? g->tasks[caller].comm : "?",
       static_cast<int>(kind));
  for (int k = 0; k < 4; ++k)
    for (int o = 0; o < kKobjCount; ++o)
      if (by[k][o]) logf("ikernel: ports kind %d kobj %d: %u", k, o, by[k][o]);
  logf("ikernel: ports without a receiver or send rights: %u", orphans);
  constexpr int kTop = 10;
  int top[kTop];
  int ntop = 0;
  for (int t = 0; t < kMaxTasks; ++t) {
    const uint32_t total = task_recv[t] + task_owned[t];
    if (!total) continue;
    int pos = ntop;
    while (pos > 0 && (task_recv[top[pos - 1]] + task_owned[top[pos - 1]]) < total) {
      if (pos < kTop) top[pos] = top[pos - 1];
      --pos;
    }
    if (pos < kTop) {
      top[pos] = t;
      if (ntop < kTop) ++ntop;
    }
  }
  for (int i = 0; i < ntop; ++i) {
    const int t = top[i];
    const Task& tk = g->tasks[t];
    logf("ikernel: ports top task %d pid %d (%s): recv=%u (normal=%u) owned=%u", t,
         tk.used ? tk.pid : -1, tk.used && tk.comm[0] ? tk.comm : "?",
         task_recv[t], tk.used ? tk.recv_ports : 0u, task_owned[t]);
  }
  fatal("ipc: out of ports");
}

// A new port, or 0 when the system-wide port table is full.
uint32_t try_alloc_port(Kind kind) {
  uint32_t id = 0;
  if (g->port_hi < kMaxPorts) {
    id = g->port_hi++;
  } else if (g->port_free_head != g->port_free_tail) {
    id = g->port_free_q[g->port_free_head];
    g->port_free_head = (g->port_free_head + 1) & (kMaxPorts - 1);
  }
  if (id) {
    Port& p = g->ports[id];
    // Reset all non-atomic fields while leaving seq, waiters, and gen intact.
    memset(reinterpret_cast<uint8_t*>(&p) + offsetof(Port, used), 0, sizeof(Port) - offsetof(Port, used));
    if (++p.gen == 0) p.gen = 1;
    p.seq.fetch_add(1, std::memory_order_release);
    p.used = true;
    p.alive = true;
    p.kind = kind;
    p.recv_task = -1;
    p.hook_task = -1;
    p.owner_task = -1;
    return id;
  }
  return 0;
}

// For the callers with nowhere to report a full table (setup, and kernel objects whose users
// cannot do without): the table's owners are logged and the process ends.
uint32_t alloc_port(Kind kind) {
  const uint32_t id = try_alloc_port(kind);
  if (!id) oom_ports(kind);
  return id;
}

constexpr int KERN_RESOURCE_SHORTAGE_ = 6;

uint64_t port_key(uint32_t id) {
  return (uint64_t{g->ports[id].gen} << 32) | id;
}

uint32_t port_for_key(uint64_t key) {
  const uint32_t id = static_cast<uint32_t>(key);
  if (!id || id >= kMaxPorts || !g->ports[id].used || !g->ports[id].alive || port_key(id) != key) return 0;
  return id;
}

uint32_t try_alloc_name_in(int t, uint32_t want = 0) {
  Entry* tbl = names(t);
  Task& tk = g->tasks[t];
  if (want) {
    uint32_t idx = index_of(want);
    tbl[idx] = {};
    tbl[idx].used = true;
    if (idx + 1 > tk.name_hi) tk.name_hi = idx + 1;
    return want;
  }
  for (uint32_t n = 0; n < kMaxNames; ++n) {
    uint32_t i = tk.name_next++;
    if (tk.name_next >= kMaxNames) tk.name_next = 0x10;
    if (i < 0x10) continue;
    if (!tbl[i].used) {
      tbl[i] = {};
      tbl[i].used = true;
      if (i + 1 > tk.name_hi) tk.name_hi = i + 1;
      return name_of(i);
    }
  }
  return 0;
}

uint32_t alloc_name_in(int t, uint32_t want = 0) {
  uint32_t n = try_alloc_name_in(t, want);
  if (!n) fatal("ipc: out of names");
  return n;
}

void owner_link(int t, uint32_t id) {
  Task& tk = g->tasks[t];
  Port& p = g->ports[id];
  p.owner_task = t;
  p.owner_prev = 0;
  p.owner_next = tk.owned_head;
  if (tk.owned_head) g->ports[tk.owned_head].owner_prev = id;
  tk.owned_head = id;
  tk.owned++;
}

void owner_unlink(uint32_t id) {
  Port& p = g->ports[id];
  int t = p.owner_task;
  if (t < 0) return;
  Task& tk = g->tasks[t];
  if (p.owner_prev) g->ports[p.owner_prev].owner_next = p.owner_next;
  else if (tk.owned_head == id) tk.owned_head = p.owner_next;
  if (p.owner_next) g->ports[p.owner_next].owner_prev = p.owner_prev;
  p.owner_prev = 0;
  p.owner_next = 0;
  p.owner_task = -1;
  if (tk.owned) tk.owned--;
}

bool port_alive(uint32_t id, uint32_t gen) {
  if (!id || id == kDead) return false;
  const Port& p = g->ports[id];
  return p.used && p.alive && p.gen == gen;
}

NotifyRef make_notify_ref(uint32_t id) {
  if (!id || id == kDead) return {};
  const Port& p = g->ports[id];
  if (!p.used || !p.alive) return {};
  return {id, p.gen};
}

bool notify_alive(NotifyRef r) { return port_alive(r.port, r.gen); }

void so_dn_add(Port& p, int t, uint32_t idx) {
  uint32_t task = static_cast<uint32_t>(t);
  for (uint32_t i = 0; i < p.nso_dn; ++i)
    if (p.so_dn[i].task == task && p.so_dn[i].idx == idx) return;
  if (p.nso_dn == p.cap_so_dn) {
    uint32_t grown_cap = p.cap_so_dn ? p.cap_so_dn * 2 : 4;
    SoDnRef* grown = shm::make<SoDnRef>(grown_cap);
    if (p.nso_dn) memcpy(grown, p.so_dn, p.nso_dn * sizeof(SoDnRef));
    if (p.so_dn) shm::free(p.so_dn);
    p.so_dn = grown;
    p.cap_so_dn = grown_cap;
  }
  p.so_dn[p.nso_dn++] = {task, idx};
}

void so_dn_remove(Port& p, int t, uint32_t idx) {
  uint32_t task = static_cast<uint32_t>(t);
  for (uint32_t i = 0; i < p.nso_dn; ++i) {
    if (p.so_dn[i].task == task && p.so_dn[i].idx == idx) {
      p.so_dn[i] = p.so_dn[--p.nso_dn];
      return;
    }
  }
}

void detach_dn_notify(int t, uint32_t idx, Entry& e) {
  if (!e.dn_notify) return;
  if (e.port && e.port != kDead && rev(t)[e.port] != idx && port_alive(e.port, e.port_gen))
    so_dn_remove(g->ports[e.port], t, idx);
  e.dn_notify = {};
}

void notify(NotifyRef r, uint32_t msgid, uint32_t value);

void free_name_in(int t, uint32_t name) {
  Entry* e = entry_in(t, name);
  if (!e) return;
  uint32_t idx = index_of(name);
  NotifyRef dn = e->dn_notify;
  detach_dn_notify(t, idx, *e);
  clear_rev(t, e->port, idx);
  *e = {};
  if (dn) notify(dn, 65 /*MACH_NOTIFY_PORT_DELETED*/, name);
}
void free_name(uint32_t name) { free_name_in(g_task, name); }

void wake_watch(Task& t) {
  t.events.fetch_add(1, std::memory_order_release);
  if (t.waiters.load(std::memory_order_relaxed) > 0) {
    if (g_wakes) g_wakes->push(&t.events);
    else shm::futex_wake_all(&t.events);
  }
}

void post_hook(Port& p, uint32_t id) {
  if (p.hook_task < 0) return;
  Task& t = g->tasks[p.hook_task];
  // A port is in the ring once however many messages arrive before the watcher runs (a
  // busy system keeps it waiting), and what does not fit is not forgotten: a message
  // whose arrival nobody hears of stays in its port for good.
  if (!p.hook_posted) {
    uint32_t next = (t.ring_tail + 1) % kRing;
    if (next != t.ring_head) {
      t.ring[t.ring_tail] = id;
      t.ring_tail = next;
      p.hook_posted = true;
    } else {
      t.ring_overflow = true;
    }
  }
  wake_watch(t);
}

// The receive right of port `id` arrives in task t as `name`. A kevent of t's that watches
// the port by that name hears of the messages that came while the right was away. One that
// watched it by another name is stale (the right left with no send right to keep its name,
// and came back under a new one): its knote's ident names another port or none, and the hook
// goes, so that knote is not woken for this port. XNU ends such a knote when the right
// leaves (knote_vanish: EV_VANISHED, or EV_EOF|EV_ONESHOT); here it stays, silent. Not
// emulated: libdispatch crashes on an EV_VANISHED it did not ask for by deleting the knote
// ("Unexpected EV_VANISHED"), and a knote that is silent costs nothing.
void hook_on_arrival(Port& p, uint32_t id, int t, uint32_t name) {
  if (p.hook_task != t) return;
  if (p.hook_name != name) {
    p.hook_task = -1;
    return;
  }
  if (p.head) post_hook(p, id);
}

// Threads blocked receiving on port `id` look again (its hook is not told).
void wake_receivers(uint32_t id, bool all = true) {
  Port& p = g->ports[id];
  p.seq.fetch_add(1, std::memory_order_release);
  if (p.waiters.load(std::memory_order_relaxed) > 0) {
    if (g_wakes) g_wakes->push(&p.seq, all);
    else if (all) shm::futex_wake_all(&p.seq);
    else shm::futex_wake_one(&p.seq);
  }
}

void wake(uint32_t id, bool all = true) {
  wake_receivers(id, all);
  post_hook(g->ports[id], id);
}

SetLink* find_set_link(const Port& p, uint32_t set_id) {
  for (SetLink* l = p.sets; l; l = l->port_next)
    if (l->set == set_id) return l;
  return nullptr;
}

void set_ready_push(Port& s, SetLink* l) {
  if (l->in_ready) return;
  l->in_ready = true;
  l->ready_prev = s.ready_tail;
  l->ready_next = nullptr;
  if (s.ready_tail) s.ready_tail->ready_next = l;
  else s.ready_head = l;
  s.ready_tail = l;
}

void set_ready_remove(Port& s, SetLink* l) {
  if (!l->in_ready) return;
  l->in_ready = false;
  if (l->ready_prev) l->ready_prev->ready_next = l->ready_next;
  else s.ready_head = l->ready_next;
  if (l->ready_next) l->ready_next->ready_prev = l->ready_prev;
  else s.ready_tail = l->ready_prev;
  l->ready_prev = nullptr;
  l->ready_next = nullptr;
}

void port_clear_ready(Port& p) {
  for (SetLink* l = p.sets; l; l = l->port_next)
    if (l->in_ready) set_ready_remove(g->ports[l->set], l);
}

void set_link(uint32_t port_id, uint32_t set_id) {
  Port& p = g->ports[port_id];
  Port& s = g->ports[set_id];
  SetLink* l = shm::make<SetLink>();
  l->port = port_id;
  l->set = set_id;
  l->port_next = p.sets;
  if (p.sets) p.sets->port_prev = l;
  p.sets = l;
  ++p.nsets;
  l->set_next = s.members;
  if (s.members) s.members->set_prev = l;
  s.members = l;
  if (p.head) {
    set_ready_push(s, l);
    wake(set_id);
  }
}

void set_unlink(SetLink* l) {
  Port& p = g->ports[l->port];
  Port& s = g->ports[l->set];
  if (l->in_ready) set_ready_remove(s, l);
  if (l->set_prev) l->set_prev->set_next = l->set_next;
  else s.members = l->set_next;
  if (l->set_next) l->set_next->set_prev = l->set_prev;
  if (l->port_prev) l->port_prev->port_next = l->port_next;
  else p.sets = l->port_next;
  if (l->port_next) l->port_next->port_prev = l->port_prev;
  if (p.nsets) --p.nsets;
  shm::free(l);
}

// Port `id` leaves every set it is a member of.
void leave_sets(uint32_t id) {
  Port& p = g->ports[id];
  while (SetLink* l = p.sets) set_unlink(l);
}

// A port set ends: its members are members of it no longer, its slot is free.
void destroy_set(uint32_t set_id, bool wake_self = true) {
  Port& s = g->ports[set_id];
  if (!s.used) return;
  while (SetLink* l = s.members) set_unlink(l);
  s.alive = false;
  set_recv_task(s, -1);
  s.hook_task = -1;
  if (wake_self) wake(set_id);
  else s.seq.fetch_add(1, std::memory_order_release);
  free_port(set_id);
}

void destroy_msg(Msg* m);
void enqueue(uint32_t port_id, Msg* m);

// A notification from the kernel: header + NDR + one u32 (mscount / name).
void notify(NotifyRef r, uint32_t msgid, uint32_t value) {
  if (!notify_alive(r)) return;
  Msg* m = shm::make<Msg>();
  m->id = msgid;
  m->dest_right = R_SEND_ONCE;
  m->init_body(12);
  static const uint8_t kNdr[8] = {0, 0, 0, 0, 1, 0, 0, 0};
  memcpy(m->body, kNdr, 8);
  memcpy(m->body + 8, &value, 4);
  enqueue(r.port, m);
}

void kill_port(uint32_t id, bool wake_self = true);
void destroy_msg(Msg* m);

// The callbacks of a released notifier (key) still queued at its wake port: they go with
// it, and other registrations' messages on the same port stay.
void drop_io_callbacks(uint32_t wake, uint64_t key) {
  if (!wake) return;
  Port& p = g->ports[wake];
  const bool had_msgs = p.head != nullptr;
  Msg* dropped = nullptr;
  Msg* prev = nullptr;
  for (Msg* m = p.head; m;) {
    Msg* next = m->next;
    if (m->io_notifier == key) {
      (prev ? prev->next : p.head) = next;
      if (p.tail == m) p.tail = prev;
      --p.count;
      m->next = dropped;
      dropped = m;
    } else {
      prev = m;
    }
    m = next;
  }
  if (had_msgs && !p.head) port_clear_ready(p);
  while (Msg* m = dropped) {
    dropped = m->next;
    m->next = nullptr;
    destroy_msg(m);
  }
}

// Kernel objects that exist only as the handle a task holds (the kernel keeps no id of
// its own to them): the port goes with its last send right.
bool handle_object(mig::Kobj k) {
  switch (k) {
    case mig::Kobj::kNone:
    case mig::Kobj::kTask:
    case mig::Kobj::kTaskName:
    case mig::Kobj::kHost:
    case mig::Kobj::kHostPriv:
    case mig::Kobj::kThread:
    case mig::Kobj::kClock:
    case mig::Kobj::kSemaphore:
    case mig::Kobj::kCount:
      return false;
    case mig::Kobj::kIoMain:
    case mig::Kobj::kMemEntry:
    case mig::Kobj::kIoObject:
    case mig::Kobj::kIoIterator:
    case mig::Kobj::kIoConnect:
    case mig::Kobj::kFileport:
    case mig::Kobj::kIoSurface:
    case mig::Kobj::kVoucher:
    case mig::Kobj::kWorkInterval:
    case mig::Kobj::kIoInterest:
    case mig::Kobj::kEventlink:
    case mig::Kobj::kTaskIdentityToken:
    case mig::Kobj::kAuditSession:
    case mig::Kobj::kTaskInfo:
    case mig::Kobj::kProcessorSet:
      return true;
  }
  return false;
}

// The other end of eventlink end `p`, while it is alive.
Port* eventlink_peer(const Port& p) {
  Port& q = g->ports[p.el_peer];
  return p.el_peer && q.used && q.alive && q.gen == p.el_peer_gen && q.kind == Kind::kKobj &&
                 q.kobj == mig::Kobj::kEventlink
             ? &q
             : nullptr;
}

// Ends the eventlink `p` is an end of, as XNU's ipc_eventlink_destroy does: both ends stay
// ports (their names good until their own rights go), but no longer link, and their waiters
// return KERN_TERMINATED, as every later wait and signal does.
void eventlink_end(Port& p) {
  if (Port* q = eventlink_peer(p)) {
    q->el_peer = 0;
    wake(static_cast<uint32_t>(q - g->ports));
  }
  p.el_peer = 0;
  wake(static_cast<uint32_t>(&p - g->ports));
}

void drop_send(uint32_t id) {
  if (!id || id == kDead) return;
  Port& p = g->ports[id];
  if (--p.srights <= 0) {
    p.srights = 0;
    if (p.ns_notify) {
      NotifyRef n = p.ns_notify;
      p.ns_notify = {};
      notify(n, 70 /*MACH_NOTIFY_NO_SENDERS*/, p.mscount);
    }
    if (p.used && p.kind == Kind::kKobj && handle_object(p.kobj)) {
      if (p.kobj == mig::Kobj::kMemEntry && p.alive) memobj::port_gone(p.kobj_data);
      if ((p.kobj == mig::Kobj::kIoSurface || p.kobj == mig::Kobj::kFileport) && p.alive) {
        uint64_t handle = p.kobj == mig::Kobj::kFileport ? GoneHandles::kFileport | p.kobj_data
                                                         : static_cast<uint32_t>(p.kobj_data);
        if (g_gone_handles) g_gone_handles->push(handle);
        else GoneHandles::release(handle);
      }
      // A shared event's port of the GPU's: its name goes with it.
      if (p.kobj == mig::Kobj::kIoConnect && p.alive && (p.kobj_data & gpu::kEventPortTag))
        gpu::event_port_gone(p.kobj_data & ~gpu::kEventPortTag);
      if (p.interest_wake && p.alive) {
        destroy_msg(p.interest_pending);
        const uint32_t wake = port_for_key(p.interest_wake);
        drop_io_callbacks(wake, port_key(id));
        drop_send(wake);
        drop_send(p.interest_service);
      }
      // An end nobody holds ends the eventlink: the other end's waiter returns, terminated.
      if (p.kobj == mig::Kobj::kEventlink && p.alive) eventlink_end(p);
      kill_port(id);
    }
  }
}

// A send-once right destroyed unused: its port gets MACH_NOTIFY_SEND_ONCE (a bare
// header), which ends a sync wait for a reply that will never come.
void notify_send_once(uint32_t id) {
  if (!id || id == kDead || !g->ports[id].used || !g->ports[id].alive) return;
  Msg* m = shm::make<Msg>();
  m->id = 71;
  m->dest_right = R_SEND_ONCE;
  m->body_len = 0;
  m->body = nullptr;
  enqueue(id, m);
}

void release_right(uint32_t id, uint8_t right) {
  if (!id || id == kDead) return;
  if (right == R_SEND) drop_send(id);
  else if (right == R_RECEIVE) kill_port(id);
  else if (right == R_SEND_ONCE) notify_send_once(id);
}

void destroy_msg(Msg* m) {
  if (!m) return;
  if (m->io_notifier) {
    // An unread callback gone: the next change sends another.
    if (const uint32_t id = port_for_key(m->io_notifier)) g->ports[id].interest_queued = false;
  }
  if (m->dest_send_port) drop_send(m->dest_send_port);
  release_right(m->reply_port, m->reply_right);
  for (uint32_t i = 0; i < m->ndesc; ++i) {
    Desc& d = m->descs[i];
    if (d.type == 0 || d.type == 4) release_right(d.port, d.right);
    shm::free(d.data);
    if (d.ports) {
      for (uint32_t k = 0; k < d.count; ++k) release_right(d.ports[k], d.rights[k]);
      shm::free(d.ports);
      shm::free(d.rights);
    }
  }
  shm::free(m->descs);
  m->free_body();
  shm::free(m);
}

static __attribute__((noinline)) void log_message_strings(const Msg* m) {
  // Keep the diagnostic-only formatting buffer off the ordinary enqueue stack.
  if (!m->body || !m->body_len) return;
  char out[4200];
  int n = 0;
  uint32_t run = 0;
  const int kStop = getenv("IDROID_LONG_STRINGS") ? 4100 : 180;
  for (uint32_t i = 0; i < m->body_len && n < kStop; ++i) {
    uint8_t ch = m->body[i];
    bool pr = ch >= 0x20 && ch < 0x7f;
    if (pr) ++run;
    if (!pr || i + 1 == m->body_len) {
      uint32_t end = pr ? i + 1 : i;
      if (run >= 5) {
        uint32_t len = run < 60 ? run : 60;
        n += snprintf(out + n, sizeof out - n, "%s%.*s", n ? "|" : "", static_cast<int>(len),
                      reinterpret_cast<const char*>(m->body + end - run));
        // An XPC dictionary key followed by an integer value (int64 0x3000, uint64
        // 0x4000): show the value, error codes travel this way.
        uint32_t v = (end + 4) & ~3u, type = 0;
        if (v + 12 <= m->body_len) memcpy(&type, m->body + v, 4);
        if ((type == 0x3000 || type == 0x4000) && n < kStop) {
          int64_t val;
          memcpy(&val, m->body + v + 4, 8);
          n += snprintf(out + n, sizeof out - n, "=%lld", static_cast<long long>(val));
        }
      }
      run = 0;
    }
  }
  if (n) logf("    strings: %s", out);
}

void enqueue(uint32_t id, Msg* m) {
  Port& p = g->ports[id];
  if (!p.alive) {
    destroy_msg(m);
    return;
  }
  ILOG(kTrap, "  enqueue id %u -> port %u (recv task %d, hook task %d, in %u sets, queued %u)", m->id, id,
       p.recv_task, p.hook_task, p.nsets, p.count);
  if (log_on(Log::kTrap)) log_message_strings(m);
  if (log_on(Log::kLoad)) {
    for (uint32_t i = 0; i < m->ndesc; ++i)
      if ((m->descs[i].type == 0 || m->descs[i].type == 4) && m->descs[i].right == R_RECEIVE)
        logf("ipc: msg id %#x from pid %d carries receive right of port %u to port %u (recv task %d, kind %d)",
             m->id, m->sender_pid, m->descs[i].port, id, p.recv_task, static_cast<int>(p.kind));
  }
  const bool was_empty = p.head == nullptr;
  m->next = nullptr;
  if (p.tail) p.tail->next = m;
  else p.head = m;
  p.tail = m;
  ++p.count;
  if ((p.count == 64 || p.count == 512) && log_on(Log::kMissing)) {
    int32_t rp = p.recv_task >= 0 && g->tasks[p.recv_task].used ? g->tasks[p.recv_task].pid : -1;
    logf("ikernel: port %u backlog %u (receiver pid %d task %d, hook task %d, in %u sets, last id %#x)", id, p.count, rp,
         p.recv_task, p.hook_task, p.nsets, m->id);
  }
  wake(id);
  for (SetLink* l = p.sets; l; l = l->port_next) {
    if (was_empty) set_ready_push(g->ports[l->set], l);
    wake(l->set);
  }
}

// The receive right is gone: queued messages are destroyed, names holding send rights
// in every task become dead names (with dead-name notifications where requested).
void kill_port(uint32_t id, bool wake_self) {
  Port& p = g->ports[id];
  if (!p.used || !p.alive) return;
  if (p.owner_task >= 0) owner_unlink(id);
  if (log_on(Log::kMissing) && p.srights > 1 && !p.pd_notify && p.recv_task >= 0) {
    logf("ikernel: port %u dies with %d send rights (receiver pid %d)", id, p.srights,
         g->tasks[p.recv_task].pid);
    if (p.srights > 20) {
      // Who destroys a widely used port: the host call chain (llvm-addr2line on ikernel).
      uint64_t fp = reinterpret_cast<uint64_t>(__builtin_frame_address(0));
      for (int i = 0; i < 8 && fp; ++i) {
        uint64_t f[2];
        memcpy(f, reinterpret_cast<void*>(fp), 16);
        logf("  kill_port caller %d %#llx", i, (unsigned long long)f[1]);
        if (f[0] <= fp) break;
        fp = f[0];
      }
    }
  }
  if (p.pd_notify) {
    // Port-destroyed request: the port lives on, its receive right travels to the notify
    // port in a MACH_NOTIFY_PORT_DESTROYED message (XPC recovers its connection this way).
    NotifyRef n = p.pd_notify;
    p.pd_notify = {};
    if (n.port != id && notify_alive(n)) {
      leave_sets(id);
      set_recv_task(p, -1);
      p.recv_moves++;
      p.hook_task = -1;
      Msg* m = shm::make<Msg>();
      m->id = 69;
      m->bits = 0x80000000u;
      m->dest_right = R_SEND_ONCE;
      m->ndesc = 1;
      m->descs = shm::make<Desc>(1);
      m->descs[0].type = 0;
      m->descs[0].right = R_RECEIVE;
      m->descs[0].port = id;
      m->body_len = 0;
      m->body = nullptr;
      enqueue(n.port, m);
      wake_receivers(id);  // a receiver blocked on it here finds the right gone
      return;
    }
  }
  p.alive = false;
  set_recv_task(p, -1);
  p.recv_moves++;
  leave_sets(id);
  // XNU's ipc_port_destroy turns a pending no-senders request into a send-once
  // notification; take it before draining so queued send rights cannot fire it.
  NotifyRef ns = p.ns_notify;
  p.ns_notify = {};
  Msg* msgs = p.head;
  p.head = nullptr;
  p.tail = nullptr;
  p.count = 0;
  while (Msg* m = msgs) {
    msgs = m->next;
    destroy_msg(m);
  }
  if (notify_alive(ns)) notify_send_once(ns.port);
  auto kill_entry = [&](uint32_t t, uint32_t idx, bool clear_reverse) {
    if (!g->tasks[t].used) return;
    Entry& e = names(t)[idx];
    if (!e.used || e.port != id || e.port_gen != p.gen || e.recv) return;
    uint32_t refs = e.send_urefs + e.sonce;
    if (!refs) return;
    e.dead_urefs = refs;
    e.send_urefs = 0;
    e.sonce = 0;
    e.was_port = id;
    e.port = kDead;
    e.port_gen = 0;
    if (clear_reverse) rev(t)[id] = 0;
    if (e.dn_notify) {
      NotifyRef dn = e.dn_notify;
      e.dn_notify = {};
      // The notification holds a reference of its own on the dead name: its receiver
      // deallocates the name once for it. The reference is there even when the port the
      // notification would go to died first (tests/abi/deadname.c).
      e.dead_urefs++;
      if (notify_alive(dn)) notify(dn, 72 /*MACH_NOTIFY_DEAD_NAME*/, name_of(idx));
    }
  };
  auto kill_in_task = [&](uint32_t t) {
    if (!g->tasks[t].used) return;
    uint32_t idx = rev(t)[id];
    if (!idx) return;
    kill_entry(t, idx, true);
  };
  if (p.ref_overflow) {
    for (uint32_t t = 0; t < g->task_hi; ++t) kill_in_task(t);
  } else {
    int16_t snap[Port::kInlineRefTasks];
    uint8_t n = p.nref_tasks;
    for (uint8_t i = 0; i < n; ++i) snap[i] = p.ref_tasks[i];
    for (uint8_t i = 0; i < n; ++i) kill_in_task(static_cast<uint32_t>(snap[i]));
  }
  if (p.so_dn) {
    SoDnRef* list = p.so_dn;
    uint32_t n = p.nso_dn;
    p.so_dn = nullptr;
    p.nso_dn = p.cap_so_dn = 0;
    for (uint32_t i = 0; i < n; ++i) kill_entry(list[i].task, list[i].idx, false);
    shm::free(list);
  }
  if (wake_self) wake(id);
  else p.seq.fetch_add(1, std::memory_order_release);
  free_port(id);
}

// This process's timer ports, by id: the timer thread looks at these and not at the whole
// port table, which it would walk with the lock held at every arming (a run loop arms
// its timer at every turn; the table is megabytes). Under g->lock. A port that ended, or
// that is another's by now, leaves the list when the thread next meets it. On overflow
// the next scan walks the table and rebuilds the list if the live timers fit again.
constexpr uint32_t kTimerList = 256;
constexpr uint32_t kRebuildTimers = kTimerList + 1;
uint32_t g_timers[kTimerList];
uint32_t g_ntimers = 0;
bool g_timers_by_id = false;

void track_timer(uint32_t id) {
  // After overflow, retain the table order for simultaneous expiries. Rebuild
  // rather than append when a recycled or transferred ID arrives out of order.
  if (g_ntimers < kTimerList && (!g_timers_by_id || !g_ntimers || g_timers[g_ntimers - 1] < id))
    g_timers[g_ntimers++] = id;
  else
    g_ntimers = kRebuildTimers;
}

// Inserts a right to port `id` into task t; returns the name.
uint32_t insert_in(int t, uint32_t id, uint8_t right) {
  if (!id) return 0;
  if (id == kDead || !g->ports[id].alive) return kDead;
  Port& p = g->ports[id];
  if (right == R_SEND_ONCE) {
    uint32_t n = try_alloc_name_in(t);
    if (!n) {  // the task's name space is full: the right is let go, the holder sees a dead name
      release_right(id, right);
      return kDead;
    }
    Entry* e = entry_in(t, n);
    e->port = id;
    e->port_gen = p.gen;
    e->sonce = 1;
    return n;
  }
  uint32_t idx = rev(t)[id];
  uint32_t n = idx ? name_of(idx) : 0;
  if (!n || !entry_in(t, n) || entry_in(t, n)->port != id) {
    n = try_alloc_name_in(t);
    if (!n) {
      release_right(id, right);
      return kDead;
    }
    Entry* ne = entry_in(t, n);
    ne->port = id;
    ne->port_gen = p.gen;
    set_rev(t, id, index_of(n));
  }
  Entry* e = entry_in(t, n);
  if (right == R_SEND) e->send_urefs++;
  else if (right == R_RECEIVE) {
    e->recv = true;
    // Incoming MOVE_RECEIVE and PORT_DESTROYED transfers preserve delivery even at or
    // above kMaxTaskRecvPorts; set_recv_task still counts them so local allocations stay blocked.
    set_recv_task(p, t);
    hook_on_arrival(p, id, t, n);
    if (p.kind == Kind::kTimer && t == g_task) track_timer(id);
    ILOG(kLoad, "ipc: receive right of port %u arrives in task %d (pid %d) as %#x (queued %u)", id, t,
         g->tasks[t].pid, n, p.count);
  }
  return n;
}
uint32_t insert(uint32_t id, uint8_t right) { return insert_in(g_task, id, right); }

// Returns the previous notification send-once right into the caller's namespace without
// aborting when the name table is full (dead or null previous rights need no slot).
bool try_insert_notify_prev(NotifyRef prev, uint32_t* out) {
  if (!prev) {
    *out = 0;
    return true;
  }
  if (!notify_alive(prev)) {
    *out = kDead;
    return true;
  }
  uint32_t n = try_alloc_name_in(g_task);
  if (!n) return false;
  Entry* e = entry(n);
  e->port = prev.port;
  e->port_gen = prev.gen;
  e->sonce = 1;
  *out = n;
  return true;
}

uint8_t result_type(uint32_t disposition) {
  switch (disposition) {
    case 16: return R_RECEIVE;
    case 18: case 21: return R_SEND_ONCE;
    default: return R_SEND;
  }
}

// Takes a right out of task t's space for a message.
bool copyin_in(int t, uint32_t name, uint32_t disposition, uint32_t* id_out, uint8_t* right_out) {
  *id_out = 0;
  *right_out = R_NONE;
  if (!name) return true;
  if (name == kDead) { *id_out = kDead; return true; }
  Entry* e = entry_in(t, name);
  if (!e) return false;
  if (e->dead_urefs) {
    *id_out = kDead;
    if (disposition == 17 || disposition == 18) { if (--e->dead_urefs == 0) free_name_in(t, name); }
    return true;
  }
  uint32_t id = e->port;
  Port& p = g->ports[id];
  switch (disposition) {
    case 16:  // MOVE_RECEIVE
      if (!e->recv) return false;
      e->recv = false;
      ILOG(kLoad, "ipc: receive right of port %u leaves task %d (name %#x)", id, p.recv_task, name);
      // Set membership belongs to the space the right leaves (XNU's ipc_port_clear_receiver
      // takes the port out of its sets): no set there may take the port's messages any more.
      // A thread there blocked on the port wakes to find it is no longer its receiver
      // (MACH_RCV_PORT_CHANGED). The receive hook stays: the watcher passes it over while the
      // port's receiver is another task's (watch_main), and the knote behind it works again
      // if the right comes back under the knote's name (hook_on_arrival).
      leave_sets(id);
      set_recv_task(p, -1);
      p.recv_moves++;
      wake_receivers(id);
      if (!e->send_urefs && !e->sonce) free_name_in(t, name);
      *right_out = R_RECEIVE;
      break;
    case 17:  // MOVE_SEND
      if (!e->send_urefs) return false;
      if (e->send_urefs == 1 && p.kind == Kind::kKobj && p.kobj == mig::Kobj::kTask &&
          p.kobj_data == static_cast<uint64_t>(t)) {
        // The task's own port is pinned, as XNU pins task self: its last reference moves as
        // a copy, and the name stays (tests/abi/taskselfrefs.c). Chromium's helpers
        // send mach_task_self() with MOVE_SEND; losing the name, every later MIG call to it
        // failed with MACH_SEND_INVALID_DEST and they ended at their first shared memory.
        p.srights++;
      } else if (--e->send_urefs == 0 && !e->recv && !e->sonce) {
        free_name_in(t, name);
      }
      *right_out = R_SEND;
      break;
    case 18:  // MOVE_SEND_ONCE
      if (!e->sonce) return false;
      if (!e->recv && !e->send_urefs && !port_alive(id, e->port_gen)) {
        if (--e->sonce == 0) free_name_in(t, name);
        *id_out = kDead;
        return true;
      }
      if (--e->sonce == 0 && !e->recv && !e->send_urefs) free_name_in(t, name);
      *right_out = R_SEND_ONCE;
      break;
    case 19:  // COPY_SEND
      if (!e->send_urefs && p.kind != Kind::kKobj) return false;
      p.srights++;
      *right_out = R_SEND;
      break;
    case 20:  // MAKE_SEND
      if (!e->recv && p.kind != Kind::kKobj) return false;
      p.srights++;
      p.mscount++;
      *right_out = R_SEND;
      break;
    case 21:  // MAKE_SEND_ONCE
      if (!e->recv && p.kind != Kind::kKobj) return false;
      *right_out = R_SEND_ONCE;
      break;
    default:
      return false;
  }
  *id_out = id;
  return true;
}
bool copyin(uint32_t name, uint32_t disposition, uint32_t* id_out, uint8_t* right_out) {
  return copyin_in(g_task, name, disposition, id_out, right_out);
}

uint32_t trailer_size(uint64_t options) {
  static const uint32_t kSizes[8] = {8, 12, 20, 52, 60, 68, 68, 68};
  return kSizes[(options >> 24) & 7];
}

uint32_t desc_size(uint8_t type) { return type == 0 ? 12 : 16; }

// XNU osfmk/ipc/ipc_policy.h, IPC_KMSG_MAX_BODY_SPACE, with the
// 68-byte maximum Mach trailer on arm64 (osfmk/mach/message.h).
constexpr uint32_t kMaxSendSize = 48u * 1024 * 1024 - 68;

// The most ports one message may carry, in port, guarded-port and out-of-line port descriptors together.
constexpr uint64_t kMaxMsgPorts = 16383;

uint32_t msg_size(const Msg* m) {
  uint32_t s = 24 + m->body_len;
  if (m->bits & 0x80000000u) {
    s += 4;
    for (uint32_t i = 0; i < m->ndesc; ++i) s += desc_size(m->descs[i].type);
  }
  return s;
}

// OOL ranges to deallocate in the sender's address space after g->lock is released.
struct DeallocList {
  struct Range { uint64_t addr, size; };
  static constexpr int kInline = 16;
  Range items[kInline];
  int n = 0;
  std::vector<Range> extra;
  void add(uint64_t addr, uint64_t size) {
    if (n < kInline) items[n++] = {addr, size};
    else extra.push_back({addr, size});
  }
  void run() {
    for (int i = 0; i < n; ++i) vm::deallocate(items[i].addr, items[i].size);
    for (const auto& r : extra) vm::deallocate(r.addr, r.size);
    n = 0;
    extra.clear();
  }
};

enum class Sender { kTask, kKernel };

uint64_t copyin_msg(const uint8_t* buf, uint32_t size, uint32_t bits, uint32_t local, uint32_t id,
                    Sender sender, Msg** out, DeallocList* deallocs = nullptr) {
  Msg* m = shm::make<Msg>();
  m->bits = bits & 0x80000000u;
  m->id = id;
  // Kernel replies and notifications have a fixed audit token. Avoid taking the
  // audit session lock under the IPC lock for a sender we would discard.
  if (sender == Sender::kKernel) {
    m->sender_pid = 0;
    m->sender_uid = m->sender_gid = 0;
    m->sender_ruid = m->sender_rgid = 0;
    m->sender_auid = -1;
    m->sender_asid = 100000;
  } else {
    m->sender_pid = g->tasks[g_task].pid;
    m->sender_uid = proc::cred().euid;
    m->sender_gid = proc::cred().egid;
    m->sender_ruid = proc::cred().ruid;
    m->sender_rgid = proc::cred().rgid;
    m->sender_asid = proc::asid();
    m->sender_auid = trap::audit_auid_of(m->sender_asid);
  }
  uint32_t local_disp = (bits >> 8) & 0x1F;
  if (local && !copyin(local, local_disp, &m->reply_port, &m->reply_right)) {
    shm::free(m);
    return MACH_SEND_INVALID_RIGHT;
  }
  if (local && m->reply_right == R_NONE) m->reply_right = result_type(local_disp);
  const uint8_t* p = buf + 24;
  const uint8_t* end = buf + size;
  if (bits & 0x80000000u) {
    // The descriptor count and every descriptor are checked against the bytes actually sent
    // before any of them is read for its contents or any right is taken.
    if (size < 28) {
      destroy_msg(m);
      return MACH_SEND_MSG_TOO_SMALL;
    }
    uint32_t count;
    memcpy(&count, p, 4);
    p += 4;
    if (count > (size - 28) / 12) {
      destroy_msg(m);
      return MACH_SEND_MSG_TOO_SMALL;
    }
    // The IPC lock does not protect the sender's bytes. Use the same snapshot
    // for both passes, without copying a potentially large inline body.
    // Grow only as far as validation reaches, even for a huge declared count.
    struct WireDesc { uint8_t bytes[16]; };
    WireDesc small[4];
    std::vector<WireDesc> extra;
    {
      uint64_t ports = 0;
      for (uint32_t i = 0; i < count; ++i) {
        if (end - p < 12) {
          destroy_msg(m);
          return MACH_SEND_MSG_TOO_SMALL;
        }
        uint8_t* q = i < 4 ? small[i].bytes : extra.emplace_back().bytes;
        memcpy(q, p, 12);
        const uint8_t type = q[11];
        if (type > 4) {
          destroy_msg(m);
          return MACH_SEND_INVALID_TYPE;
        }
        if (end - p < static_cast<ptrdiff_t>(desc_size(type))) {
          destroy_msg(m);
          return MACH_SEND_MSG_TOO_SMALL;
        }
        if (type != 0) memcpy(q + 12, p + 12, 4);
        if (type >= 1 && type <= 3 && q[9] > 1) {  // physical (0) or virtual (1)
          destroy_msg(m);
          return MACH_SEND_INVALID_TYPE;
        }
        if (type == 0 || type == 4) {
          ++ports;
        } else if (type == 2) {
          uint32_t cnt;
          memcpy(&cnt, q + 12, 4);
          ports += cnt;
        }
        if (ports > kMaxMsgPorts) {
          destroy_msg(m);
          return MACH_SEND_TOO_LARGE;
        }
        p += desc_size(type);
      }
    }
    m->descs = shm::make<Desc>(count ? count : 1);
    for (uint32_t i = 0; i < count; ++i) {
      Desc& d = m->descs[i];
      const uint8_t* raw = i < 4 ? small[i].bytes : extra[i - 4].bytes;
      d.type = raw[11];
      if (d.type == 0) {
        uint32_t name;
        memcpy(&name, raw, 4);
        if (!copyin(name, raw[10], &d.port, &d.right)) {
          m->ndesc = i;
          destroy_msg(m);
          return MACH_SEND_INVALID_RIGHT;
        }
        if (d.right == R_NONE) d.right = result_type(raw[10]);
      } else if (d.type == 4) {
        uint32_t name;
        memcpy(&d.guard_ctx, raw, 8);
        memcpy(&d.guard_flags, raw + 8, 2);
        memcpy(&name, raw + 12, 4);
        if (!copyin(name, raw[10], &d.port, &d.right)) {
          m->ndesc = i;
          destroy_msg(m);
          return MACH_SEND_INVALID_RIGHT;
        }
        if (d.right == R_NONE) d.right = result_type(raw[10]);
      } else if (d.type == 1 || d.type == 3) {
        uint64_t addr;
        uint32_t sz;
        memcpy(&addr, raw, 8);
        memcpy(&sz, raw + 12, 4);
        d.dealloc = raw[8];
        d.copy = raw[9];
        d.size = sz;
        if (sz) {
          d.data = static_cast<uint8_t*>(shm::alloc_raw(sz));
          memcpy(d.data, reinterpret_cast<void*>(addr), sz);
          if (d.dealloc) {
            if (deallocs) deallocs->add(addr, sz);
            else vm::deallocate(addr, sz);
          }
        }
      } else if (d.type == 2) {
        uint64_t addr;
        uint32_t cnt;
        memcpy(&addr, raw, 8);
        memcpy(&cnt, raw + 12, 4);
        d.dealloc = raw[8];
        d.count = cnt;
        d.ports = shm::make<uint32_t>(cnt ? cnt : 1);
        d.rights = shm::make<uint8_t>(cnt ? cnt : 1);
        const uint32_t* nm = reinterpret_cast<const uint32_t*>(addr);
        for (uint32_t k = 0; k < cnt; ++k) {
          if (!copyin(nm[k], raw[10], &d.ports[k], &d.rights[k])) {
            // The names before this one were taken: they go with the message.
            d.count = k;
            m->ndesc = i + 1;
            destroy_msg(m);
            return MACH_SEND_INVALID_RIGHT;
          }
          if (d.rights[k] == R_NONE) d.rights[k] = result_type(raw[10]);
        }
        if (d.dealloc && cnt) {
          if (deallocs) deallocs->add(addr, cnt * 4ull);
          else vm::deallocate(addr, cnt * 4ull);
        }
      } else {
        m->ndesc = i;
        destroy_msg(m);
        return MACH_SEND_INVALID_DATA;
      }
      m->ndesc = i + 1;
    }
  }
  if (p > end) {
    destroy_msg(m);
    return MACH_SEND_INVALID_DATA;
  }
  if (p != end) {
    m->init_body(static_cast<uint32_t>(end - p));
    memcpy(m->body, p, m->body_len);
  }
  *out = m;
  return MACH_MSG_SUCCESS;
}

// Frees message arena buffers once all carried port rights have been transferred out
// (runs outside g->lock so shm::free / madvise(MADV_REMOVE) never stall global IPC).
void free_msg_storage(Msg* m) {
  if (!m) return;
  for (uint32_t i = 0; i < m->ndesc; ++i) {
    Desc& d = m->descs[i];
    if (d.data) shm::free(d.data);
    if (d.ports) {
      shm::free(d.ports);
      shm::free(d.rights);
    }
  }
  if (m->descs) shm::free(m->descs);
  m->free_body();
  shm::free(m);
}

struct CopyoutMeta {
  uint32_t size;
  uint32_t reply_name;
  uint32_t local_name;
  uint32_t seqno;
  uint64_t context;
  uint64_t io_interest;  // the notifier this registration reply hands over (activate_io_interest)
};

// The registration reply of a notifier is in its client's buffer: the callbacks may go out,
// the change held until then first. Earlier, a thread listening on the wake port could get
// a callback while the registering thread had no notifier yet.
void activate_io_interest(uint64_t key) {
  const uint32_t id = port_for_key(key);
  if (!id) return;
  Port& notifier = g->ports[id];
  notifier.interest_active = true;
  if (Msg* pending = notifier.interest_pending) {
    notifier.interest_pending = nullptr;
    if (const uint32_t wake = port_for_key(notifier.interest_wake)) {
      notifier.interest_queued = true;
      enqueue(wake, pending);
    } else {
      destroy_msg(pending);
    }
  }
}

// Phase 1 of copyout (under g->lock): transfer carried port rights into this task's space
// and snapshot port metadata. Repurposes d.port / d.ports[k] to hold receiver names.
CopyoutMeta prepare_copyout_msg(Msg* m, uint32_t dest_id) {
  CopyoutMeta meta{};
  if (m->io_notifier) {
    // Queued messages must not keep a released registration alive. IOKit checks
    // for an outstanding user reference before invoking the callback.
    const uint32_t id = port_for_key(m->io_notifier);
    if (id) {
      g->ports[id].srights++;
      g->ports[id].interest_queued = false;  // read: the next change sends another
    }
    m->reply_port = id ? id : kDead;
    m->reply_right = R_SEND;
  }
  meta.reply_name = insert(m->reply_port, m->reply_right);
  m->reply_port = 0;
  Port& dp = g->ports[dest_id];
  uint32_t idx = rev(g_task)[dest_id];
  meta.local_name = idx ? name_of(idx) : 0;
  meta.seqno = dp.seqno++;
  meta.context = dp.context;
  if (m->bits & 0x80000000u) {
    for (uint32_t i = 0; i < m->ndesc; ++i) {
      Desc& d = m->descs[i];
      if (d.type == 0 || d.type == 4) {
        const uint32_t id = d.port;
        if (m->starts_io_interest) meta.io_interest = port_key(id);
        d.port = insert(id, d.right);
      } else if (d.type == 2) {
        for (uint32_t k = 0; k < d.count; ++k) d.ports[k] = insert(d.ports[k], d.rights[k]);
      }
    }
  }
  if (uint32_t dport = m->dest_send_port) {
    m->dest_send_port = 0;
    drop_send(dport);
  }
  return meta;
}

// Phase 2 of copyout (outside g->lock): write header/descriptors/body/trailer into guest
// buffer, map/copy OOL buffers, and free arena storage.
void finish_copyout_msg(Msg* m, const CopyoutMeta& meta, uint8_t* out, uint64_t options) {
  uint32_t bits = m->bits | (static_cast<uint32_t>(m->dest_right) << 8) |
                  (meta.reply_name ? m->reply_right : 0);
  uint32_t h[6] = {bits, meta.size, meta.reply_name, meta.local_name, 0, m->id};
  memcpy(out, h, 24);
  uint8_t* p = out + 24;
  if (m->bits & 0x80000000u) {
    memcpy(p, &m->ndesc, 4);
    p += 4;
    for (uint32_t i = 0; i < m->ndesc; ++i) {
      Desc& d = m->descs[i];
      uint8_t raw[16] = {};
      if (d.type == 0 || d.type == 4) {
        uint32_t name = d.port;
        if (d.type == 0) {
          memcpy(raw, &name, 4);
          raw[10] = d.right;
        } else {
          memcpy(raw, &d.guard_ctx, 8);
          memcpy(raw + 8, &d.guard_flags, 2);
          raw[10] = d.right;
          raw[11] = 4;
          memcpy(raw + 12, &name, 4);
        }
      } else if (d.type == 1 || d.type == 3) {
        uint64_t addr = 0;
        if (d.size) {
          if (vm::map_anon(&addr, d.size, 0, 1, 3) == 0) memobj::note_region(addr, d.size);
          memcpy(reinterpret_cast<void*>(addr), d.data, d.size);
        }
        uint32_t sz = static_cast<uint32_t>(d.size);
        memcpy(raw, &addr, 8);
        raw[8] = d.copy == 1;  // deallocate: a virtual copy belongs to the receiver
        raw[9] = d.copy;
        raw[11] = d.type;
        memcpy(raw + 12, &sz, 4);
      } else if (d.type == 2) {
        uint64_t addr = 0;
        if (d.count) {
          vm::map_anon(&addr, d.count * 4ull, 0, 1, 3);
          memcpy(reinterpret_cast<void*>(addr), d.ports, d.count * 4ull);
        }
        memcpy(raw, &addr, 8);
        raw[10] = d.count ? d.rights[0] : static_cast<uint8_t>(R_SEND);
        raw[11] = 2;
        memcpy(raw + 12, &d.count, 4);
      }
      memcpy(p, raw, desc_size(d.type));
      p += desc_size(d.type);
    }
  }
  if (m->body_len) memcpy(p, m->body, m->body_len);
  uint8_t tr[68] = {};
  uint32_t tsize = trailer_size(options);
  memcpy(tr + 4, &tsize, 4);
  memcpy(tr + 8, &meta.seqno, 4);
  int32_t euid = static_cast<int32_t>(m->sender_uid), egid = static_cast<int32_t>(m->sender_gid);
  int32_t ruid = static_cast<int32_t>(m->sender_ruid), rgid = static_cast<int32_t>(m->sender_rgid);
  int32_t asid = m->sender_asid ? m->sender_asid : 100000;
  int32_t audit[8] = {m->sender_auid, euid, egid, ruid, rgid, m->sender_pid, asid, 1};
  memcpy(tr + 20, audit, 32);
  memcpy(tr + 52, &meta.context, 8);
  memcpy(out + meta.size, tr, tsize);
  if (log_on(Log::kTrap)) {
    char hex[3 * 96 + 1] = {};
    uint32_t nshow = meta.size < 96 ? meta.size : 96;
    for (uint32_t i = 0; i < nshow; ++i) snprintf(hex + 3 * i, 4, "%02x ", out[i]);
    logf("  rcv id %u size %u: %s", m->id, meta.size, hex);
    // XPC errors: the keys with their values (type word + value) in hex.
    if (m->body && m->body_len > 16) {
      const char* key = "ErrorPOSIXErrno";
      for (uint32_t i = 0; i + 15 + 24 < m->body_len; ++i) {
        if (memcmp(m->body + i, "Error", 5) != 0) continue;
        char h[200];
        int k = 0;
        const uint8_t* q = m->body + i;
        uint32_t j = 0;
        while (j < 40 && q[j] >= 0x20 && q[j] < 0x7f) h[k++] = static_cast<char>(q[j++]);
        h[k++] = ' ';
        j = (j + 4) & ~3u;
        for (uint32_t z = 0; z < 16 && i + j + z < m->body_len; ++z) k += snprintf(h + k, sizeof h - k, "%02x", q[j + z]);
        h[k] = 0;
        logf("    xpc %s", h);
        i += 5;
      }
      (void)key;
    }
  }
  free_msg_storage(m);
}

uint32_t ready_port(uint32_t name, bool* bad) {
  *bad = false;
  Entry* e = entry(name);
  if (!e) { *bad = true; return 0; }
  if (e->pset) {
    // Only a member whose receive right is in the set's own space: a receive right that has
    // left takes its set membership with it (copyin), this is the guard behind that.
    Port& s = g->ports[e->port];
    for (SetLink* l = s.ready_head; l; l = l->ready_next) {
      const Port& m = g->ports[l->port];
      if (m.head && m.recv_task == s.recv_task) return l->port;
    }
    return 0;
  }
  if (!e->recv) { *bad = true; return 0; }
  return g->ports[e->port].head ? e->port : 0;
}

uint64_t receive(uint32_t name, uint64_t options, uint8_t* buf, uint32_t cap, int64_t timeout_ms,
                 uint32_t* out_size, uint32_t* out_member = nullptr, bool* out_more = nullptr) {
  struct timespec deadline{};
  if (timeout_ms > 0) {
    clock_gettime(CLOCK_MONOTONIC, &deadline);
    deadline.tv_sec += timeout_ms / 1000;
    deadline.tv_nsec += (timeout_ms % 1000) * 1000000;
    if (deadline.tv_nsec >= 1000000000) { deadline.tv_sec++; deadline.tv_nsec -= 1000000000; }
  }
  // The port (or set) this receiver went to sleep on, once it has: when the name no longer
  // holds its receive right (moved away, destroyed, or the name freed and taken by another
  // port meanwhile), or the right has left since, even if it is back under the same name by
  // now, the receive ends with MACH_RCV_PORT_CHANGED, as XNU's does.
  uint32_t slept_on = 0, slept_gen = 0, slept_moves = 0;
  while (true) {
    // thread_terminate has interrupted the wait (kTerminateSignal): the thread ends without
    // taking a message, which stays for another receiver, as XNU's aborted wait leaves it.
    if (thread_ending()) {
      if (out_more) *out_more = false;
      return MACH_RCV_INTERRUPTED;
    }
    uint32_t seq = 0;
    Port* waitp_ptr = nullptr;
    Msg* got = nullptr;
    CopyoutMeta meta{};
    {
      IpcHold h;
      if (slept_on) {
        const Entry* se = entry(name);
        const Port& sp = g->ports[slept_on];
        if (!se || se->port != slept_on || !(se->recv || se->pset) || !sp.used || sp.gen != slept_gen ||
            sp.recv_moves != slept_moves) {
          if (out_more) *out_more = false;
          return MACH_RCV_PORT_CHANGED;
        }
      }
      bool bad;
      uint32_t id = ready_port(name, &bad);
      if (bad) {
        if (out_more) *out_more = false;
        return MACH_RCV_INVALID_NAME;
      }
      Entry* e = entry(name);
      Port& waitp = g->ports[e->port];
      if (id) {
        Port& p = g->ports[id];
        Msg* m = p.head;
        const uint32_t msg_bytes = msg_size(m);
        const uint32_t need = msg_bytes + trailer_size(options);
        if (out_member) {
          uint32_t idx = rev(g_task)[id];
          *out_member = idx ? name_of(idx) : name;
        }
        if (need > cap) {
          if (options & 0x4 /*MACH_RCV_LARGE*/) {
            // The message stays queued. The header gets the size to come back with
            // (trailer included) and, with MACH_RCV_LARGE_IDENTITY, the name of the
            // port it waits on: a receiver on a port set retries on that port.
            if (cap >= 8) memcpy(buf + 4, &need, 4);
            if ((options & 0x8) && cap >= 16) {
              uint32_t idx = rev(g_task)[id];
              uint32_t on = idx ? name_of(idx) : 0;
              memcpy(buf + 12, &on, 4);
            }
            *out_size = need;
            if (out_more) *out_more = true;
            return MACH_RCV_TOO_LARGE;
          }
          p.head = m->next;
          if (!p.head) p.tail = nullptr;
          --p.count;
          if (!p.head) port_clear_ready(p);
          destroy_msg(m);
          if (out_more) *out_more = e->pset ? (waitp.ready_head != nullptr) : (p.head != nullptr);
          return MACH_RCV_TOO_LARGE;
        }
        p.head = m->next;
        if (!p.head) p.tail = nullptr;
        --p.count;
        if (!p.head) port_clear_ready(p);
        meta = prepare_copyout_msg(m, id);
        meta.size = msg_bytes;
        *out_size = meta.size;
        got = m;
        if (out_more) *out_more = e->pset ? (waitp.ready_head != nullptr) : (p.head != nullptr);
      } else {
        if (out_more) *out_more = false;
        if (!waitp.alive && !e->pset) return MACH_RCV_PORT_DIED;
        if (timeout_ms == 0) return MACH_RCV_TIMED_OUT;
        waitp_ptr = &waitp;
        slept_on = e->port;
        slept_gen = waitp.gen;
        slept_moves = waitp.recv_moves;
        seq = waitp.seq.load(std::memory_order_relaxed);
        waitp.waiters.fetch_add(1, std::memory_order_relaxed);
      }
    }
    if (got) {
      finish_copyout_msg(got, meta, buf, options);
      if (meta.io_interest) {
        IpcHold h;
        activate_io_interest(meta.io_interest);
      }
      return MACH_MSG_SUCCESS;
    }
    int64_t left = -1;
    if (timeout_ms > 0) {
      struct timespec now;
      clock_gettime(CLOCK_MONOTONIC, &now);
      left = (deadline.tv_sec - now.tv_sec) * 1000000000ll + (deadline.tv_nsec - now.tv_nsec);
      if (left <= 0) {
        waitp_ptr->waiters.fetch_sub(1, std::memory_order_relaxed);
        if (out_more) *out_more = false;
        return MACH_RCV_TIMED_OUT;
      }
    }
    shm::wait(&waitp_ptr->seq, seq, left);
    waitp_ptr->waiters.fetch_sub(1, std::memory_order_relaxed);
  }
}

// ---- per-process helper threads ---------------------------------------------------------
// Started lazily in each process (threads do not survive fork).

void futex_private_wait(std::atomic<uint32_t>* w, uint32_t v, const struct timespec* ts) {
  threads::BlockingGuard bg;
  futex_call(w, FUTEX_WAIT_PRIVATE, static_cast<int>(v), ts);
}
void futex_private_wake(std::atomic<uint32_t>* w) { futex_call(w, FUTEX_WAKE_PRIVATE, 1); }

bool g_timer_started = false;
uint64_t g_timer_next_deadline = UINT64_MAX;
uint64_t g_timer_wake_mono_ns = UINT64_MAX;
std::atomic<uint32_t> g_timer_seq{0};

uint64_t mono_now_ns() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

uint64_t abs_to_ns(uint64_t ticks) {
  return static_cast<uint64_t>((static_cast<__uint128_t>(ticks) * commpage::kTimebaseNumer) /
                               commpage::kTimebaseDenom);
}

uint64_t saturating_add(uint64_t a, uint64_t b) {
  return b > UINT64_MAX - a ? UINT64_MAX : a + b;
}
// Whether port `id` is still a timer of this task; fires it, or lowers `next` to its
// deadline, if it is armed.
bool timer_look(uint32_t id, uint64_t now, uint64_t* next) {
  Port& p = g->ports[id];
  if (!p.used || p.kind != Kind::kTimer || p.recv_task != g_task) return false;
  if (!p.armed) return true;
  if (p.deadline <= now) {
    p.armed = false;
    Msg* m = shm::make<Msg>();
    // mk_timer_expire_msg_t: header + 3 x uint64, zeroed by shm::make above.
    static_assert(sizeof(Msg::small_body) >= 24);
    m->init_body(24);
    m->dest_right = R_SEND;
    enqueue(id, m);
  } else if (p.deadline < *next) {
    *next = p.deadline;
  }
  return true;
}
std::atomic<bool> g_watch_started{false};
std::atomic<ReadyHook> g_hook{nullptr};
std::atomic<ReadyBatchHook> g_batch_hook{nullptr};

void* timer_main(void*) {
  while (true) {
    uint32_t seq = g_timer_seq.load(std::memory_order_acquire);
    uint64_t next = UINT64_MAX;
    uint64_t ns = 0;
    bool has_next = false;
    {
      IpcHold h;
      uint64_t now = commpage::absolute_time();
      const bool rebuild = g_ntimers == kRebuildTimers;
      if (rebuild) g_timers_by_id = true;
      const uint32_t count = rebuild ? g->port_hi - 1 : g_ntimers;
      uint32_t kept = 0;
      for (uint32_t k = 0; k < count; ++k) {
        const uint32_t id = rebuild ? k + 1 : g_timers[k];
        if (!timer_look(id, now, &next)) continue;
        if (kept < kTimerList) g_timers[kept] = id;
        ++kept;
      }
      g_ntimers = kept > kTimerList ? kRebuildTimers : kept;
      g_timer_next_deadline = next;
      if (next != UINT64_MAX) {
        has_next = true;
        ns = next > now ? abs_to_ns(next - now) : 0;
        g_timer_wake_mono_ns = saturating_add(mono_now_ns(), ns);
      } else {
        g_timer_wake_mono_ns = UINT64_MAX;
      }
    }
    struct timespec ts, *tp = nullptr;
    if (has_next) {
      // The scan above (the whole port table on overflow) or preemption may have taken
      // time: sleep only for what is left now, and look again at once if nothing is.
      uint64_t now = commpage::absolute_time();
      if (next <= now) continue;
      ns = abs_to_ns(next - now);
      ts = {static_cast<time_t>(ns / 1000000000), static_cast<long>(ns % 1000000000)};
      tp = &ts;
    }
    futex_private_wait(&g_timer_seq, seq, tp);
  }
  return nullptr;
}

void kick_timer() {
  if (!g_timer_started) {
    g_timer_started = true;
    pthread_t t;
    create_host_thread(&t, nullptr, timer_main, nullptr);
  }
  g_timer_seq.fetch_add(1);
  futex_private_wake(&g_timer_seq);
}

// Delivers this task's port notifications, including remote fileport releases
// for a process which may never use a kqueue.
void* watch_main(void*) {
  Task& t = g->tasks[g_task];
  while (true) {
    uint64_t batch[32];
    int nbatch = 0;
    std::vector<uint64_t> overflow;
    uint32_t seq = 0;
    bool sleep_now = false;
    bool collect = false;
    {
      IpcHold h;
      collect = t.fileports_pending;
      t.fileports_pending = false;
      if (t.ring_overflow) {
        t.ring_overflow = false;
        for (uint32_t id = 1; id < g->port_hi; ++id) {
          const Port& p = g->ports[id];
          if (p.used && p.hook_task == g_task && (p.kind == Kind::kSet || (p.head && p.recv_task == g_task)))
            overflow.push_back(p.hook_cookie);
        }
      }
      while (nbatch < 32 && t.ring_head != t.ring_tail) {
        uint32_t id = t.ring[t.ring_head];
        t.ring_head = (t.ring_head + 1) % kRing;
        Port& p = g->ports[id];
        // A queued port id can outlive the hook that posted it.
        if (p.used && p.hook_task == g_task && p.hook_posted) {
          p.hook_posted = false;
          // A port whose receive right has left this task (in a message, or extracted by
          // another task) is not this task's kevent's to hear of.
          if (p.kind == Kind::kSet || p.recv_task == g_task) batch[nbatch++] = p.hook_cookie;
        }
      }
      if (overflow.empty() && nbatch == 0 && t.ring_head == t.ring_tail && !t.ring_overflow) {
        seq = t.events.load(std::memory_order_relaxed);
        t.waiters.fetch_add(1, std::memory_order_relaxed);
        sleep_now = true;
      }
    }
    if (collect) fileport::collect();
    ReadyBatchHook batch_hook = g_batch_hook.load(std::memory_order_acquire);
    if (batch_hook) {
      if (!overflow.empty()) batch_hook(overflow.data(), static_cast<int>(overflow.size()));
      if (nbatch > 0) batch_hook(batch, nbatch);
    } else if (ReadyHook hook = g_hook.load(std::memory_order_acquire)) {
      for (uint64_t c : overflow) hook(c);
      for (int i = 0; i < nbatch; ++i) hook(batch[i]);
    }
    if (sleep_now) {
      shm::wait(&t.events, seq, -1);
      t.waiters.fetch_sub(1, std::memory_order_relaxed);
    }
  }
  return nullptr;
}

bool start_watch() {
  if (g_watch_started) return true;
  IpcHold h;
  if (g_watch_started) return true;
  pthread_t th;
  if (create_host_thread(&th, nullptr, watch_main, nullptr)) return false;
  pthread_detach(th);
  g_watch_started = true;
  return true;
}

int new_task(int32_t pid) {
  for (int t = 0; t < kMaxTasks; ++t) {
    Task& tk = g->tasks[t];
    if (tk.used) continue;
    // Fresh slots come zero-initialized from memfd; reused slots were cleared by
    // task_destroy(), so only reclaim memfd pages if the prior task grew very large.
    if (tk.ever_used && tk.name_hi > 4096) {
      shm::zero(names(t), sizeof(Entry) * tk.name_hi);
    }
    memset(static_cast<void*>(&tk), 0, sizeof tk);
    tk.used = true;
    tk.ever_used = true;
    tk.pid = pid;
    tk.name_next = 0x10;
    tk.name_hi = 0x10;
    if (static_cast<uint32_t>(t + 1) > g->task_hi) g->task_hi = static_cast<uint32_t>(t + 1);
    // Fixed names: task, host, host_priv, clock.
    tk.task_port = alloc_port(Kind::kKobj);
    g->ports[tk.task_port].kobj = mig::Kobj::kTask;
    g->ports[tk.task_port].kobj_data = static_cast<uint64_t>(t);
    tk.task_name_port = alloc_port(Kind::kKobj);
    g->ports[tk.task_name_port].kobj = mig::Kobj::kTaskName;
    g->ports[tk.task_name_port].kobj_data = static_cast<uint64_t>(t);
    struct { uint32_t name, id; } fixed[] = {{kTaskName, tk.task_port}, {kHostName, g->host_port},
                                             {kHostPrivName, g->host_priv_port}, {kClockName, g->clock_port}};
    for (auto& f : fixed) {
      alloc_name_in(t, f.name);
      Entry* e = entry_in(t, f.name);
      e->port = f.id;
      e->port_gen = g->ports[f.id].gen;
      e->send_urefs = 1;
      set_rev(t, f.id, index_of(f.name));
      g->ports[f.id].srights++;
    }
    return t;
  }
  return -1;
}

}  // namespace

// ---- public -------------------------------------------------------------------------------

void init(int32_t pid) {
  g = shm::make<Ipc>();
  g_names_all = shm::make<Entry>(static_cast<size_t>(kMaxTasks) * kMaxNames);
  g_rev_all = shm::make<uint32_t>(static_cast<size_t>(kMaxTasks) * kMaxPorts);
  g->port_hi = 1;
  g->port_free_head = 0;
  g->port_free_tail = 0;
  struct { uint32_t* slot; mig::Kobj kind; } globals[] = {
      {&g->host_port, mig::Kobj::kHost}, {&g->host_priv_port, mig::Kobj::kHostPriv},
      {&g->clock_port, mig::Kobj::kClock}};
  for (auto& x : globals) {
    *x.slot = alloc_port(Kind::kKobj);
    g->ports[*x.slot].kobj = x.kind;
  }
  IpcHold h;
  g_task = new_task(pid);
}

int current_task() { return g_task; }

int watch_fileports() { return start_watch() ? g_task : -1; }

void notify_fileport_drop(int task) {
  IpcHold h;
  Task& t = g->tasks[task];
  if (!t.used || t.fileports_pending) return;
  t.fileports_pending = true;
  wake_watch(t);
}

int task_create_for_spawn(int32_t pid, int parent, bool inherit_vm) {
  IpcHold h;
  int t = new_task(pid);
  if (t < 0) return -1;
  if (parent >= 0 && parent < kMaxTasks)
    memcpy(g->tasks[t].comm, g->tasks[parent].comm, sizeof g->tasks[t].comm);
  // Special and registered ports are inherited: each copy holds a send right.
  for (int i = 0; i < 3; ++i) {
    uint32_t id = g->tasks[parent].registered[i];
    if (id && id != kDead && g->ports[id].alive) {
      g->tasks[t].registered[i] = id;
      g->ports[id].srights++;
    }
  }
  for (int i = 0; i < 16; ++i) {
    uint64_t key = g->tasks[parent].special[i];
    if (uint32_t id = port_for_key(key)) {
      g->tasks[t].special[i] = key;
      g->ports[id].srights++;
    }
  }
  if (inherit_vm) {
    g->tasks[t].reclaim_addr = g->tasks[parent].reclaim_addr;
    g->tasks[t].reclaim_size = g->tasks[parent].reclaim_size;
  }
  return t;
}

void become_task(int t) {
  // In a new process (after fork): this process is task t; helper threads restart.
  g_task = t;
  g_wakes = nullptr;
  g_gone_handles = nullptr;
  g_timer_started = false;
  g_timer_next_deadline = UINT64_MAX;
  g_timer_wake_mono_ns = UINT64_MAX;
  g_watch_started = false;
  g_ntimers = 0;
  g_timers_by_id = false;
}

void task_destroy(int t, int32_t pid) {
  IpcHold h;
  if (t < 0 || t >= kMaxTasks) return;
  Task& tk = g->tasks[t];
  if (!tk.used || tk.pid != pid) return;
  Entry* tbl = names(t);
  uint32_t hi = tk.name_hi;
  if (hi > kMaxNames) hi = kMaxNames;
  for (uint32_t i = 0x10; i < hi; ++i) {
    Entry& e = tbl[i];
    if (!e.used) continue;
    uint32_t ep = e.port;
    uint32_t ep_gen = e.port_gen;
    bool was_pset = e.pset;
    bool was_recv = e.recv;
    uint32_t send_urefs = e.send_urefs;
    uint32_t sonce = e.sonce;
    NotifyRef dn = e.dn_notify;
    detach_dn_notify(t, i, e);
    clear_rev(t, ep, i);
    e = {};
    if (was_pset) {
      destroy_set(ep, false);
    } else {
      if (was_recv && port_alive(ep, ep_gen)) kill_port(ep, false);
      // If a port-destroyed notification kept the port alive, still drop this task's send rights.
      if (send_urefs && port_alive(ep, ep_gen)) {
        for (uint32_t k = 0; k < send_urefs; ++k) drop_send(ep);
      }
    }
    if (sonce && port_alive(ep, ep_gen))
      for (uint32_t k = 0; k < sonce; ++k) notify_send_once(ep);
    if (notify_alive(dn) && g->ports[dn.port].recv_task != t)
      notify(dn, 65 /*MACH_NOTIFY_PORT_DELETED*/, name_of(i));
  }
  for (uint32_t i = 0; i < 0x10; ++i) {
    Entry& e = tbl[i];
    if (!e.used) continue;
    NotifyRef dn = e.dn_notify;
    detach_dn_notify(t, i, e);
    clear_rev(t, e.port, i);
    e = {};
    if (notify_alive(dn) && g->ports[dn.port].recv_task != t)
      notify(dn, 65 /*MACH_NOTIFY_PORT_DELETED*/, name_of(i));
  }
  // A surviving standalone process may retry after another owner died.
  // Consume each inherited right before dropping it, as for names above.
  auto consume = [](auto& right) {
    auto id = right;
    right = 0;
    return id;
  };
  for (auto& right : tk.special) drop_send(port_for_key(consume(right)));
  for (auto& right : tk.registered) drop_send(consume(right));
  // Its threads and semaphores go with it (whoever else holds a right has a dead name).
  while (uint32_t id = tk.owned_head) {
    owner_unlink(id);
    kill_port(id);
  }
  tk.owned = 0;
  tk.reclaim_addr = 0;
  tk.reclaim_size = 0;
  if (tk.task_port) kill_port(consume(tk.task_port));
  if (tk.task_name_port) kill_port(consume(tk.task_name_port));
  tk.used = false;
  memobj::task_gone(t);
}

void set_reclaim_buffer(uint64_t addr, uint64_t size) {
  if (!g || g_task < 0 || g_task >= kMaxTasks) return;
  IpcHold h;
  Task& tk = g->tasks[g_task];
  if (!tk.used) return;
  tk.reclaim_addr = addr;
  tk.reclaim_size = size;
}

bool get_reclaim_buffer(int t, uint64_t* addr, uint64_t* size) {
  *addr = 0;
  *size = 0;
  if (!g || t < 0 || t >= kMaxTasks) return false;
  IpcHold h;
  const Task& tk = g->tasks[t];
  if (!tk.used) return false;
  *addr = tk.reclaim_addr;
  *size = tk.reclaim_size;
  return true;
}

void processor_set_counts(uint32_t& tasks, uint32_t& threads) {
  IpcHold h;
  tasks = threads = 0;
  for (const auto& task : g->tasks) {
    if (!task.used) continue;
    ++tasks;
    for (uint32_t id = task.owned_head; id; id = g->ports[id].owner_next)
      if (g->ports[id].alive && g->ports[id].kobj == mig::Kobj::kThread) ++threads;
  }
}

bool port_space_basic_info(int t, uint32_t& table_size, uint32_t& inuse) {
  IpcHold h;
  if (t < 0 || t >= kMaxTasks || !g->tasks[t].used) return false;
  const Task& tk = g->tasks[t];
  const Entry* names = g_names_all + static_cast<size_t>(t) * kMaxNames;
  uint32_t count = 0;
  for (uint32_t i = 1; i < tk.name_hi && i < kMaxNames; ++i)
    if (names[i].used) ++count;
  table_size = tk.name_hi > 64 ? tk.name_hi : 64;
  inuse = count;
  return true;
}

int32_t pid_of_task(int t) {
  IpcHold h;
  if (t < 0 || t >= kMaxTasks || !g->tasks[t].used) return -1;
  return g->tasks[t].pid;
}

void set_task_comm(int task, const char* path_or_comm) {
  if (!g || task < 0 || task >= kMaxTasks || !path_or_comm) return;
  const char* base = strrchr(path_or_comm, '/');
  const char* s = base ? base + 1 : path_or_comm;
  IpcHold h;
  Task& tk = g->tasks[task];
  if (!tk.used) return;
  snprintf(tk.comm, sizeof tk.comm, "%s", s);
  tk.recv_limit_logged = false;
}

uint32_t task_port_name(int t, int32_t pid) {
  // A send right to task t's task port in this task's space.
  IpcHold h;
  if (t < 0 || t >= kMaxTasks || !g->tasks[t].used || (pid >= 0 && g->tasks[t].pid != pid)) return 0;
  uint32_t id = g->tasks[t].task_port;
  g->ports[id].srights++;
  return insert(id, R_SEND);
}

uint32_t task_name_port_name(int t, int32_t expected_pid) {
  // A send right to task t's restricted task_name port in this task's space, verifying task identity.
  IpcHold h;
  if (t < 0 || t >= kMaxTasks || !g->tasks[t].used ||
      (expected_pid >= 0 && g->tasks[t].pid != expected_pid))
    return 0;
  uint32_t id = g->tasks[t].task_name_port;
  g->ports[id].srights++;
  return insert(id, R_SEND);
}

int special_port_get(int t, int which, uint32_t* name) {
  IpcHold h;
  *name = 0;
  if (t < 0 || t >= kMaxTasks || which < 0 || which >= 16) return 4;
  const uint64_t key = g->tasks[t].special[which];
  uint32_t id = key ? port_for_key(key) : 0;
  // Retained rights die with their receiver, not with its reusable table slot.
  if (key && !id) id = kDead;
  // TASK_KERNEL_PORT (1), TASK_INSPECT_PORT (5), TASK_READ_PORT (6): the task port;
  // TASK_NAME_PORT (3): the restricted task_name port.
  if (which == 1 || which == 5 || which == 6) id = g->tasks[t].task_port;
  if (which == 3) id = g->tasks[t].task_name_port;
  if (which == 2) id = g->host_port;           // TASK_HOST_PORT
  if (!id) return 0;
  if (id == kDead || !g->ports[id].alive) { *name = kDead; return 0; }
  g->ports[id].srights++;
  *name = insert(id, R_SEND);
  return 0;
}

int special_port_set(int t, int which, uint32_t name) {
  IpcHold h;
  if (t < 0 || t >= kMaxTasks || which < 0 || which >= 16) return 4;
  uint32_t id = 0;
  if (name && name != kDead) {
    Entry* e = entry(name);
    if (!e || (!e->send_urefs && !e->recv)) return 17;
    id = e->port;
    g->ports[id].srights++;
  }
  drop_send(port_for_key(g->tasks[t].special[which]));
  g->tasks[t].special[which] = id ? port_key(id) : 0;
  return 0;
}

int host_special_get(int which, uint32_t* name) {
  IpcHold h;
  *name = 0;
  uint32_t id = 0;
  if (which == 1) id = g->host_port;
  else if (which == 2) id = g->host_priv_port;
  else if (which > 0 && which < 64) id = g->host_special[which];
  else return 4;
  if (!id) return 0;
  if (id == kDead || !g->ports[id].alive) { *name = kDead; return 0; }
  g->ports[id].srights++;
  *name = insert(id, R_SEND);
  return 0;
}

int host_special_set(int which, uint32_t name) {
  IpcHold h;
  if (which <= 2 || which >= 64) return 4;
  uint32_t id = 0;
  if (name && name != kDead) {
    Entry* e = entry(name);
    if (!e || (!e->send_urefs && !e->recv)) return 17;
    id = e->port;
    g->ports[id].srights++;
  }
  drop_send(g->host_special[which]);
  g->host_special[which] = id;
  return 0;
}

int registered_get(int t, int which, uint32_t* name) {
  IpcHold h;
  *name = 0;
  if (t < 0 || t >= kMaxTasks || which < 0 || which >= 3) return 4;
  uint32_t id = g->tasks[t].registered[which];
  if (!id) return 0;
  if (id == kDead || !g->ports[id].alive) { *name = kDead; return 0; }
  g->ports[id].srights++;
  *name = insert(id, R_SEND);
  return 0;
}

int registered_set(int t, int which, uint32_t name) {
  IpcHold h;
  if (t < 0 || t >= kMaxTasks || which < 0 || which >= 3) return 4;
  uint32_t id = 0;
  if (name && name != kDead) {
    Entry* e = entry(name);
    if (!e || (!e->send_urefs && !e->recv)) return 17;
    id = e->port;
    g->ports[id].srights++;
  }
  drop_send(g->tasks[t].registered[which]);
  g->tasks[t].registered[which] = id;
  return 0;
}

// Count live objects, not just names: a send right may be in transit.
bool audit_session_has_port(int32_t asid) {
  IpcHold h;
  for (uint32_t i = 1; i < g->port_hi; ++i) {
    const Port& p = g->ports[i];
    if (p.used && p.alive && p.kind == Kind::kKobj && p.kobj == mig::Kobj::kAuditSession &&
        static_cast<int32_t>(p.kobj_data) == asid)
      return true;
  }
  return false;
}

uint32_t kobject_port(mig::Kobj kind, uint64_t data) {
  IpcHold h;
  uint32_t id = alloc_port(Kind::kKobj);
  g->ports[id].kobj = kind;
  g->ports[id].kobj_data = data;
  g->ports[id].srights = 1;
  if (kind == mig::Kobj::kThread || kind == mig::Kobj::kSemaphore)
    owner_link(g_task, id);
  return insert(id, R_SEND);
}

// A registry entry has one port, as on XNU (iokit_make_object_port), for whoever asks and
// however often: a task that looks one up again gets the name it has, with one more reference.
// Apps look the same services up over and over and forget IOObjectRelease; with a new port for
// each lookup one such app used up the port table, which is the whole system's.
static uint32_t io_object_id(uint64_t node) {
  uint32_t index = static_cast<uint32_t>(node);
  uint32_t id = index < kMaxIoObjects ? g->io_object[index] : 0;
  while (id && g->ports[id].kobj_data != node) id = g->ports[id].io_next;
  if (!id) {  // the first holder, or the last one before gave it up and the port went
    id = alloc_port(Kind::kKobj);
    g->ports[id].kobj = mig::Kobj::kIoObject;
    g->ports[id].kobj_data = node;
    if (index < kMaxIoObjects) {
      g->ports[id].io_next = g->io_object[index];
      g->io_object[index] = id;
    }
  }
  g->ports[id].srights++;  // the caller's
  return id;
}

uint32_t io_object_port(uint64_t node) {
  IpcHold h;
  return insert(io_object_id(node), R_SEND);
}

// The thread `name` stands for ended: its port dies, and the names tasks have for it become
// dead names. Only a thread's port: bsdthread_terminate passes the name the guest gives it,
// and once a thread's name has been let go of it can come to name something else, such as a
// semaphore. XNU only drops a reference on it there; killing a semaphore ends its waiters
// with KERN_TERMINATED, which libdispatch aborts on.
void kobject_destroy(uint32_t name) {
  IpcHold h;
  Entry* e = entry(name);
  if (!e || e->dead_urefs || e->port == kDead) return;
  Port& p = g->ports[e->port];
  if (p.kind != Kind::kKobj || p.kobj != mig::Kobj::kThread || p.owner_task != g_task) return;
  kill_port(e->port);
}

void kobject_destroy_key(uint64_t key) {
  if (!key) return;
  IpcHold h;
  const uint32_t id = port_for_key(key);
  if (!id) return;
  Port& p = g->ports[id];
  if (p.kind != Kind::kKobj || p.kobj != mig::Kobj::kThread || p.owner_task != g_task) return;
  kill_port(id);
}

mig::Kobj kobject_of(uint32_t name, uint64_t* data) {
  IpcHold h;
  Entry* e = entry(name);
  if (!e || e->dead_urefs || e->port == kDead) return mig::Kobj::kNone;
  Port& p = g->ports[e->port];
  if (p.kind != Kind::kKobj) return mig::Kobj::kNone;
  if (data) *data = p.kobj_data;
  return p.kobj;
}

uint64_t kobject_key(uint32_t name, mig::Kobj kind) {
  IpcHold h;
  Entry* e = entry(name);
  if (!e || !e->send_urefs || e->dead_urefs || e->port == kDead) return 0;
  const uint32_t id = e->port;
  if (!id || id >= kMaxPorts) return 0;
  const Port& p = g->ports[id];
  if (!p.used || !p.alive || e->port_gen != p.gen || p.kind != Kind::kKobj || p.kobj != kind ||
      p.owner_task != g_task)
    return 0;
  return port_key(id);
}

uint32_t kobject_copyout_send(uint64_t key, mig::Kobj kind) {
  if (!key) return 0;
  IpcHold h;
  const uint32_t id = port_for_key(key);
  if (!id) return 0;
  Port& p = g->ports[id];
  if (p.kind != Kind::kKobj || p.kobj != kind || p.owner_task != g_task) return 0;
  p.srights++;
  return insert(id, R_SEND);
}

// WebKit passes semaphore send rights between WebContent and the GPU process.
// Keep the count on their shared port and use its normal wait and death notifications.
uint32_t semaphore_create(int32_t value) {
  return kobject_port(mig::Kobj::kSemaphore, value > 0 ? static_cast<uint64_t>(value) : 0);
}

static Port* semaphore_port(uint32_t name) {
  Entry* e = entry(name);
  if (!e || !e->send_urefs || e->port == kDead) return nullptr;
  Port& p = g->ports[e->port];
  return p.used && p.alive && p.kind == Kind::kKobj && p.kobj == mig::Kobj::kSemaphore ? &p : nullptr;
}

// What a name that is no semaphore is refused with (tests/abi/semaphore.c): no such name,
// or a dead one, is KERN_INVALID_NAME; a name without a send right (a receive right
// alone, a port set) KERN_INVALID_RIGHT; a send right to something else
// KERN_INVALID_CAPABILITY.
static uint64_t not_a_semaphore(uint32_t name) {
  Entry* e = entry(name);
  if (!e || e->port == kDead || e->dead_urefs) return 15;
  return e->send_urefs ? 20 : 17;
}

uint64_t semaphore_destroy(uint32_t name) {
  IpcHold h;
  Port* p = semaphore_port(name);
  if (!p || p->owner_task != g_task) return 15;
  kill_port(static_cast<uint32_t>(p - g->ports));
  // The request moves the caller's send right (now a dead name after kill_port).
  Entry* e = entry(name);
  if (e && e->dead_urefs && --e->dead_urefs == 0) free_name(name);
  return 0;
}

static void signal_one(Port* p) {
  p->kobj_data++;
  wake(static_cast<uint32_t>(p - g->ports), false);
}

uint64_t semaphore_signal(uint32_t name, bool all) {
  IpcHold h;
  Port* p = semaphore_port(name);
  if (!p) return not_a_semaphore(name);
  if (all) {
    // Advance the broadcast generation (seqno is unused on kobject ports) so all current
    // waiters wake without leaving excess count behind for future waiters.
    p->seqno++;
    wake(static_cast<uint32_t>(p - g->ports), true);
  } else {
    signal_one(p);
  }
  return 0;
}

uint64_t semaphore_wait(uint32_t name, int64_t timeout_ns, std::optional<uint32_t> signal_name) {
  auto now = [] {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return static_cast<int64_t>(t.tv_sec) * 1000000000ll + t.tv_nsec;
  };
  int64_t deadline = 0;
  if (timeout_ns >= 0) {
    int64_t t = now();
    deadline = timeout_ns > INT64_MAX - t ? INT64_MAX : t + timeout_ns;
  }
  // The wait is the semaphore's from here on, not the name's: XNU's waiter holds a reference,
  // and a signal gives it its answer at once. Here it finds that out once it runs, and by then
  // the semaphore may be destroyed, by the very thread that signaled it, and its name gone.
  // The port's slot keeps the count and the broadcasts until it is allocated again, which its
  // generation tells.
  Port* p = nullptr;
  uint32_t port_gen = 0, broadcast = 0;
  bool interrupted = false;
  while (true) {
    uint32_t seq;
    int64_t left = -1;
    {
      IpcHold h;
      const bool waited = p != nullptr;
      if (!waited) {
        // XNU looks up the signal right first but validates both before
        // changing either count. Keep the handoff under the same IPC lock.
        Port* signal = signal_name ? semaphore_port(*signal_name) : nullptr;
        if (signal_name && !signal) return not_a_semaphore(*signal_name);
        p = semaphore_port(name);
        if (!p) return not_a_semaphore(name);
        if (signal) {
          // A zero-time poll has its answer before its own signal is posted.
          // A blocking wait on the same object can take that signal.
          const bool empty_poll = timeout_ns == 0 && !p->kobj_data;
          signal_one(signal);
          if (empty_poll) return 49;
        }
        port_gen = p->gen;
        broadcast = p->seqno;
      } else if (p->gen != port_gen) {
        return 37;  // KERN_TERMINATED
      }
      if (p->seqno != broadcast) return 0;
      if (p->kobj_data) {
        --p->kobj_data;
        return 0;
      }
      if (!p->used || !p->alive) return 37;  // KERN_TERMINATED: destroyed, and no signal for this one
      if (interrupted) return 14;  // KERN_ABORTED: the wake before it was for another waiter
      if (timeout_ns >= 0 && (left = deadline - now()) <= 0) return 49;
      seq = p->seq.load(std::memory_order_relaxed);
      p->waiters.fetch_add(1, std::memory_order_relaxed);
    }
    shm::wait(&p->seq, seq, left, &interrupted);
    p->waiters.fetch_sub(1, std::memory_order_relaxed);
    // A signal (a POSIX one) ends the wait, as it does XNU's abortable one: the caller gets
    // KERN_ABORTED (EINTR) rather than sleeping out the timeout. Only where the semaphore had
    // been signaled or destroyed by then is there an answer to look for first; what comes
    // after the interruption is for the other waiters.
    if (interrupted && p->seq.load(std::memory_order_acquire) == seq) return 14;  // KERN_ABORTED
  }
}

int semaphore_waiters(uint32_t name) {
  IpcHold h;
  Port* p = semaphore_port(name);
  return p ? static_cast<int>(p->waiters.load(std::memory_order_relaxed)) : -1;
}

// Eventlinks (os_eventlink: the real-time threads of Core Audio's out-of-process converters):
// two ends, each a port with a count. Signaling one end counts on the other and wakes the
// thread waiting there; a wait returns once its end's count is past the one the caller has.
// The ends usually live in two processes, so the counts are on the shared ports.
void eventlink_create(uint32_t names[2]) {
  IpcHold h;
  uint32_t ids[2] = {alloc_port(Kind::kKobj), alloc_port(Kind::kKobj)};
  for (int k = 0; k < 2; ++k) {
    Port& p = g->ports[ids[k]];
    p.kobj = mig::Kobj::kEventlink;
    p.kobj_data = 0;
    p.srights = 1;
    p.el_peer = ids[1 - k];
  }
  for (int k = 0; k < 2; ++k) {
    g->ports[ids[k]].el_peer_gen = g->ports[ids[1 - k]].gen;
    names[k] = insert(ids[k], R_SEND);
  }
}

static Port* eventlink_port(uint32_t name) {
  Entry* e = entry(name);
  if (!e || !e->send_urefs || e->port == kDead) return nullptr;
  Port& p = g->ports[e->port];
  return p.used && p.alive && p.kind == Kind::kKobj && p.kobj == mig::Kobj::kEventlink ? &p : nullptr;
}

// mach_eventlink_destroy consumes the send right it is called with, as on XNU (libdispatch
// adds a reference for it before the call, and drops its own afterwards).
uint64_t eventlink_destroy(uint32_t name) {
  IpcHold h;
  Port* p = eventlink_port(name);
  if (!p) return not_a_semaphore(name);
  eventlink_end(*p);
  Entry* e = entry(name);
  const uint32_t id = e->port;
  --e->send_urefs;
  if (!e->send_urefs && !e->recv && !e->sonce && !e->pset) free_name(name);
  drop_send(id);
  return 0;
}

uint64_t eventlink_associate(uint32_t name, uint8_t mode) {
  IpcHold h;
  Port* p = eventlink_port(name);
  if (!p) return not_a_semaphore(name);
  if (!p->el_peer) return 37;  // KERN_TERMINATED
  if (mode != kEventlinkNoThread) {
    if (p->el_assoc != kEventlinkNoThread) return 13;  // KERN_NAME_EXISTS
    p->el_assoc = mode;
    return 0;
  }
  if (p->el_assoc == kEventlinkNoThread) return 4;  // KERN_INVALID_ARGUMENT
  p->el_assoc = kEventlinkNoThread;
  ++p->el_assoc_gen;
  wake(static_cast<uint32_t>(p - g->ports));  // its waiter ends, terminated
  return 0;
}

uint64_t eventlink_wait(uint32_t name, uint64_t* count, bool signal, int64_t timeout_ns) {
  auto now = [] {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return static_cast<int64_t>(t.tv_sec) * 1000000000ll + t.tv_nsec;
  };
  int64_t deadline = 0;
  if (timeout_ns > 0) {
    int64_t t = now();
    deadline = timeout_ns > INT64_MAX - t ? INT64_MAX : t + timeout_ns;
  }
  // A wait needs a thread associated with the end (associate-on-wait takes one waiter at a
  // time), and ends, terminated, when the eventlink ends or the end is disassociated, even
  // if it is associated again before the waiter runs. Timed out, it gives back the count
  // the end had when it began.
  bool waited = false, claimed = false;
  uint32_t gen = 0;
  uint64_t observed = 0;
  while (true) {
    Port* p;
    uint32_t seq;
    int64_t left = -1;
    {
      IpcHold h;
      p = eventlink_port(name);
      if (!p) return waited ? 37 /*KERN_TERMINATED*/ : not_a_semaphore(name);
      auto done = [&](uint64_t kr) {
        if (claimed) p->el_waiting = false;
        return kr;
      };
      if (!p->el_peer) return done(37);  // the eventlink ended
      if (!waited) {
        if (p->el_assoc == kEventlinkNoThread) return 4;  // KERN_INVALID_ARGUMENT
        if (p->el_assoc == kEventlinkOnWait) {
          if (p->el_waiting) return 4;
          p->el_waiting = claimed = true;
        }
        gen = p->el_assoc_gen;
        if (signal) {
          Port* q = eventlink_peer(*p);
          if (!q) return done(37);
          q->kobj_data++;
          wake(static_cast<uint32_t>(q - g->ports));
        }
        observed = p->kobj_data;
      } else if (p->el_assoc_gen != gen) {
        return done(37);  // disassociated while waiting
      }
      if (p->kobj_data > *count) {
        *count = p->kobj_data;
        return done(0);
      }
      if (timeout_ns == 0 || (timeout_ns > 0 && (left = deadline - now()) <= 0)) {
        *count = observed;
        return done(49);  // KERN_OPERATION_TIMED_OUT
      }
      waited = true;
      seq = p->seq.load(std::memory_order_relaxed);
      p->waiters.fetch_add(1, std::memory_order_relaxed);
    }
    shm::wait(&p->seq, seq, left);
    p->waiters.fetch_sub(1, std::memory_order_relaxed);
  }
}

uint64_t eventlink_signal(uint32_t name) {
  IpcHold h;
  Port* p = eventlink_port(name);
  if (!p) return not_a_semaphore(name);
  Port* q = eventlink_peer(*p);
  if (!q) return 37;
  q->kobj_data++;
  wake(static_cast<uint32_t>(q - g->ports));
  return 0;
}

namespace {
uint32_t bind_new_recv_port(int t, uint32_t id, uint32_t n) {
  Port& p = g->ports[id];
  Entry* e = entry_in(t, n);
  e->port = id;
  e->port_gen = p.gen;
  e->recv = true;
  set_rev(t, id, index_of(n));
  set_recv_task(p, t);
  ILOG(kLoad, "ipc: receive right of port %u arrives in task %d (pid %d) as %#x (queued %u)", id, t,
       g->tasks[t].pid, n, p.count);
  return n;
}

// A new right of kind `right` in task t's space, under the IPC lock; writes *kr_out (0 on
// success, KERN_NO_SPACE or KERN_INVALID_ARGUMENT on failure).
uint32_t port_allocate_locked(int t, uint32_t right, int* kr_out) {
  auto fail = [&](int kr) -> uint32_t {
    if (kr_out) *kr_out = kr;
    return 0;
  };
  if (right == 1) {
    if (!check_recv_port_limit(t)) return fail(3 /*KERN_NO_SPACE*/);
    uint32_t n = try_alloc_name_in(t);
    if (!n) return fail(3 /*KERN_NO_SPACE*/);
    uint32_t id = try_alloc_port(Kind::kNormal);
    if (!id) {
      free_name_in(t, n);
      return fail(KERN_RESOURCE_SHORTAGE_);
    }
    if (kr_out) *kr_out = 0;
    return bind_new_recv_port(t, id, n);
  }
  if (right == 3) {
    uint32_t n = try_alloc_name_in(t);
    if (!n) return fail(3 /*KERN_NO_SPACE*/);
    uint32_t id = try_alloc_port(Kind::kSet);
    if (!id) {
      free_name_in(t, n);
      return fail(KERN_RESOURCE_SHORTAGE_);
    }
    Entry* e = entry_in(t, n);
    e->port = id;
    e->port_gen = g->ports[id].gen;
    e->pset = true;
    set_rev(t, id, index_of(n));
    set_recv_task(g->ports[id], t);
    if (kr_out) *kr_out = 0;
    return n;
  }
  if (right == 4) {
    uint32_t n = try_alloc_name_in(t);
    if (!n) return fail(3 /*KERN_NO_SPACE*/);
    Entry* e = entry_in(t, n);
    e->dead_urefs = 1;
    e->port = kDead;
    if (kr_out) *kr_out = 0;
    return n;
  }
  return fail(4 /*KERN_INVALID_ARGUMENT*/);
}

bool task_matches(int t, int32_t expected_pid) {
  return t >= 0 && t < kMaxTasks && g->tasks[t].used && g->tasks[t].pid == expected_pid;
}

// The task whose space a call that names `task` (a name in this task's space) acts on, under
// the IPC lock (task_target in ipc.h): another task's through its task port, this task's
// through its own; kTaskNoDest for a name with no send right (MACH_PORT_NULL, one this space
// does not hold, a dead name: a released or ended task's port must not land on a
// same-numbered name here), kTaskNotTask for a send right that is no live task control port.
// The caller acts on the space in the same hold, so it is the one whose port was named.
int target_task_locked(uint32_t task) {
  Entry* e = entry(task);
  if (!e || e->dead_urefs || e->port == kDead || !e->send_urefs || !port_alive(e->port, e->port_gen))
    return kTaskNoDest;
  const Port& p = g->ports[e->port];
  if (p.kind != Kind::kKobj || p.kobj != mig::Kobj::kTask) return kTaskNotTask;
  const uint64_t slot = p.kobj_data;
  if (slot >= static_cast<uint64_t>(kMaxTasks) || !g->tasks[slot].used || g->tasks[slot].task_port != e->port)
    return kTaskNotTask;
  return static_cast<int>(slot);
}
}  // namespace

int task_target(uint32_t task) {
  if (task == kTaskName) return g_task;
  IpcHold h;
  return target_task_locked(task);
}

uint32_t port_allocate(uint32_t right, int* kr_out) {
  IpcHold h;
  return port_allocate_locked(g_task, right, kr_out);
}

int port_allocate_task(uint32_t task, uint32_t right, uint32_t* name) {
  IpcHold h;
  int t = target_task_locked(task);
  if (t < 0) return task_target_error(t);
  int kr = 0;
  *name = port_allocate_locked(t, right, &kr);
  return kr;
}

namespace {
// A send right XNU pins in task t's space: its own task port and its threads' ports.
bool pinned_in(int t, const Port& p) {
  return p.kind == Kind::kKobj && ((p.kobj == mig::Kobj::kTask && p.kobj_data == static_cast<uint64_t>(t)) ||
                                   (p.kobj == mig::Kobj::kThread && p.owner_task == t));
}

// What XNU's ipc_right_copyin answers before it takes `disposition` from `name` in task t's
// space for mach_port_extract_right, under the IPC lock; 0: copyin_in may take it. Stricter
// than a message's copyin, which lets this task make and copy send rights to the kernel
// objects it is served by: what the space does not hold is not extracted from it (another
// task's thread or task port with MAKE_SEND).
int extract_check(int t, uint32_t name, uint32_t disposition) {
  if (disposition < 16 || disposition > 21) return 18;  // KERN_INVALID_VALUE
  if (!name || name == kDead) return 17;                // KERN_INVALID_RIGHT
  const Entry* e = entry_in(t, name);
  if (!e) return 15;  // KERN_INVALID_NAME
  // A dead name gives MACH_PORT_DEAD to the send dispositions (the moves take a reference).
  if (e->dead_urefs) return disposition == 17 || disposition == 18 || disposition == 19 ? 0 : 17;
  switch (disposition) {
    case 16: case 20: case 21: return e->recv ? 0 : 17;  // MOVE_RECEIVE, MAKE_SEND(_ONCE)
    case 17:  // MOVE_SEND: not the last reference of the space's own task or thread port,
              // which XNU pins there (KERN_INVALID_CAPABILITY, the name stays)
      if (e->send_urefs == 1 && pinned_in(t, g->ports[e->port])) return 20;
      return e->send_urefs ? 0 : 17;
    case 19: return e->send_urefs ? 0 : 17;  // COPY_SEND
    default: return e->sonce ? 0 : 17;                    // MOVE_SEND_ONCE
  }
}
}  // namespace

// Another task's is checked against the pid captured with its task port
// (mig::Request::kobj_pid) in the same hold as the right is taken, as port_destroy does: a
// slot reused since names another task, and nothing is taken from it.
int port_extract_right(int task, int32_t expected_pid, uint32_t name, uint32_t disposition,
                       uint32_t* out_name, uint32_t* out_disposition) {
  IpcHold h;
  if (task == g_task) {
    if (int kr = extract_check(g_task, name, disposition)) return kr;
    *out_name = name;  // the reply takes it, as a message's descriptor would
    *out_disposition = disposition;
    return 0;
  }
  if (!task_matches(task, expected_pid)) return 16;  // KERN_INVALID_TASK
  if (int kr = extract_check(task, name, disposition)) return kr;
  uint32_t id = 0;
  uint8_t right = R_NONE;
  if (!copyin_in(task, name, disposition, &id, &right)) return 17;  // KERN_INVALID_RIGHT
  if (id == kDead) {
    *out_name = kDead;
    *out_disposition = disposition == 18 ? 18 : 17;
    return 0;
  }
  *out_name = insert_in(g_task, id, right);
  *out_disposition = right == R_RECEIVE ? 16 : right == R_SEND_ONCE ? 18 : 17;
  return 0;
}

uint32_t port_construct(uint64_t options_ptr, uint64_t context, int* kr_out) {
  uint32_t flags = 0;
  if (options_ptr) memcpy(&flags, reinterpret_cast<void*>(options_ptr), 4);
  IpcHold h;
  if (!check_recv_port_limit(g_task)) {
    if (kr_out) *kr_out = 3;  // KERN_NO_SPACE
    return 0;
  }
  uint32_t n = try_alloc_name_in(g_task);
  if (!n) {
    if (kr_out) *kr_out = 3;  // KERN_NO_SPACE
    return 0;
  }
  uint32_t id = try_alloc_port(Kind::kNormal);
  if (!id) {
    free_name_in(g_task, n);
    if (kr_out) *kr_out = KERN_RESOURCE_SHORTAGE_;
    return 0;
  }
  bind_new_recv_port(g_task, id, n);
  Entry* e = entry(n);
  g->ports[id].context = context;
  if (flags & 0x10 /*MPO_INSERT_SEND_RIGHT*/) {
    e->send_urefs = 1;
    g->ports[id].srights++;
    g->ports[id].mscount++;
  }
  if (kr_out) *kr_out = 0;
  return n;
}

int port_destruct(uint32_t name, int32_t srdelta, uint64_t) {
  IpcHold h;
  Entry* e = entry(name);
  if (!e || !e->recv) return 17;
  if (srdelta < 0) {
    uint32_t dlt = static_cast<uint32_t>(-srdelta);
    if (e->send_urefs >= dlt) {
      e->send_urefs -= dlt;
      for (uint32_t i = 0; i < dlt; ++i) drop_send(e->port);
    }
  }
  uint32_t id = e->port;
  e->recv = false;
  kill_port(id);
  if (!e->send_urefs && !e->sonce && !e->dead_urefs) free_name(name);
  return 0;
}

bool fixed_kobj(const Port& p) {
  return p.kind == Kind::kKobj && p.kobj != mig::Kobj::kThread && p.kobj != mig::Kobj::kSemaphore &&
         p.kobj != mig::Kobj::kTaskName && !handle_object(p.kobj);
}

namespace {
// mach_port_deallocate of `name` in task t's space, under the IPC lock (name is a real name).
int port_deallocate_in(int t, uint32_t name) {
  Entry* e = entry_in(t, name);
  if (!e) return 15;
  if (e->dead_urefs) {
    if (--e->dead_urefs == 0) free_name_in(t, name);
    return 0;
  }
  if (e->send_urefs) {
    uint32_t id = e->port;
    if (fixed_kobj(g->ports[id]) && e->send_urefs == 1) return 0;  // keep the task's own ports
    --e->send_urefs;
    drop_send(id);
    if (!e->send_urefs && !e->recv && !e->sonce) free_name_in(t, name);
    return 0;
  }
  if (e->sonce) {
    // Given up unused: its port is told (MACH_NOTIFY_SEND_ONCE). Core Animation's render
    // server answers a commit's sync request this way, by letting go of the right.
    uint32_t id = e->port;
    uint32_t gen = e->port_gen;
    if (--e->sonce == 0 && !e->recv && !e->send_urefs) free_name_in(t, name);
    if (port_alive(id, gen)) notify_send_once(id);
    return 0;
  }
  return 17;
}
}  // namespace

int port_deallocate(uint32_t name) {
  if (!name || name == kDead) return 0;
  IpcHold h;
  return port_deallocate_in(g_task, name);
}

int port_deallocate_task(uint32_t task, uint32_t name) {
  if (task == kTaskName) return port_deallocate(name);
  IpcHold h;
  int t = target_task_locked(task);
  if (t < 0) return task_target_error(t);
  if (!name || name == kDead) return 0;
  return port_deallocate_in(t, name);
}

int port_get_refs(int task, uint32_t name, uint32_t right, uint32_t* refs) {
  IpcHold h;
  if (task < 0 || task >= kMaxTasks || !g->tasks[task].used) return 4;
  if (right > 4) return 18;  // KERN_INVALID_VALUE
  if (!name || name == kDead) {
    if (right == 0 || right == 2) { *refs = 1; return 0; }
    return 15;
  }
  Entry* e = entry_in(task, name);
  if (!e) return 15;
  // An existing name can lack the requested right. WebKit checks SEND, then DEAD_NAME.
  switch (right) {
    case 0: *refs = e->send_urefs; break;
    case 1: *refs = e->recv; break;
    case 2: *refs = e->sonce; break;
    case 3: *refs = e->pset; break;
    case 4: *refs = e->dead_urefs; break;
    default: return 18;  // KERN_INVALID_VALUE
  }
  return 0;
}

int port_destroy(int task, uint32_t name, int32_t expected_pid) {
  IpcHold h;
  if (task < 0 || task >= kMaxTasks || !g->tasks[task].used ||
      (expected_pid >= 0 && g->tasks[task].pid != expected_pid))
    return 16;  // KERN_INVALID_TASK
  if (!name || name == kDead) return 0;
  Entry* e = entry_in(task, name);
  if (!e) return 15;  // KERN_INVALID_NAME
  // Task self is pinned in XNU (KERN_INVALID_CAPABILITY). Host/host_priv/clock stay
  // pinned here because host_self_trap returns the fixed name without adding a ref
  // (unlike XNU, which would destroy the name).
  if (!e->dead_urefs && !e->pset && port_alive(e->port, e->port_gen) &&
      fixed_kobj(g->ports[e->port])) {
    if (name == kTaskName) return 20;  // KERN_INVALID_CAPABILITY
    if (name == kHostName || name == kHostPrivName || name == kClockName) {
      if (e->send_urefs > 1) e->send_urefs = 1;
      return 0;
    }
  }
  uint32_t idx = index_of(name);
  uint32_t ep = e->port;
  uint32_t ep_gen = e->port_gen;
  bool was_pset = e->pset;
  bool was_recv = e->recv;
  bool was_dead = e->dead_urefs != 0;
  uint32_t send_urefs = e->send_urefs;
  uint32_t sonce = e->sonce;
  NotifyRef dn = e->dn_notify;
  detach_dn_notify(task, idx, *e);
  clear_rev(task, ep, idx);
  *e = {};
  if (was_pset) {
    if (port_alive(ep, ep_gen)) destroy_set(ep);
  } else if (!was_dead && port_alive(ep, ep_gen)) {
    NotifyRef deferred_ns{};
    uint32_t deferred_mscount = 0;
    if (was_recv && send_urefs) {
      Port& p = g->ports[ep];
      // Match XNU ipc_right_destroy: emit NO_SENDERS after kill_port hands off any
      // rescued receive right via PORT_DESTROYED, not before.
      if (p.ns_notify && static_cast<int64_t>(p.srights) <= static_cast<int64_t>(send_urefs)) {
        deferred_ns = p.ns_notify;
        deferred_mscount = p.mscount;
        p.ns_notify = {};
      }
    }
    for (uint32_t k = 0; k < send_urefs && port_alive(ep, ep_gen); ++k) drop_send(ep);
    if (was_recv && port_alive(ep, ep_gen)) kill_port(ep);
    if (deferred_ns) notify(deferred_ns, 70 /*MACH_NOTIFY_NO_SENDERS*/, deferred_mscount);
    for (uint32_t k = 0; k < sonce && port_alive(ep, ep_gen); ++k) notify_send_once(ep);
  }
  if (dn) notify(dn, 65 /*MACH_NOTIFY_PORT_DELETED*/, name);
  return 0;
}

namespace {
// mach_port_mod_refs of `name` in task t's space, under the IPC lock (name is a real name,
// right at most MACH_PORT_RIGHT_DEAD_NAME).
int port_mod_refs_in(int t, uint32_t name, uint32_t right, int32_t delta) {
  Entry* e = entry_in(t, name);
  if (!e) return 15;
  switch (right) {
    case 0:  // SEND
      if (e->dead_urefs) {
        e->dead_urefs = static_cast<uint32_t>(static_cast<int32_t>(e->dead_urefs) + delta);
        if (!e->dead_urefs) free_name_in(t, name);
        return 0;
      }
      if (delta < 0 && static_cast<uint32_t>(-delta) > e->send_urefs) return 18;
      if (fixed_kobj(g->ports[e->port])) {
        int32_t v = static_cast<int32_t>(e->send_urefs) + delta;
        e->send_urefs = v < 1 ? 1 : static_cast<uint32_t>(v);
        return 0;
      }
      if (delta > 0) {
        e->send_urefs += static_cast<uint32_t>(delta);
        g->ports[e->port].srights += delta;
      } else {
        for (int32_t i = 0; i < -delta; ++i) {
          --e->send_urefs;
          drop_send(e->port);
        }
      }
      if (!e->send_urefs && !e->recv && !e->sonce && !e->pset) free_name_in(t, name);
      return 0;
    case 1:  // RECEIVE
      if (delta < 0) {
        if (!e->recv) return 17;
        e->recv = false;
        kill_port(e->port);
        if (!e->send_urefs && !e->sonce && !e->dead_urefs) free_name_in(t, name);
      }
      return 0;
    case 2:  // SEND_ONCE
      if (delta < 0 && e->sonce) {
        uint32_t id = e->port;
        uint32_t gen = e->port_gen;
        e->sonce--;
        if (!e->sonce && !e->recv && !e->send_urefs) free_name_in(t, name);
        if (port_alive(id, gen)) notify_send_once(id);
      }
      return 0;
    case 3:  // PORT_SET
      if (delta < 0 && e->pset) {
        destroy_set(e->port);
        free_name_in(t, name);
      }
      return 0;
    case 4:  // DEAD_NAME
      if (e->dead_urefs) {
        e->dead_urefs = static_cast<uint32_t>(static_cast<int32_t>(e->dead_urefs) + delta);
        if (!e->dead_urefs) free_name_in(t, name);
      }
      return 0;
    default:
      return 4;
  }
}
}  // namespace

int port_mod_refs(uint32_t name, uint32_t right, int32_t delta) {
  if (right > 4) return 18;  // KERN_INVALID_VALUE
  if (!name || name == kDead) return (right == 0 || right == 2) ? 0 : 15;
  IpcHold h;
  return port_mod_refs_in(g_task, name, right, delta);
}

int port_mod_refs_task(uint32_t task, uint32_t name, uint32_t right, int32_t delta) {
  if (task == kTaskName) return port_mod_refs(name, right, delta);
  IpcHold h;
  int t = target_task_locked(task);
  if (t < 0) return task_target_error(t);
  if (right > 4) return 18;  // KERN_INVALID_VALUE
  if (!name || name == kDead) return (right == 0 || right == 2) ? 0 : 15;
  return port_mod_refs_in(t, name, right, delta);
}

namespace {
// mach_port_insert_right in this task's own space, under the IPC lock: a right made from the
// name's own receive or send right (name == poly).
int port_insert_right_self(uint32_t name, uint32_t poly, uint32_t disposition) {
  if (disposition < 16 || disposition > 21) return 17;  // KERN_INVALID_RIGHT, as XNU answers
  Entry* e = entry(name);
  if (!e) return 15;
  if (disposition == 20 || disposition == 19 || disposition == 17) {
    if (name != poly) return 4;
    // A send right is made from the receive right and copied from a send right: a name
    // that holds neither (a dead name, a port set) has no port to count them on.
    if (disposition == 19 ? !e->send_urefs : !e->recv) return 17;  // KERN_INVALID_RIGHT
    if (disposition == 20) {
      g->ports[e->port].srights++;
      g->ports[e->port].mscount++;
      e->send_urefs++;
    } else if (disposition == 19) {
      g->ports[e->port].srights++;
      e->send_urefs++;
    }
    return 0;
  }
  if (disposition == 21) {
    if (!e->recv) return 17;
    e->sonce++;
    return 0;
  }
  return 4;
}

// mach_port_insert_right into task t's space, another task's, under the IPC lock: the right
// is taken from `poly` in this space (copyin with `disposition`, checked as XNU's
// ipc_object_copyin checks it) and comes out at `name` there, as XNU copies it in from the
// caller and out to the target (ipc_object_copyout_name). The name is either free there, or
// already names that port's send/receive entry (another send right adds a reference, pegged at
// MACH_PORT_UREFS_MAX as XNU pegs it). Once taken, a right that cannot go in is destroyed, as
// XNU destroys it: KERN_RIGHT_EXISTS when the port has another name there, KERN_NAME_EXISTS
// when the name is another's, KERN_NO_SPACE past the table. A name this table cannot hold at
// all (not of the form index << 8 | 3, or a fixed one) is refused before anything is taken.
// An mk_timer's receive right goes into the other task's space but not into its process's
// timer list (g_timers is that process's): it is listed there when that task arms it.
int port_insert_right_into(int t, uint32_t name, uint32_t poly, uint32_t disposition) {
  if (!name || name == kDead) return 18;                // KERN_INVALID_VALUE
  if (disposition < 16 || disposition > 21) return 17;  // KERN_INVALID_RIGHT, as XNU answers
  if ((name & 0xFF) != 3 || (index_of(name) < 0x10 && !entry_in(t, name))) return 18;
  Entry* pe = entry(poly);
  if (!pe) return 15;  // KERN_INVALID_NAME
  const uint32_t id = pe->port;
  const uint32_t gen = pe->port_gen;
  if (pe->pset) return 17;  // KERN_INVALID_RIGHT
  if (pe->dead_urefs || !port_alive(id, gen)) return 20;  // KERN_INVALID_CAPABILITY
  if (int kr = extract_check(g_task, poly, disposition)) return kr;
  uint32_t cid = 0;
  uint8_t right = R_NONE;
  if (!copyin(poly, disposition, &cid, &right) || cid != id) return 17;  // KERN_INVALID_RIGHT
  auto refuse = [&](int kr) {
    release_right(id, right);
    return kr;
  };
  if (index_of(name) >= kMaxNames) return refuse(3);  // KERN_NO_SPACE
  const uint32_t idx = index_of(name);
  Entry* te = entry_in(t, name);
  const uint32_t ridx = rev(t)[id];
  const bool has_name = ridx && names(t)[ridx].used && names(t)[ridx].port == id &&
                        names(t)[ridx].port_gen == gen;
  if (right != R_SEND_ONCE && has_name) {
    if (ridx != idx) return refuse(21);  // KERN_RIGHT_EXISTS: it has another name there
  } else if (te) {
    return refuse(13);  // KERN_NAME_EXISTS
  }
  if (!te) {
    alloc_name_in(t, name);
    te = entry_in(t, name);
    te->port = id;
    te->port_gen = gen;
    if (right != R_SEND_ONCE) set_rev(t, id, idx);
  }
  if (right == R_SEND) {
    if (te->send_urefs >= 0xffff) drop_send(id);  // pegged: the right goes, the count stays
    else te->send_urefs++;
  } else if (right == R_SEND_ONCE) {
    te->sonce = 1;
  } else {
    te->recv = true;
    // Cross-task MOVE_RECEIVE insertion preserves delivery even at or above kMaxTaskRecvPorts;
    // set_recv_task still counts it so allocations in task t stay blocked.
    set_recv_task(g->ports[id], t);
    hook_on_arrival(g->ports[id], id, t, name);
    ILOG(kLoad, "ipc: receive right of port %u inserted in task %d (pid %d) as %#x", id, t,
         g->tasks[t].pid, name);
  }
  return 0;
}
}  // namespace

int port_insert_right(uint32_t name, uint32_t poly, uint32_t disposition) {
  IpcHold h;
  return port_insert_right_self(name, poly, disposition);
}

int port_insert_right_task(uint32_t task, uint32_t name, uint32_t poly, uint32_t disposition) {
  if (task == kTaskName) return port_insert_right(name, poly, disposition);
  IpcHold h;
  int t = target_task_locked(task);
  if (t < 0) return task_target_error(t);
  if (t == g_task) return port_insert_right_self(name, poly, disposition);
  return port_insert_right_into(t, name, poly, disposition);
}

// mach_port_insert_member: the port becomes a member of this set too (it stays in the
// sets it is in already).
int port_insert_member(uint32_t name, uint32_t pset) {
  IpcHold h;
  Entry* e = entry(name);
  Entry* s = entry(pset);
  if (!e || !s) return 15;                // KERN_INVALID_NAME
  if (!s->pset || !e->recv) return 17;    // KERN_INVALID_RIGHT
  Port& p = g->ports[e->port];
  if (find_set_link(p, s->port)) return 11;  // KERN_ALREADY_IN_SET
  set_link(e->port, s->port);
  return 0;
}

int port_extract_member(uint32_t name, uint32_t pset) {
  IpcHold h;
  Entry* e = entry(name);
  Entry* s = entry(pset);
  if (!e || !s || !s->pset || !e->recv) return 15;
  Port& p = g->ports[e->port];
  SetLink* l = find_set_link(p, s->port);
  if (!l) return 12;  // KERN_NOT_IN_SET
  set_unlink(l);
  return 0;
}

// mach_port_move_member: out of every set it is in, then into `after` (0: into none).
int port_move_member(uint32_t member, uint32_t after) {
  IpcHold h;
  Entry* e = entry(member);
  if (!e || !e->recv) return 15;
  Entry* s = nullptr;
  if (after) {
    s = entry(after);
    if (!s || !s->pset) return 15;
  }
  if (!after && !g->ports[e->port].nsets) return 12;  // KERN_NOT_IN_SET
  leave_sets(e->port);
  if (!after) return 0;
  set_link(e->port, s->port);
  return 0;
}

namespace {
// mach_port_type of `name` in task t's space, under the IPC lock (name is a real name).
int port_type_in(int t, uint32_t name, uint32_t* type) {
  Entry* e = entry_in(t, name);
  if (!e) return 15;
  uint32_t ty = 0;
  if (e->send_urefs) ty |= TYPE_SEND;
  if (e->recv) ty |= TYPE_RECEIVE;
  if (e->sonce) ty |= TYPE_SEND_ONCE;
  if (e->pset) ty |= TYPE_PORT_SET;
  if (e->dead_urefs) ty |= TYPE_DEAD_NAME;
  *type = ty;
  return 0;
}
}  // namespace

int port_type(uint32_t name, uint32_t* type) {
  if (!name) return 15;
  if (name == kDead) {
    *type = TYPE_DEAD_NAME;
    return 0;
  }
  IpcHold h;
  return port_type_in(g_task, name, type);
}

int port_type_task(uint32_t task, uint32_t name, uint32_t* type) {
  if (task == kTaskName) return port_type(name, type);
  IpcHold h;
  int t = target_task_locked(task);
  if (t < 0) return task_target_error(t);
  if (!name) return 15;
  if (name == kDead) {
    *type = TYPE_DEAD_NAME;
    return 0;
  }
  return port_type_in(t, name, type);
}

namespace {
// mach_port_request_notification on `name` in task t's space, under the IPC lock: the notify
// port is a right from this space (`notify_name`, `disposition`), as is the previous one
// handed back.
int port_request_notification_in(int t, uint32_t name, int32_t msgid, uint32_t sync,
                                 uint32_t notify_name, uint32_t disposition, uint32_t* previous) {
  if (notify_name && notify_name != kDead && result_type(disposition) != R_SEND_ONCE) return 17;
  uint32_t nid = 0;
  uint8_t right = R_NONE;
  if (notify_name && !copyin(notify_name, disposition, &nid, &right)) return 17;
  NotifyRef nref = make_notify_ref(nid);
  auto fail = [&](int kr) {
    if (notify_alive(nref)) notify_send_once(nref.port);
    return kr;
  };
  if (notify_name && !nref) return 20;  // KERN_INVALID_CAPABILITY
  if (!name || name == kDead) return fail(4);  // KERN_INVALID_ARGUMENT
  Entry* e = entry_in(t, name);
  if (!e) return fail(15);  // KERN_INVALID_NAME
  switch (msgid) {
    case 70: {  // NO_SENDERS
      if (!e->recv) return fail(17);
      Port& p = g->ports[e->port];
      uint32_t prev_name = 0;
      if (!try_insert_notify_prev(p.ns_notify, &prev_name)) return fail(3 /*KERN_NO_SPACE*/);
      p.ns_notify = nref;
      if (nref && p.srights == 0 && sync <= p.mscount) {
        p.ns_notify = {};
        notify(nref, 70, p.mscount);
      }
      *previous = prev_name;
      return 0;
    }
    case 72:  // DEAD_NAME
    case 66:  // SEND_POSSIBLE: queues here never fill; sync=0 still arms DEAD_NAME (XNU)
      if (!e->dead_urefs && e->port != kDead && e->sonce && !e->recv && !e->send_urefs &&
          !port_alive(e->port, e->port_gen)) {
        e->dead_urefs = e->sonce;
        e->sonce = 0;
        e->was_port = e->port;
        e->port = kDead;
        e->port_gen = 0;
      }
      if (e->dead_urefs || e->port == kDead) {
        // Only a send-possible request takes a name that is dead already, and is answered
        // at once; a dead-name request for one is refused, whatever `sync`
        // (tests/abi/deadname.c).
        // Taking a request back (no port given) finds none there and is no error.
        if (msgid == 72 && notify_name) return fail(4);  // KERN_INVALID_ARGUMENT
        if (nref) {
          e->dead_urefs++;  // the notification's own reference, as when the port dies later
          notify(nref, 72, name);
        }
        return 0;
      }
      if (!e->send_urefs && !e->recv && !e->sonce) return fail(17);
      {
        uint32_t idx = index_of(name);
        uint32_t prev_name = 0;
        if (!try_insert_notify_prev(e->dn_notify, &prev_name)) return fail(3 /*KERN_NO_SPACE*/);
        detach_dn_notify(t, idx, *e);
        *previous = prev_name;
        if (nref) {
          if (msgid == 66 && sync) {
            notify(nref, 66, name);  // fires at once when armed with sync
          } else {
            e->dn_notify = nref;
            if (rev(t)[e->port] != idx) so_dn_add(g->ports[e->port], t, idx);
          }
        }
      }
      return 0;
    case 69: {  // PORT_DESTROYED (on a receive right)
      if (!e->recv) return fail(17);
      Port& p = g->ports[e->port];
      uint32_t prev_name = 0;
      if (!try_insert_notify_prev(p.pd_notify, &prev_name)) return fail(3 /*KERN_NO_SPACE*/);
      p.pd_notify = nref;
      *previous = prev_name;
      return 0;
    }
    case 74:
      return 0;
    default:
      return fail(4);
  }
}
}  // namespace

int port_request_notification(uint32_t name, int32_t msgid, uint32_t sync, uint32_t notify_name,
                              uint32_t disposition, uint32_t* previous) {
  IpcHold h;
  *previous = 0;
  return port_request_notification_in(g_task, name, msgid, sync, notify_name, disposition, previous);
}

int port_request_notification_task(uint32_t task, uint32_t name, int32_t msgid, uint32_t sync,
                                   uint32_t notify_name, uint32_t disposition, uint32_t* previous) {
  if (task == kTaskName)
    return port_request_notification(name, msgid, sync, notify_name, disposition, previous);
  IpcHold h;
  *previous = 0;
  int t = target_task_locked(task);
  if (t < 0) return task_target_error(t);
  return port_request_notification_in(t, name, msgid, sync, notify_name, disposition, previous);
}

int port_get_attributes(uint32_t name, int32_t flavor, uint64_t info, uint64_t count_ptr) {
  IpcHold h;
  Entry* e = entry(name);
  if (!e) return 15;
  uint32_t cnt;
  memcpy(&cnt, reinterpret_cast<void*>(count_ptr), 4);
  int32_t out[10] = {};
  uint32_t n = 1;
  Port& p = g->ports[e->port == kDead ? 0 : e->port];
  switch (flavor) {
    case 1: out[0] = 1024; break;
    case 2:
      out[0] = p.nsets > 0;  // mps_pset: whether a set contains it, not how many
      out[1] = static_cast<int32_t>(p.seqno);
      out[2] = static_cast<int32_t>(p.mscount); out[3] = 1024; out[4] = static_cast<int32_t>(p.count);
      out[6] = p.srights > 0; out[8] = static_cast<bool>(p.ns_notify); n = 10; break;
    default: break;
  }
  if (n > cnt) n = cnt;
  memcpy(reinterpret_cast<void*>(info), out, n * 4);
  memcpy(reinterpret_cast<void*>(count_ptr), &n, 4);
  return 0;
}

int port_set_attributes(uint32_t, int32_t, const int32_t*, uint32_t) { return 0; }

int port_get_context(uint32_t name, uint64_t* context) {
  IpcHold h;
  Entry* e = entry(name);
  if (!e || !e->recv) return 15;
  *context = g->ports[e->port].context;
  return 0;
}

int port_set_context(uint32_t name, uint64_t context) {
  IpcHold h;
  Entry* e = entry(name);
  if (!e || !e->recv) return 15;
  g->ports[e->port].context = context;
  return 0;
}

int port_receive_waiters(int task, uint32_t name) {
  IpcHold h;
  if (task < 0 || task >= kMaxTasks || !g->tasks[task].used) return -1;
  Entry* e = entry_in(task, name);
  if (!e || !(e->recv || e->pset)) return -1;
  return static_cast<int>(g->ports[e->port].waiters.load(std::memory_order_relaxed));
}

bool port_is_receive(uint32_t name) {
  IpcHold h;
  Entry* e = entry(name);
  return e && (e->recv || e->pset);
}

static uint64_t io_notifier_create(uint32_t wake_port, mig::Kobj kind, uint64_t data) {
  IpcHold h;
  Entry* wake = entry(wake_port);
  if (!wake || wake->dead_urefs || (!wake->recv && !wake->send_urefs) ||
      g->ports[wake->port].kind != Kind::kNormal) return 0;
  g->ports[wake->port].srights++;
  const uint32_t id = alloc_port(Kind::kKobj);
  Port& notifier = g->ports[id];
  notifier.kobj = kind;
  notifier.interest_wake = port_key(wake->port);
  if (kind == mig::Kobj::kIoInterest) {
    notifier.interest_service = io_object_id(data);
  } else {
    notifier.kobj_data = data;
  }
  notifier.srights = 1;
  return port_key(id);
}

uint64_t io_interest_create(uint32_t wake_port, uint64_t service_node) {
  return io_notifier_create(wake_port, mig::Kobj::kIoInterest, service_node);
}

uint64_t io_matching_create(uint32_t wake_port, uint32_t iterator) {
  return io_notifier_create(wake_port, mig::Kobj::kIoIterator, iterator);
}

void io_interest_cancel(uint64_t key) {
  IpcHold h;
  drop_send(port_for_key(key));
}

bool io_interest_alive(uint64_t key) {
  IpcHold h;
  const uint32_t id = port_for_key(key);
  return id && port_for_key(g->ports[id].interest_wake);
}

bool io_interest_notify(uint64_t key, uint32_t msg_id, const void* body, uint32_t size) {
  IpcHold h;
  const uint32_t id = port_for_key(key);
  if (!id) return false;
  Port& notifier = g->ports[id];
  const uint32_t dest = port_for_key(notifier.interest_wake);
  if (!dest) return false;
  // One unread wakeup suffices: read the gauge or drain the matching iterator.
  if (notifier.interest_queued) return true;
  Msg* m = shm::make<Msg>();
  m->id = msg_id;
  m->dest_right = R_SEND;
  m->io_notifier = key;
  if (const uint32_t service = notifier.interest_service) {
    g->ports[service].srights++;
    m->bits = 0x80000000u;
    m->ndesc = 1;
    m->descs = shm::make<Desc>();
    m->descs[0].type = 0;
    m->descs[0].port = service;
    m->descs[0].right = R_SEND;
  }
  m->init_body(size);
  memcpy(m->body, body, size);
  if (notifier.interest_active) {
    notifier.interest_queued = true;
    enqueue(dest, m);
  } else {
    destroy_msg(notifier.interest_pending);
    notifier.interest_pending = m;
  }
  return true;
}

uint64_t kernel_send(uint32_t dest_name, uint32_t dest_disposition, const uint8_t* msg, uint32_t size,
                     uint64_t reply_notifier) {
  IpcHold h;
  const uint32_t notifier = port_for_key(reply_notifier);
  uint32_t dest_id;
  uint8_t right;
  if (!copyin(dest_name, dest_disposition, &dest_id, &right) || !dest_id || dest_id == kDead) {
    drop_send(notifier);
    return MACH_SEND_INVALID_DEST;
  }
  uint32_t bits, id;
  memcpy(&bits, msg, 4);
  memcpy(&id, msg + 20, 4);
  Msg* m;
  uint64_t r = copyin_msg(msg, size, bits & ~0x1F1Fu, 0, id, Sender::kKernel, &m);
  if (r) {
    release_right(dest_id, right);
    drop_send(notifier);
    return r;
  }
  m->dest_right = right;
  if (right == R_SEND) m->dest_send_port = dest_id;
  if (notifier) {
    m->descs[0].port = notifier;
    m->starts_io_interest = true;
  }
  enqueue(dest_id, m);
  return MACH_MSG_SUCCESS;
}

static __attribute__((noinline)) uint64_t serve_kobject_message(trap::Ctx& c, const MsgArgs& a,
                                                                mig::Kobj kind, uint64_t kdata,
                                                                int32_t kpid, uint8_t* buf) {
  mig::Request rq{a.bits, a.send_size, a.remote, a.local, a.voucher, a.id, buf + 24};
  rq.kobj_data = kdata;
  rq.kobj_pid = kpid;
  if (!mig::parse(rq)) return MACH_SEND_INVALID_DATA;
  uint8_t reply[4096 + 512];  // an io_connect_method reply carries up to 4096 bytes inband
  uint32_t rsize = 0;
  uint64_t reply_notifier = 0;
  mig::serve(c, kind, rq, reply, sizeof reply, &rsize, &reply_notifier);
  ILOG(kTrap, "  kobject %d id %u -> reply %u", static_cast<int>(kind), a.id, rsize);
  uint32_t local_disp = (a.bits >> 8) & 0x1F;
  if ((a.local && rsize) || reply_notifier) {
    uint64_t r = kernel_send(rsize ? a.local : 0, local_disp, reply, rsize, reply_notifier);
    if (r && a.local && rsize) {
      logf("ikernel: MIG %u reply to %#x failed: %#llx", a.id, a.local, (unsigned long long)r);
      return 0x10000009;  // MACH_SEND_INVALID_REPLY
    }
  }
  return MACH_MSG_SUCCESS;
}

uint64_t mach_msg(trap::Ctx& c, const MsgArgs& a) {
  if (a.options & 1) {
    if (a.send_size > kMaxSendSize) return MACH_SEND_TOO_LARGE;
    uint8_t* buf = reinterpret_cast<uint8_t*>(a.buf);
    uint32_t remote_disp = a.bits & 0x1F;
    mig::Kobj kind = mig::Kobj::kNone;
    uint64_t kdata = 0;
    int32_t kpid = -1;
    uint64_t send_err = MACH_MSG_SUCCESS;
    DeallocList deallocs;
    {
      IpcHold h;
      Entry* re = entry(a.remote);
      if (re && !re->dead_urefs && re->port != kDead && g->ports[re->port].kind == Kind::kKobj) {
        kind = g->ports[re->port].kobj;
        kdata = g->ports[re->port].kobj_data;
        if (kind == mig::Kobj::kTask || kind == mig::Kobj::kTaskName) {
          int slot = static_cast<int>(kdata);
          if (slot >= 0 && slot < kMaxTasks && g->tasks[slot].used) kpid = g->tasks[slot].pid;
        }
      } else {
        uint32_t dest_id;
        uint8_t right;
        if (!copyin(a.remote, remote_disp, &dest_id, &right) || !dest_id || dest_id == kDead) {
          Entry* de = entry(a.remote);
          ILOG(kMissing, "ikernel: pid %d send id %#x to %#x: invalid dest (%s, was port %u)",
               g->tasks[g_task].pid, a.id, a.remote,
               !de ? "no such name" : de->dead_urefs ? "dead name" : "no send right",
               de ? de->was_port : 0);
          send_err = MACH_SEND_INVALID_DEST;
        } else {
          Msg* m;
          send_err = copyin_msg(buf, a.send_size, a.bits, a.local, a.id, Sender::kTask, &m, &deallocs);
          if (!send_err) {
            m->dest_right = right == R_RECEIVE ? static_cast<uint8_t>(R_SEND) : right;
            if (right == R_SEND) m->dest_send_port = dest_id;
            enqueue(dest_id, m);
          } else {
            release_right(dest_id, right);
          }
        }
      }
    }
    deallocs.run();
    if (send_err) return send_err;
    if (kind != mig::Kobj::kNone) {
      uint64_t reply_err = serve_kobject_message(c, a, kind, kdata, kpid, buf);
      if (reply_err) return reply_err;
    }
  }
  if (a.options & 2) {
    int64_t timeout = (a.options & 0x100) ? static_cast<int64_t>(a.timeout_ms) : -1;
    uint32_t out_size = 0;
    return receive(a.rcv_name, a.options, reinterpret_cast<uint8_t*>(a.buf), a.rcv_size, timeout, &out_size);
  }
  return MACH_MSG_SUCCESS;
}

bool peek(uint32_t name, uint32_t* size, uint32_t* member_name) {
  IpcHold h;
  bool bad;
  uint32_t id = ready_port(name, &bad);
  if (!id) return false;
  if (size) *size = msg_size(g->ports[id].head);
  if (member_name) {
    uint32_t idx = rev(g_task)[id];
    *member_name = idx ? name_of(idx) : name;
  }
  return true;
}

uint64_t receive_into(uint32_t name, uint64_t options, uint64_t buf, uint32_t size, uint32_t* out_size,
                      uint32_t* out_member, bool* out_more) {
  return receive(name, options, reinterpret_cast<uint8_t*>(buf), size, 0, out_size, out_member,
                 out_more);
}

void set_ready_batch_hook(ReadyBatchHook hook) { g_batch_hook.store(hook, std::memory_order_release); }

void set_ready_hook(uint32_t name, ReadyHook hook, uint64_t cookie) {
  bool ready = false;
  {
    IpcHold h;
    Entry* e = entry(name);
    if (!e || e->port == kDead) return;
    g_hook.store(hook, std::memory_order_release);
    Port& p = g->ports[e->port];
    p.hook_task = g_task;
    p.hook_name = name;
    p.hook_cookie = cookie;
    p.hook_posted = false;
    ready = p.kind == Kind::kSet ? (p.ready_head != nullptr) : (p.head != nullptr);
  }
  start_watch();
  if (ready) hook(cookie);
}

void clear_ready_hook(uint32_t name, uint64_t cookie) {
  IpcHold h;
  Entry* e = entry(name);
  if (e && e->port != kDead) {
    Port& p = g->ports[e->port];
    if (p.hook_task == g_task && p.hook_cookie == cookie) p.hook_task = -1;
  }
}

uint32_t mk_timer_create() {
  IpcHold h;
  uint32_t id = try_alloc_port(Kind::kTimer);
  if (!id) return 0;  // MACH_PORT_NULL: the table is full
  return insert(id, R_RECEIVE);
}

int mk_timer_destroy(uint32_t name) {
  IpcHold h;
  Entry* e = entry(name);
  if (!e || g->ports[e->port].kind != Kind::kTimer) return 4;
  e->recv = false;
  kill_port(e->port);
  free_name(name);
  return 0;
}

int mk_timer_arm(uint32_t name, uint64_t deadline) {
  bool need_kick = false;
  {
    IpcHold h;
    Entry* e = entry(name);
    if (!e || g->ports[e->port].kind != Kind::kTimer) return 4;
    // A timer whose receive right another task put into this one's space (mach_port_insert_right)
    // is not in this process's list yet.
    if (g->ports[e->port].recv_task == g_task) {
      bool listed = g_ntimers == kRebuildTimers;
      for (uint32_t k = 0; k < g_ntimers && !listed; ++k) listed = g_timers[k] == e->port;
      if (!listed) track_timer(e->port);
    }
    g->ports[e->port].deadline = deadline;
    g->ports[e->port].armed = true;
    const uint64_t now_abs = commpage::absolute_time();
    const uint64_t now_mono = mono_now_ns();
    const uint64_t want_ns = deadline > now_abs ? abs_to_ns(deadline - now_abs) : 0;
    const uint64_t want_mono = saturating_add(now_mono, want_ns);
    if (!g_timer_started || deadline < g_timer_next_deadline ||
        g_timer_next_deadline <= now_abs || want_mono < g_timer_wake_mono_ns ||
        g_timer_wake_mono_ns <= now_mono) {
      g_timer_next_deadline = deadline;
      g_timer_wake_mono_ns = want_mono;
      need_kick = true;
    }
  }
  if (need_kick) kick_timer();
  return 0;
}

int mk_timer_cancel(uint32_t name, uint64_t* result_time) {
  IpcHold h;
  Entry* e = entry(name);
  if (!e || g->ports[e->port].kind != Kind::kTimer) return 4;
  Port& p = g->ports[e->port];
  if (result_time) *result_time = p.armed ? p.deadline : 0;
  p.armed = false;
  return 0;
}

}  // namespace idroid::ipc
