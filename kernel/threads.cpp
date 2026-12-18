// SPDX-License-Identifier: GPL-3.0-or-later

#include "threads.h"
#include "workqueue_pending.h"

#include <linux/futex.h>
#include <pthread.h>
#include <semaphore.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <atomic>
#include <new>
#include <cerrno>
#include <climits>
#include <cstring>
#include <ctime>

#include "cpu_topo.h"
#include "darwin.h"
#include "log.h"
#include "signals.h"
#include "vm.h"
#include "ipc.h"
#include "lock.h"
#include "kevent.h"


namespace idroid::threads {

Registration g_reg;
bool g_qos_nice = true;
int g_max_active_constrained_override = 0;
int g_fail_worker_create_count = 0;

namespace {
int g_base_nice = 0;           // the process's niceness at its start (inherited by forks)
bool g_nice_usable = false;    // qos_nice_init found it may go back to g_base_nice
thread_local int t_nice = INT_MIN;  // the delta this thread has (INT_MIN: not set here)

void set_nice_delta(int delta) {
  if (!g_nice_usable || delta == t_nice) return;
  if (setpriority(PRIO_PROCESS, static_cast<id_t>(syscall(SYS_gettid)), g_base_nice + delta) == 0) t_nice = delta;
}
}  // namespace

void qos_nice_init() {
  errno = 0;
  const int base = getpriority(PRIO_PROCESS, 0);
  if (base == -1 && errno) return;
  // Going back up to the base takes RLIMIT_NICE (Android's init gives every process 40).
  struct rlimit rl = {};
  if (getrlimit(RLIMIT_NICE, &rl) != 0) return;
  const bool back = rl.rlim_cur == RLIM_INFINITY || 20 - static_cast<long>(rl.rlim_cur) <= base;
  g_base_nice = base;
  g_nice_usable = g_qos_nice && back;
  if (g_qos_nice && !back)
    logf("ikernel: QoS niceness off: RLIMIT_NICE %ld would not let a thread back to nice %d",
         static_cast<long>(rl.rlim_cur), base);
}

// Milder than Android's own background (+10): XNU lends a waiter's QoS to the thread it waits
// on, which nothing here does, so a screen thread waiting on background work still gets it
// done at a third of a processor's share under full load, not a tenth.
constexpr int kNiceBackground = 6, kNiceUtility = 2;

void qos_nice_apply(uint32_t qos) {
  set_nice_delta(qos == 1 || qos == 2 ? kNiceBackground : qos == 3 ? kNiceUtility : 0);
}

void qos_nice_background(bool background) { set_nice_delta(background ? kNiceBackground : 0); }

namespace {

long futex(void* addr, int op, int val, const struct timespec* ts = nullptr) {
  return futex_call(addr, op, val, ts);
}

struct Worker;
thread_local Worker* t_worker = nullptr;
struct Start {
  GuestRegs regs;
  uint32_t port;
  uint64_t port_key = 0;
  uint32_t kevent_flags = 0;  // workqueue start: registers are built on the new thread
  Worker* worker = nullptr;
  uint32_t sigmask = 0;       // creator's Darwin signal mask (0 for workqueue threads)
  sem_t* ready = nullptr;     // only bsdthread_create waits for a live thread port
  bool suspended = false;     // PTHREAD_START_SUSPENDED: held until thread_resume
  bool whole_state = false;   // thread_create_running: starts at state, not regs
  GuestState state{};
};
void park_until_request(Worker* w);
bool wq_start_regs(Worker* w, uint32_t flags, GuestRegs* r);
void sync_worker_port(ThreadHost* th, Worker* w);

void* host_thread_main(void* arg) {
  Start s = *static_cast<Start*>(arg);
  delete static_cast<Start*>(arg);
  ThreadHost* th = thread_prepare();
  guest_signals_set_mask(th, s.sigmask);
  th->pthread_made = !s.whole_state;
  th->thread_port_key = s.port_key;
  __atomic_store_n(&th->thread_port, s.port, __ATOMIC_RELEASE);
  ILOG(kTrap, "  thread port %#x is host tid %d", s.port, th->host_tid);
  // A thread made by a background worker has its niceness: a plain thread starts at the
  // process's own (a worker's is set as it takes its work).
  if (!s.worker) qos_nice_apply(0);
  if (s.worker) {
    t_worker = s.worker;
    // A new workqueue thread: build its upcall here, where waiting is allowed.
    bool first = true;
    while (!wq_start_regs(s.worker, s.kevent_flags, &s.regs)) {
      park_until_request(s.worker);
      sync_worker_port(th, s.worker);
      first = false;
      s.kevent_flags = 0;
    }
    (void)first;
  }
  if (s.whole_state) {
    // No pthread: no TSD to publish the port in. x18 is the guest's TSD base here, which XNU
    // leaves 0 for a thread thread_create_running makes.
    s.state.x[18] = 0;
    th->tsd = 0;
    if (s.ready) sem_post(s.ready);
    idroid_enter_guest_state(&s.state.x[0]);
  }
  th->tsd = s.regs.x18;
  // XNU writes the thread's port into its TSD slot along with the TSD base.
  *reinterpret_cast<uint32_t*>(s.regs.x18 + g_reg.mach_thread_self_offset) = th->thread_port;
  // pthread_create_suspended_np: the creator sets the thread up and thread_resume's it. The
  // count is up before the creator learns of the thread, so its thread_resume finds it. A thread
  // the live table has no room for cannot be found, so it could never be resumed: it starts at
  // once (as every thread did before), rather than wait for ever.
  const bool hold = s.suspended && thread_registered(th);
  if (hold) __atomic_store_n(&th->suspend_count, 1, __ATOMIC_SEQ_CST);
  if (s.ready) sem_post(s.ready);
  for (int32_t c; hold && (c = __atomic_load_n(&th->suspend_count, __ATOMIC_SEQ_CST)) > 0;)
    futex(&th->suspend_count, FUTEX_WAIT_PRIVATE, c);
  idroid_enter_guest_regs(&s.regs.x[0]);
}

// ---- workqueue ------------------------------------------------------------------

constexpr uint64_t kWqStackSize = 512 * 1024;
constexpr uint64_t kPthreadTOffset = 12 * 1024;

constexpr uint64_t kKeventListLen = 16, kKevSize = 72, kKeventDataSize = 32 * 1024;
std::atomic<bool> g_kevent_requested[2];  // [0] normal, [1] manager
std::atomic<bool> g_manager_busy{false};  // one event manager thread at a time

struct Worker {
  uint64_t stack_base;  // guard page at stack_base
  uint64_t map_size = 0;
  uint32_t port;
  uint64_t port_key = 0;
  std::atomic<int> wake{0};
  Request req{};
  Worker* next_idle = nullptr;
  uint64_t serving_wl = 0;
  bool constrained = false;  // counted in g_constrained while it runs its request
  bool blocked = false;      // temporarily outside g_active_constrained while in BlockingGuard
};

// Collects idle workers to wake after releasing g_wq_lock so SYS_futex(FUTEX_WAKE) never runs
// while holding g_wq_lock and never races with returning workers trying to lock it.
struct WakeBatch {
  Worker* workers[64];
  int count = 0;

  static void wake_one(Worker* w) {
    w->wake.store(1, std::memory_order_release);
    futex(&w->wake, FUTEX_WAKE_PRIVATE, 1);
  }

  void push(Worker* w) {
    if (count < 64) workers[count++] = w;
    else wake_one(w);
  }

  void flush() {
    for (int i = 0; i < count; ++i) wake_one(workers[i]);
    count = 0;
  }
};

Lock g_wq_lock;
Worker* g_idle = nullptr;
constexpr int kMaxWorkers = 4096;
int g_nworkers = 0;

// XNU's admission: constrained requests (neither overcommit nor event delivery) run on
// at most wq_max_constrained_threads (WORKQUEUE_MAXTHREADS / 8) threads, blocked ones
// included, and at most ncpu runnable threads at once (matching XNU's wq_thactive_count):
// threads parked in BlockingGuard release their runnable slot so queued work still runs
// without spawning dozens of runnable workers on an 8-core SoC during dispatch_apply bursts.
constexpr int kMaxConstrained = 64;
constexpr int kMaxThreads = 512;  // WORKQUEUE_MAXTHREADS
int g_constrained = 0;
std::atomic<int> g_active_constrained{0};
constinit PendingRequests g_pending{};
constinit EventOverflow<kevent::kMaxKqs> g_event_overflow{};
std::atomic<int> g_npending_atomic{0};

int max_active_constrained() {
  int cap = g_max_active_constrained_override > 0 ? g_max_active_constrained_override
                                                  : cpu_topo::info().total;
  if (cap < 2) cap = 2;
  if (cap > kMaxConstrained) cap = kMaxConstrained;
  return cap;
}

// Under g_wq_lock. BlockingGuard also needs to see deferred event work.
void publish_pending() {
  g_npending_atomic.store(g_pending.size() + g_event_overflow.size(), std::memory_order_seq_cst);
}

bool take_pending(Request& rq) {
  if (!g_pending.size() && !g_event_overflow.size()) return false;
  const bool allow = g_constrained < kMaxConstrained &&
                     g_active_constrained.load(std::memory_order_seq_cst) < max_active_constrained();
  const bool found = g_event_overflow.pop(g_pending, allow, rq, g_kevent_requested);
  // A stale event reservation can be consumed even if no request is returned.
  publish_pending();
  return found;
}

uint32_t upcall_from_priority(uint64_t pp) {
  uint32_t qos_bits = static_cast<uint32_t>((pp >> 8) & 0x3fff);
  uint32_t qos = qos_bits ? static_cast<uint32_t>(__builtin_ctz(qos_bits)) + 1 : 4;  // default
  uint32_t f = 0x00040000 /*NEWSPI*/ | 0x00004000 /*PRIO_QOS*/ | (qos & 0xfff);
  if (pp & 0x80000000ull) f |= kFlagOvercommit;
  // The cooperative pool (Swift concurrency): the worker must come up marked as such,
  // or libdispatch drains the ordinary root queue of that QoS and the tasks never run.
  if (pp & 0x08000000ull) f |= 0x01000000;  // _PTHREAD_PRIORITY_COOPERATIVE_FLAG -> WQ_FLAG_THREAD_COOPERATIVE
  return f;
}

// Registers for entering _pthread_wqthread on a worker's stack. For a KEVENT upcall the
// events go below the pthread_t, their message data below them (xnu's layout), and
// `changes` (from THREAD_KEVENT_RETURN) are applied first. Returns false when a KEVENT
// upcall finds nothing to deliver.
bool wq_regs(const Worker& w, uint32_t flags, bool reuse, GuestRegs* out, uint64_t changes = 0,
             int nchanges = 0) {
  uint64_t self = w.stack_base + kWqStackSize + vm::kPage + kPthreadTOffset;
  GuestRegs r{};
  r.pc = g_reg.wqthread;
  r.x[0] = self;
  r.x[1] = w.port;
  r.x[2] = w.stack_base + vm::kPage;  // stack bottom (above the guard)
  r.x[3] = 0;
  r.x[5] = 0;
  r.sp = self & ~15ull;
  if (flags & kFlagWorkloop) {
    uint64_t list = self - kKeventListLen * kKevSize;
    uint64_t data = list - kKeventDataSize - 16;
    uint64_t left = 0;
    uint64_t id = w.serving_wl ? w.serving_wl : w.req.wl_id;
    int n = kevent::workloop_collect(id, changes, nchanges, list, data, kKeventDataSize, &left,
                                     reuse && w.serving_wl == id, w.port);
    if (n <= 0) {
      const_cast<Worker&>(w).serving_wl = 0;
      return false;
    }
    const_cast<Worker&>(w).serving_wl = id;
    r.x[3] = list;
    r.x[5] = static_cast<uint64_t>(n);
    r.sp = (data + left) & ~15ull;
  } else if (flags & kFlagKevent) {
    bool manager = flags & kFlagManager;
    uint64_t list = self - kKeventListLen * kKevSize;
    uint64_t data = list - kKeventDataSize;
    uint64_t left = 0;
    int n;
    if (manager) {
      // The event manager is exclusive: the thread that holds it (serving_wl == ~0)
      // keeps it until a collection finds nothing; others deliver nothing.
      if (w.serving_wl != ~0ull) {
        bool expected = false;
        if (!g_manager_busy.compare_exchange_strong(expected, true)) {
          // The busy manager rescans when it finishes; this request is spent (left set,
          // it would swallow every later manager request).
          g_kevent_requested[1].store(false);
          return false;
        }
      }
      const_cast<Worker&>(w).serving_wl = ~0ull;  // marks the manager thread
      g_kevent_requested[1].store(false);
      n = kevent::workq_collect(changes, nchanges, list, data, kKeventDataSize, &left, true);
      if (n <= 0) {
        const_cast<Worker&>(w).serving_wl = 0;
        g_manager_busy.store(false);
        if (kevent::workq_pending(true)) kevent_request(true);
        return false;
      }
    } else {
      g_kevent_requested[0].store(false);
      bool pending;
      n = kevent::workq_collect(changes, nchanges, list, data, kKeventDataSize, &left, false, &pending);
      if (pending) kevent_request(false);
      if (n <= 0) return false;
    }
    r.x[3] = list;
    r.x[5] = static_cast<uint64_t>(n);
    r.sp = (data + left) & ~15ull;
  } else if (nchanges) {
    kevent::workq_apply(changes, nchanges);
  }
  r.x[4] = flags | 0x00200000 /*TSD_BASE_SET*/ | (reuse ? 0x00020000 /*REUSE*/ : 0);
  r.x18 = self + g_reg.tsd_offset;
  *out = r;
  // (On the worker's own thread: its start, or its return for more work.) The manager
  // thread carries no QoS: the process's own niceness.
  qos_nice_apply((flags & 0x00004000 /*PRIO_QOS*/) ? (flags & 0xfff) : 0);
  return true;
}

Worker* new_worker() {
  uint64_t size = kWqStackSize + vm::kPage + kPthreadTOffset + g_reg.pthread_size;
  uint64_t base = 0x170000000ull;
  if (g_nworkers >= kMaxWorkers) return nullptr;
  if (vm::map_anon(&base, size, 0, 1 /*ANYWHERE*/, 3) != 0) return nullptr;
  vm::protect(base, vm::kPage, 0);  // guard
  auto* w = new Worker;
  w->stack_base = base;
  w->map_size = size;
  w->port = ipc::kobject_port(mig::Kobj::kThread, 0);
  w->port_key = ipc::kobject_key(w->port, mig::Kobj::kThread);
  ++g_nworkers;
  return w;
}

// Called with g_wq_lock held: hands the request to an idle worker (queued into `batch` to
// wake after unlock) or starts a new worker thread.
void start_worker(const Request& rq, WakeBatch* batch) {
  const bool constrained = rq.constrained();
  const int max_act = max_active_constrained();
  if (constrained && (g_constrained >= kMaxConstrained ||
                      g_active_constrained.load(std::memory_order_seq_cst) >= max_act)) {
    if (g_pending.push(rq)) {
      publish_pending();
      // Dekker re-check against BlockingGuard's lock-free decrement of g_active_constrained.
      if (g_constrained < kMaxConstrained &&
          g_active_constrained.load(std::memory_order_seq_cst) < max_act) {
        g_pending.undo_constrained_push();
        publish_pending();
      } else {
        return;
      }
    } else {
      logf("ikernel: workqueue: constrained request dropped (queue full)");
      return;
    }
  }
  if (!g_idle && g_nworkers >= kMaxThreads) {
    if (g_event_overflow.push(g_pending, rq))
      publish_pending();
    else if (rq.upcall_flags & kFlagKevent)
      logf("ikernel: workqueue: unexpected duplicate event reservation");
    return;
  }
  if (constrained) {
    ++g_constrained;
    g_active_constrained.fetch_add(1, std::memory_order_seq_cst);
  }
  if (Worker* w = g_idle) {
    g_idle = w->next_idle;
    w->constrained = constrained;
    w->blocked = false;
    w->req = rq;
    batch->push(w);
    return;
  }
  Worker* w = new_worker();
  if (!w) {
    if (constrained) {
      --g_constrained;
      g_active_constrained.fetch_sub(1, std::memory_order_seq_cst);
    }
    logf("ikernel: workqueue: no worker available");
    return;
  }
  const uint32_t init_port = w->port;
  auto* s = new Start{{}, init_port, w->port_key};
  s->kevent_flags = rq.upcall_flags;
  s->worker = w;
  w->constrained = constrained;
  w->blocked = false;
  w->req = rq;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  pthread_attr_setstacksize(&attr, 64 * 1024);
  pthread_t t;
  int create_err = 0;
  if (g_fail_worker_create_count > 0) {
    --g_fail_worker_create_count;
    create_err = EAGAIN;
  } else {
    create_err = create_host_thread(&t, &attr, host_thread_main, s);
  }
  if (create_err != 0) {
    delete s;
    if (constrained) {
      --g_constrained;
      g_active_constrained.fetch_sub(1, std::memory_order_seq_cst);
    }
    ipc::kobject_destroy(w->port);
    ipc::port_deallocate(w->port);
    vm::deallocate(w->stack_base, w->map_size);
    --g_nworkers;
    delete w;
    logf("ikernel: workqueue: thread failed");
    pthread_attr_destroy(&attr);
    return;
  }
  pthread_attr_destroy(&attr);
  ILOG(kTrap, "  workq: new worker port %#x flags %#x", init_port, rq.upcall_flags);
}

// Ensures a workqueue worker still carries a live send right to its thread kobject and keeps
// w->port (and any active workloop servicer/owner record) synchronized with th->thread_port
// if the guest dropped its send right or M_thread_self_trap restored a new port name.
void sync_worker_port(ThreadHost* th, Worker* w) {
  uint32_t old_port = w->port;
  uint32_t cur = th->thread_port;
  uint64_t cur_key = cur ? ipc::kobject_key(cur, mig::Kobj::kThread) : 0;
  if (!w->port_key || cur_key != w->port_key) {
    cur = ipc::kobject_copyout_send(w->port_key, mig::Kobj::kThread);
    if (!cur) {
      if (cur_key && cur_key == th->thread_port_key) {
        cur = th->thread_port;
        w->port_key = cur_key;
      } else {
        cur = ipc::kobject_port(mig::Kobj::kThread, 0);
        w->port_key = ipc::kobject_key(cur, mig::Kobj::kThread);
      }
    }
    th->thread_port_key = w->port_key;
    __atomic_store_n(&th->thread_port, cur, __ATOMIC_RELEASE);
  }
  if (old_port != cur) {
    if (w->serving_wl && w->serving_wl != ~0ull)
      kevent::workloop_rebind_thread(w->serving_wl, old_port, cur);
    w->port = cur;
  }
}

// Blocks until start_worker hands this worker a request (w->req).
void park_until_request(Worker* w) {
  t_constrained_worker = false;
  {
    Hold h(g_wq_lock);
    if (w->constrained) {
      --g_constrained;
      if (!w->blocked) g_active_constrained.fetch_sub(1, std::memory_order_seq_cst);
      w->constrained = false;
      w->blocked = false;
    }
    // A waiting request this thread may run: take it instead of parking.
    if (take_pending(w->req)) {
      const bool c = w->req.constrained();
      if (c) {
        ++g_constrained;
        g_active_constrained.fetch_add(1, std::memory_order_seq_cst);
      }
      w->constrained = c;
      w->blocked = false;
      t_constrained_worker = c;
      return;
    }
    w->wake.store(0, std::memory_order_release);
    w->next_idle = g_idle;
    g_idle = w;
  }
  while (!w->wake.load(std::memory_order_acquire))
    futex(&w->wake, FUTEX_WAIT_PRIVATE, 0);
  t_constrained_worker = w->constrained;
}

void wake_pending_after_block() {
  const int saved_errno = errno;
  WakeBatch batch;
  {
    Hold h(g_wq_lock);
    if (!g_idle && g_nworkers >= kMaxThreads) {
      errno = saved_errno;
      return;
    }
    Request rq;
    if (take_pending(rq)) start_worker(rq, &batch);
  }
  batch.flush();
  errno = saved_errno;
}

void blocking_enter_impl(bool* active) {
  Worker* w = t_worker;
  if (!w || !w->constrained || w->blocked) return;
  w->blocked = true;
  *active = true;
  g_active_constrained.fetch_sub(1, std::memory_order_seq_cst);
  if (__builtin_expect(g_npending_atomic.load(std::memory_order_seq_cst) > 0, 0))
    wake_pending_after_block();
}

void blocking_leave_impl(bool active) {
  if (!active) return;
  Worker* w = t_worker;
  if (!w || !w->blocked) return;
  w->blocked = false;
  if (w->constrained) g_active_constrained.fetch_add(1, std::memory_order_seq_cst);
}

struct BlockingHookInit {
  BlockingHookInit() {
    g_blocking_enter = blocking_enter_impl;
    g_blocking_leave = blocking_leave_impl;
  }
} g_blocking_hook_init;

bool wq_start_regs(Worker* w, uint32_t flags, GuestRegs* r) {
  t_constrained_worker = w->constrained;
  if (!flags) flags = w->req.upcall_flags;
  return wq_regs(*w, flags, false, r);
}

void restart(trap::Ctx& c, const GuestRegs& r) {
  auto& m = c.uc->uc_mcontext;
  for (int i = 0; i < 31; ++i) m.regs[i] = 0;
  for (int i = 0; i < 8; ++i) m.regs[i] = r.x[i];
  m.regs[18] = r.x18;
  m.sp = r.sp;
  m.pc = r.pc;
  c.th->tsd = r.x18;
  *reinterpret_cast<uint32_t*>(r.x18 + g_reg.mach_thread_self_offset) = c.th->thread_port;
}

// WQOPS_THREAD_RETURN / THREAD_KEVENT_RETURN: apply returned changes, deliver more
// events at once if there are some, else park until a request arrives and restart
// _pthread_wqthread with REUSE by rewriting the saved context. Returns false when
// called from a non-workqueue thread (or a forked child whose worker table was reset).
bool park_worker(trap::Ctx& c, uint64_t changes, int nchanges, bool kevent_thread, bool workloop = false) {
  Worker* w = t_worker;
  if (!w || !c.th) return false;
  sync_worker_port(c.th, w);
  GuestRegs r;
  if (workloop) {
    // Same workloop again if it still has work (its changes applied first).
    if (wq_regs(*w, w->req.upcall_flags | kFlagWorkloop | kFlagKevent, true, &r, changes, nchanges)) {
      restart(c, r);
      return true;
    }
    w->serving_wl = 0;
    while (true) {
      park_until_request(w);
      sync_worker_port(c.th, w);
      if (wq_regs(*w, w->req.upcall_flags, true, &r)) break;
    }
    restart(c, r);
    return true;
  }
  if (kevent_thread && wq_regs(*w, w->req.upcall_flags | kFlagKevent, true, &r, changes, nchanges)) {
    // more events of the same kind: deliver at once
    restart(c, r);
    return true;
  }
  if (!kevent_thread && nchanges) {
    GuestRegs ignored;
    wq_regs(*w, 0, true, &ignored, changes, nchanges);
  }
  while (true) {
    park_until_request(w);
    sync_worker_port(c.th, w);
    if (wq_regs(*w, w->req.upcall_flags, true, &r)) break;
  }
  restart(c, r);
  return true;
}

}  // namespace

void workloop_request(uint64_t id, int32_t qos) {
  // Called with the kevent lock held; one request per idle workloop (it is marked as
  // being served when a thread collects it).
  uint32_t q = 4;
  uint32_t qos_bits = static_cast<uint32_t>((static_cast<uint32_t>(qos) >> 8) & 0x3fff);
  if (qos_bits) q = static_cast<uint32_t>(__builtin_ctz(qos_bits)) + 1;
  ILOG(kTrap, "  workq: workloop %#llx request qos %u", (unsigned long long)id, q);
  WakeBatch batch;
  {
    Hold h(g_wq_lock);
    Request rq{0x00040000 | 0x00004000 | q | kFlagKevent | kFlagWorkloop, id};
    start_worker(rq, &batch);
  }
  batch.flush();
}

int active_constrained_count() { return g_active_constrained.load(std::memory_order_seq_cst); }

int worker_count() {
  Hold h(g_wq_lock);
  return g_nworkers;
}

void reset_after_fork() {
  t_worker = nullptr;
  t_constrained_worker = false;
  // The child's one thread may be a background worker's copy: the process's own niceness.
  t_nice = INT_MIN;
  qos_nice_apply(0);
  new (&g_wq_lock) Lock();
  g_idle = nullptr;
  g_nworkers = 0;
  g_constrained = 0;
  g_active_constrained.store(0, std::memory_order_relaxed);
  g_pending.clear();
  g_event_overflow.clear();
  g_npending_atomic.store(0, std::memory_order_relaxed);
  g_kevent_requested[0].store(false);
  g_kevent_requested[1].store(false);
  g_manager_busy.store(false);  // The parent's event manager cannot collect for the child.
  threads_retired_reset();
}

void kill_others() {
  ILOG(kMissing, "execve: other threads of the old image are not stopped");
}

void kevent_request(bool manager) {
  if (manager && g_manager_busy.load()) return;  // the busy manager collects on return
  if (g_kevent_requested[manager].load()) return;
  WakeBatch batch;
  {
    Hold h(g_wq_lock);
    // Publish the reservation and enqueue together: a returning worker
    // must not spend a new reservation on an old slot mid-enqueue.
    if (g_kevent_requested[manager].exchange(true)) return;
    ILOG(kTrap, "  workq: kevent request%s", manager ? " (manager)" : "");
    // The manager thread carries no QoS; a kevent thread runs at default QoS (4).
    start_worker(Request{manager ? (0x00040000 | kFlagKevent | kFlagManager)
                                 : (0x00040000 | 0x00004000 | 4 | kFlagKevent)},
                 &batch);
  }
  batch.flush();
}

namespace {
int start(Start* s) {
  sem_t ready;
  if (sem_init(&ready, 0, 0)) {
    int err = errno;
    delete s;
    return err;
  }
  s->ready = &ready;
  if (ThreadHost* cur = current_thread()) s->sigmask = cur->guest_sigmask;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  pthread_attr_setstacksize(&attr, 64 * 1024);
  pthread_t t;
  int err = create_host_thread(&t, &attr, host_thread_main, s);
  pthread_attr_destroy(&attr);
  if (err) {
    delete s;
  } else {
    // A decoder may query the port as soon as pthread_create returns. The host pthread
    // existing is not enough: thread_prepare must have registered it and the child must
    // have published both its port and the TSD slot pthread_join reads.
    while (sem_wait(&ready))
      if (errno != EINTR) fatal("waiting for guest thread");
  }
  sem_destroy(&ready);
  return err;
}
}  // namespace

int spawn(const GuestRegs& r, uint32_t port, bool suspended) {
  auto* s = new Start{r, port, ipc::kobject_key(port, mig::Kobj::kThread)};
  s->suspended = suspended;
  return start(s);
}

int spawn_state(const GuestState& st, uint32_t port) {
  auto* s = new Start{GuestRegs{}, port, ipc::kobject_key(port, mig::Kobj::kThread)};
  s->whole_state = true;
  s->state = st;
  return start(s);
}

// bsdthread_create(func, func_arg, stack, pthread, flags)
trap::Sys bsdthread_create(trap::Ctx& c, const uint64_t* a) {
  uint32_t flags = static_cast<uint32_t>(a[4]);
  if (!(flags & 0x01000000)) return trap::Sys::fail(darwin::EINVAL_);  // PTHREAD_START_CUSTOM
  const bool suspended = flags & 0x20000000u;                          // PTHREAD_START_SUSPENDED
  flags &= ~0x20000000u;
  flags |= 0x10000000;                                                 // TSD_BASE_SET
  uint32_t port = ipc::kobject_port(mig::Kobj::kThread, 0);
  GuestRegs r{};
  r.pc = g_reg.thread_start;
  r.x[0] = a[3];  // pthread_t
  r.x[1] = port;
  r.x[2] = a[0];  // func
  r.x[3] = a[1];  // arg
  r.x[4] = a[2];  // stack
  r.x[5] = flags;
  r.sp = a[2];
  r.x18 = a[3] + g_reg.tsd_offset;
  ILOG(kTrap, "  bsdthread_create: port %#x pthread %#llx sig %#llx flags %#x", port,
       (unsigned long long)a[3], (unsigned long long)*reinterpret_cast<uint64_t*>(a[3]), flags);
  if (int err = spawn(r, port, suspended)) {
    ipc::kobject_destroy(port);
    ipc::port_deallocate(port);
    return trap::Sys::fail(darwin::err(err));
  }
  return trap::Sys::ok(a[3]);
}

// bsdthread_terminate(stackaddr, size, kthport, sem)
trap::Sys bsdthread_terminate(trap::Ctx& c, const uint64_t* a) {
  if (a[0] && a[1]) vm::deallocate(a[0], a[1]);
  if (a[3]) ipc::semaphore_signal(static_cast<uint32_t>(a[3]), false);
  // The thread is gone: so is its port, and the right libpthread kept for it (a[2]) is
  // released, as XNU does here.
  if (a[2]) {
    ipc::kobject_destroy(static_cast<uint32_t>(a[2]));
    ipc::port_deallocate(static_cast<uint32_t>(a[2]));
  }
  if (gettid() == getpid()) {
    // The main thread (dispatch_main): a host leader that exits turns the process into
    // a zombie in /proc while its threads run on. Park it instead.
    while (true) pause();
  }
  if (t_worker && t_worker->constrained) {
    {
      Hold h(g_wq_lock);
      if (t_worker->constrained) {
        --g_constrained;
        if (!t_worker->blocked) g_active_constrained.fetch_sub(1, std::memory_order_seq_cst);
        t_worker->constrained = false;
        t_worker->blocked = false;
      }
    }
    t_constrained_worker = false;
    if (g_npending_atomic.load(std::memory_order_seq_cst) > 0) wake_pending_after_block();
  }
  thread_retire();
  pthread_exit(nullptr);
}

// workq_kernreturn(options, item, affinity, prio)
trap::Sys workq_kernreturn(trap::Ctx& c, const uint64_t* a) {
  uint32_t op = static_cast<uint32_t>(a[0]);
  switch (op) {
    case 0x020:  // WQOPS_QUEUE_REQTHREADS(n = a[2], priority = a[3])
    case 0x030: {
      int n = static_cast<int>(a[2]);
      Request rq{upcall_from_priority(a[3])};
      WakeBatch batch;
      {
        Hold h(g_wq_lock);
        for (int i = 0; i < n; ++i) start_worker(rq, &batch);
      }
      batch.flush();
      return trap::Sys::ok();
    }
    case 0x004:  // WQOPS_THREAD_RETURN: park; never returns to the caller
      if (!park_worker(c, 0, 0, false)) return trap::Sys::fail(darwin::EINVAL_);
      return trap::Sys::ok(c.x()[0], c.x()[1]);  // keeps the new x0/x1
    case 0x100:  // WQOPS_THREAD_WORKLOOP_RETURN(eventlist, nevents)
      if (!park_worker(c, a[1], static_cast<int>(a[2]), false, true))
        return trap::Sys::fail(darwin::EINVAL_);
      return trap::Sys::ok(c.x()[0], c.x()[1]);
    case 0x040:  // WQOPS_THREAD_KEVENT_RETURN(eventlist, nevents)
      if (!park_worker(c, a[1], static_cast<int>(a[2]), true))
        return trap::Sys::fail(darwin::EINVAL_);
      return trap::Sys::ok(c.x()[0], c.x()[1]);
    case 0x010:  // QUEUE_NEWSPISUPP
    case 0x080:  // SET_EVENT_MANAGER_PRIORITY
    case 0x400:  // SETUP_DISPATCH
      return trap::Sys::ok();
    case 0x200:  // SHOULD_NARROW
      return trap::Sys::ok(0);
    default:
      ILOG(kMissing, "workq_kernreturn op %#x", op);
      return trap::Sys::fail(darwin::ENOTSUP_);
  }
}

}  // namespace idroid::threads
