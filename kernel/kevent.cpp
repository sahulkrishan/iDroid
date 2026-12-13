// SPDX-License-Identifier: GPL-3.0-or-later

#include "kevent.h"

#include <fcntl.h>
#include <pthread.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <new>
#include <climits>
#include <cstring>
#include <ctime>

#include "commpage.h"
#include "darwin.h"
#include "ipc.h"
#include "lock.h"
#include "log.h"
#include "proc.h"
#include "shm.h"
#include "signals.h"
#include "threads.h"
#include "vm.h"

namespace idroid::kevent {
namespace {

namespace d = idroid::darwin;

enum : int16_t {
  EVFILT_READ = -1, EVFILT_WRITE = -2, EVFILT_VNODE = -4, EVFILT_PROC = -5, EVFILT_SIGNAL = -6,
  EVFILT_TIMER = -7, EVFILT_MACHPORT = -8, EVFILT_FS = -9, EVFILT_USER = -10, EVFILT_VM = -12,
  EVFILT_SOCK = -13, EVFILT_MEMORYSTATUS = -14, EVFILT_EXCEPT = -15, EVFILT_WORKLOOP = -17,
};
enum : uint16_t {
  EV_ADD = 0x1, EV_DELETE = 0x2, EV_ENABLE = 0x4, EV_DISABLE = 0x8, EV_ONESHOT = 0x10,
  EV_CLEAR = 0x20, EV_RECEIPT = 0x40, EV_DISPATCH = 0x80, EV_UDATA_SPECIFIC = 0x100,
  EV_ERROR = 0x4000, EV_EOF = 0x8000,
};
enum : uint32_t {
  KEVENT_FLAG_IMMEDIATE = 0x1, KEVENT_FLAG_ERROR_EVENTS = 0x2, KEVENT_FLAG_STACK_DATA = 0x8,
  KEVENT_FLAG_WORKQ = 0x20, KEVENT_FLAG_WORKQ_MANAGER = 0x200, KEVENT_FLAG_WORKLOOP = 0x400,
};
constexpr uint32_t NOTE_TRIGGER = 0x01000000;
constexpr int32_t kManagerQos = 0x02000000;  // _PTHREAD_PRIORITY_EVENT_MANAGER_FLAG
bool is_manager(int32_t qos) { return qos & kManagerQos; }
constexpr uint32_t MACH_RCV_MSG = 0x2;

// kevent_qos_s, the widest form; the narrow ones convert to it.
struct Kev {
  uint64_t ident;
  int16_t filter;
  uint16_t flags;
  int32_t qos;
  uint64_t udata;
  uint32_t fflags;
  uint32_t xflags;
  int64_t data;
  uint64_t ext[4];
};
static_assert(sizeof(Kev) == 72);

struct Knote {
  bool used;
  int kq;
  Kev kev;           // as registered (ident, filter, flags, fflags, data, udata, ext)
  bool enabled;
  bool active;       // condition holds / fired and not yet delivered
  int64_t fired;     // timers: expirations; user: pending
  uint64_t deadline; // timers (mach absolute)
  uint64_t interval; // timers, in absolute ticks (0: one-shot)
  bool in_epoll;
  int edge_fd = -1;
  uint64_t edge_token;
  bool sock_connected;  // EVFILT_SOCK: connect completed, now watching for disconnect
  bool wl_woken;     // workloop sync waiter: SYNC_WAKE arrived
  uint32_t p_execs, p_forks;  // EVFILT_PROC: the target's counters when last seen
  uint32_t p_pending;         // EVFILT_PROC: NOTE_* bits not yet delivered
  int32_t p_status;           // its exit status
  bool busy;                  // being produced (g_lock may be dropped meanwhile)
  bool dying;                 // being dropped (g_lock may be dropped meanwhile)
  bool defer_delete;          // a delete was answered EINPROGRESS (the owner acknowledges)
  uint32_t wait_token;        // a SYNC_WAIT knote: its waiter's token (0 once the slot is reused)
  uint32_t delivered;         // events handed out (diagnostics)
  uint32_t activations;       // activate() calls: tells one that came while g_lock was dropped
  uint16_t kq_prev, kq_next;  // 1-based intrusive doubly-linked list on owning Kq (0 = null)
  int16_t timer_pos = -1;     // index in g_timer_knotes (-1 = not listed)
};

struct Kq {
  bool used;
  bool workq;
  int fd;  // the eventfd that stands for this kqueue in the fd table
  std::atomic<uint32_t> seq;
  std::atomic<uint32_t> waiters;
  uint16_t knote_head;  // 1-based head of knotes attached to this Kq (0 = empty)
  uint64_t wl_id;    // workloops: the dynamic kqueue id (libdispatch's wlh)
  bool servicing;    // a workloop thread owns it
  uint32_t servicer; // that thread's port
  bool requested;    // a thread has been asked for and has not collected yet
  int32_t wl_qos;
  uint32_t owner;    // NOTE_WL_DISCOVER_OWNER: the thread holding the queue (no servicer
                     // is started for the thread request while another thread owns it)
  bool held;         // made by kqueue_workloop_ctl and not destroyed yet
};

constexpr int kMaxKnotes = 16384;
constexpr int kMaxKqs = 4096;
constexpr int kWlHash = 8192;  // power of 2, >= 2 * kMaxKqs
constexpr uint32_t NOTE_WL_THREAD_REQUEST = 0x1, NOTE_WL_SYNC_WAIT = 0x4, NOTE_WL_SYNC_WAKE = 0x8,
                   NOTE_WL_END_OWNERSHIP = 0x20, NOTE_WL_DISCOVER_OWNER = 0x80,
                   NOTE_WL_IGNORE_ESTALE = 0x100, NOTE_WL_DISCOVER_INTERMEDIATE = 0x200;
// Per-knote sync-wait futexes so NOTE_WL_SYNC_WAKE wakes only its own waiter instead of
// thundering-herding every thread sleeping on any workloop in the process.
std::atomic<uint32_t> g_wl_seq[kMaxKnotes];
uint32_t g_wl_waiters[kMaxKnotes];
Knote g_knotes[kMaxKnotes];
// One past the highest knote slot this process has used (slots are handed out lowest
// first, so the used ones sit at the bottom): what a scan of the table has to cover. The
// table is megabytes; a process has tens to hundreds of knotes.
int g_knote_end;
int g_free_knote_hint;
Kq g_kqs[kMaxKqs];
int g_kq_end;
// Open-addressed map from workloop id (wl_id != 0) to kq index + 1 (0 = empty, -1 = tombstone).
int32_t g_wl_hash[kWlHash];
int g_wl_tombstones;
Lock g_lock;
int g_workq_kq = -1;

// Collects futex wakes under g_lock and flushes them after g_lock is released so woken
// threads don't immediately contend on g_lock.
struct KevWakeBatch {
  static constexpr int kMax = 32;
  struct Item { std::atomic<uint32_t>* addr; bool all; };
  Item items[kMax];
  int n = 0;
  void push(std::atomic<uint32_t>* w, bool all) {
    for (int i = 0; i < n; ++i) {
      if (items[i].addr == w) {
        if (all) items[i].all = true;
        return;
      }
    }
    if (n < kMax) items[n++] = {w, all};
    else futex_call(w, FUTEX_WAKE_PRIVATE, all ? INT_MAX : 1);
  }
  void flush() {
    for (int i = 0; i < n; ++i)
      futex_call(items[i].addr, FUTEX_WAKE_PRIVATE, items[i].all ? INT_MAX : 1);
    n = 0;
  }
};
thread_local KevWakeBatch* g_kev_wakes = nullptr;

inline void queue_wake(std::atomic<uint32_t>* w, bool all) {
  if (g_kev_wakes) g_kev_wakes->push(w, all);
  else futex_call(w, FUTEX_WAKE_PRIVATE, all ? INT_MAX : 1);
}

inline void temp_unlock() {
  KevWakeBatch* b = g_kev_wakes;
  g_lock.unlock();
  if (b && b->n > 0) b->flush();
}

struct KevHold {
  KevWakeBatch batch;
  KevWakeBatch* prev;
  KevHold() : prev(g_kev_wakes) {
    g_lock.lock();
    g_kev_wakes = &batch;
  }
  ~KevHold() {
    g_kev_wakes = prev;
    g_lock.unlock();
    batch.flush();
  }
  KevHold(const KevHold&) = delete;
  KevHold& operator=(const KevHold&) = delete;
};

inline uint32_t wl_slot_hash(uint64_t id) {
  id ^= id >> 30;
  id *= 0xbf58476d1ce4e5b9ull;
  id ^= id >> 27;
  return static_cast<uint32_t>(id) & (kWlHash - 1);
}

void wl_hash_rebuild() {
  for (auto& v : g_wl_hash)
    if (v) v = 0;
  g_wl_tombstones = 0;
  for (int i = 0; i < g_kq_end; ++i) {
    if (!g_kqs[i].used || !g_kqs[i].wl_id) continue;
    uint32_t h = wl_slot_hash(g_kqs[i].wl_id);
    while (g_wl_hash[h] > 0) h = (h + 1) & (kWlHash - 1);
    g_wl_hash[h] = i + 1;
  }
}

int wl_hash_find(uint64_t id) {
  if (!id) return -1;
  uint32_t h = wl_slot_hash(id);
  for (int probe = 0; probe < kWlHash; ++probe) {
    int32_t v = g_wl_hash[h];
    if (v == 0) return -1;
    if (v > 0 && g_kqs[v - 1].used && g_kqs[v - 1].wl_id == id) return v - 1;
    h = (h + 1) & (kWlHash - 1);
  }
  return -1;
}

void wl_hash_insert(uint64_t id, int kq) {
  if (!id) return;
  if (g_wl_tombstones > kWlHash / 4) wl_hash_rebuild();
  uint32_t h = wl_slot_hash(id);
  int first_tomb = -1;
  for (int probe = 0; probe < kWlHash; ++probe) {
    int32_t v = g_wl_hash[h];
    if (v == 0) {
      if (first_tomb >= 0) { g_wl_hash[first_tomb] = kq + 1; --g_wl_tombstones; }
      else g_wl_hash[h] = kq + 1;
      return;
    }
    if (v < 0 && first_tomb < 0) first_tomb = static_cast<int>(h);
    h = (h + 1) & (kWlHash - 1);
  }
  wl_hash_rebuild();
}

int g_epoll = -1;
pthread_t g_epoll_thread;
constexpr int kSockBits = 1024;
uint64_t g_sock_connecting[kSockBits / 64];
// A sparse set of unconnected streams. A dup shares the socket's serial even
// after the original descriptor is closed, including above kSockBits.
struct WaitingSocket { int fd; uint64_t serial; };
WaitingSocket g_waiting[kMaxKnotes];
int g_nwaiting;
uint64_t g_next_socket;
int16_t g_timer_knotes[kMaxKnotes];
int g_ntimer_knotes = 0;
uint64_t g_timer_next_deadline = UINT64_MAX;
uint64_t g_timer_wake_mono_ns = UINT64_MAX;
std::atomic<uint64_t> g_ever_tracked_fd[16];
std::atomic<int> g_nwaiting_atomic{0};
std::atomic<uint32_t> g_timer_seq{0};
pthread_t g_timer_thread;
bool g_threads_started = false;

inline void mark_tracked_fd(int fd) {
  if (fd >= 0 && fd < 1024)
    g_ever_tracked_fd[fd >> 6].fetch_or(1ull << (fd & 63), std::memory_order_seq_cst);
}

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

inline void sync_waiting_count() {
  g_nwaiting_atomic.store(g_nwaiting, std::memory_order_release);
}

void timer_list_add(int i) {
  Knote& k = g_knotes[i];
  if (k.timer_pos >= 0 || g_ntimer_knotes >= kMaxKnotes) return;
  k.timer_pos = static_cast<int16_t>(g_ntimer_knotes);
  g_timer_knotes[g_ntimer_knotes++] = static_cast<int16_t>(i);
}

void timer_list_remove(int i) {
  Knote& k = g_knotes[i];
  int pos = k.timer_pos;
  if (pos < 0) return;
  int last = --g_ntimer_knotes;
  if (pos != last) {
    int moved = g_timer_knotes[last];
    g_timer_knotes[pos] = static_cast<int16_t>(moved);
    g_knotes[moved].timer_pos = static_cast<int16_t>(pos);
  }
  k.timer_pos = -1;
}

uint64_t ns_to_abs(uint64_t ns) { return ns * commpage::kTimebaseDenom / commpage::kTimebaseNumer; }

void signal_kq(int kq);

// Called with g_lock held when a knote's condition becomes true.
void activate(int i) {
  Knote& k = g_knotes[i];
  if (!k.used) return;
  k.active = true;
  k.activations++;
  if (!k.enabled) return;
  Kq& q = g_kqs[k.kq];
  if (q.wl_id) {
    if (!q.servicing && !q.requested && !q.owner) {
      q.requested = true;
      threads::workloop_request(q.wl_id, q.wl_qos);
    }
  } else if (q.workq) {
    threads::kevent_request(is_manager(k.kev.qos));
  } else {
    signal_kq(k.kq);
  }
}

void signal_kq(int kq) {
  Kq& q = g_kqs[kq];
  if (q.workq) return;  // activate() asks for the right kind of workqueue thread
  q.seq.fetch_add(1, std::memory_order_release);
  if (q.waiters.load(std::memory_order_relaxed) > 0) queue_wake(&q.seq, true);
  uint64_t one = 1;
  if (q.fd >= 0) { ssize_t r = write(q.fd, &one, 8); (void)r; }
}

void port_ready_locked(int i) {
  if (log_on(Log::kTrap) && i >= 0 && i < kMaxKnotes) {
    Knote& k = g_knotes[i];
    Kq& q = g_kqs[k.kq];
    logf("  port ready: knote %d used %d ident %#llx filter %d enabled %d flags %#x kq %d wl %#llx servicing %d (port %#x) requested %d owner %#x",
         i, k.used, (unsigned long long)k.kev.ident, k.kev.filter, k.enabled, k.kev.flags, k.kq,
         (unsigned long long)q.wl_id, q.servicing, q.servicer, q.requested, q.owner);
  }
  activate(i);
}

void port_ready(uint64_t cookie) {
  // From the IPC watcher thread: do not call back into the IPC layer here.
  KevHold h;
  port_ready_locked(static_cast<int>(cookie));
}

void ports_ready(const uint64_t* cookies, int n) {
  // From the IPC watcher thread: do not call back into the IPC layer here.
  KevHold h;
  for (int idx = 0; idx < n; ++idx) port_ready_locked(static_cast<int>(cookies[idx]));
}

void set_sock_connecting(int fd, bool v) {
  if (fd < 0 || fd >= kSockBits) return;
  uint64_t bit = 1ull << (fd & 63);
  if (v) g_sock_connecting[fd >> 6] |= bit;
  else g_sock_connecting[fd >> 6] &= ~bit;
}

uint64_t waiting_socket(int fd) {
  for (int i = 0; i < g_nwaiting; ++i)
    if (g_waiting[i].fd == fd) return g_waiting[i].serial;
  return 0;
}

void forget_socket(int fd) {
  for (int i = 0; i < g_nwaiting; ++i) {
    if (g_waiting[i].fd != fd) continue;
    g_waiting[i] = g_waiting[--g_nwaiting];
    sync_waiting_count();
    return;
  }
}

bool is_sock_connecting(int fd) {
  if (fd < 0) return false;
  if (fd < kSockBits) return (g_sock_connecting[fd >> 6] & (1ull << (fd & 63))) != 0;
  sockaddr_storage ss{};
  socklen_t len = sizeof ss;
  return getpeername(fd, reinterpret_cast<sockaddr*>(&ss), &len) == 0;
}

uint32_t epoll_events(const Knote& k) {
  if (k.kev.filter == EVFILT_READ) return EPOLLIN | EPOLLRDHUP;
  if (k.kev.filter == EVFILT_WRITE) return EPOLLOUT;
  if (k.kev.filter == EVFILT_SOCK) {
    if (!k.sock_connected) return EPOLLOUT;
    // Watch EPOLLERR | EPOLLHUP instead of EPOLLRDHUP so peer half-close lets buffered HTTP/TLS response bytes drain through EVFILT_READ before NOTE_DISCONNECTED fires.
    return (k.kev.fflags & 0x1000) ? (EPOLLERR | EPOLLHUP) : 0;
  }
  return 0;
}

// epoll has one registration per fd. Network.framework watches the same socket
// for incoming data and completion of a nonblocking connect at the same time.
void update_epoll(int fd) {
  if (g_epoll < 0) return;
  epoll_event ev{};
  ev.data.fd = fd;
  for (int i = 0; i < g_knote_end; ++i) {
    auto& k = g_knotes[i];
    if (!k.used || k.dying || !k.in_epoll || k.kev.ident != uint64_t(fd)) continue;
    ev.events |= epoll_events(k);
  }
  if (!ev.events) {
    epoll_ctl(g_epoll, EPOLL_CTL_DEL, fd, nullptr);
    return;
  }
  ev.events |= EPOLLONESHOT;
  if (epoll_ctl(g_epoll, EPOLL_CTL_MOD, fd, &ev) != 0) epoll_ctl(g_epoll, EPOLL_CTL_ADD, fd, &ev);
}

// EPOLL_CTL_MOD polls again, so sharing the one-shot registration with
// EV_CLEAR would replay writable events every time the read side is armed.
bool persistent_edge(uint16_t flags) {
  return (flags & (EV_CLEAR | EV_ONESHOT | EV_DISPATCH)) == EV_CLEAR;
}

constexpr int kEdgeFdMin = 900;
uint64_t edge_generation;
int register_edge(int i, int fd) {
  Knote& k = g_knotes[i];
  mark_tracked_fd(fd);
  mark_tracked_fd(static_cast<int>(k.kev.ident));
  // Reserve the private duplicate at EV_ADD, so any allocation error reaches
  // the caller. Defer EPOLL_CTL_ADD itself until connect or listen.
  if (waiting_socket(static_cast<int>(k.kev.ident))) {
    k.edge_fd = fd;
    k.edge_token = 0;
    return 0;
  }
  epoll_event ev{};
  ev.events = epoll_events(k) | EPOLLET;
  ev.data.u64 = (1ull << 63) | (++edge_generation << 16) | i;
  if (epoll_ctl(g_epoll, EPOLL_CTL_ADD, fd, &ev) < 0) return d::err(errno);
  k.edge_fd = fd;
  k.edge_token = ev.data.u64;
  return 0;
}

int watch_edge(int i) {
  int fd = fcntl(static_cast<int>(g_knotes[i].kev.ident), F_DUPFD_CLOEXEC, kEdgeFdMin);
  if (fd < 0) return d::err(errno);
  int err = register_edge(i, fd);
  if (err) close(fd);
  return err;
}

void unwatch_edge(Knote& k) {
  epoll_ctl(g_epoll, EPOLL_CTL_DEL, k.edge_fd, nullptr);
  close(k.edge_fd);
  k.edge_fd = -1;
  k.edge_token = 0;
}

// Ordinary registration data is a nonnegative fd. Edge registrations set bit 63.
constexpr uint64_t kNetworkEvent = 1ull << 62;

void* epoll_main(void*) {
  epoll_event evs[64];
  while (true) {
    int n = epoll_wait(g_epoll, evs, 64, -1);
    if (n < 0) continue;
    KevHold h;
    for (int i = 0; i < n; ++i) {
      if (evs[i].data.u64 == kNetworkEvent) {
        // The registration path takes the network lock before the kevent lock.
        temp_unlock();
        trap::necp_route_event();
        g_lock.lock();
        continue;
      }
      int fd = evs[i].data.fd;
      uint32_t events = evs[i].events;
      if (evs[i].data.u64 >> 63) {
        int j = fd & 0xffff;
        Knote& k = g_knotes[j];
        if (k.edge_token != evs[i].data.u64) continue;
        if (events & (EPOLLHUP | EPOLLRDHUP)) k.kev.flags |= EV_EOF;
        activate(j);
        continue;
      }
      for (int j = 0; j < g_knote_end; ++j) {
        auto& k = g_knotes[j];
        if (!k.used || k.dying || !k.in_epoll || k.kev.ident != uint64_t(fd)) continue;
        uint32_t ready = epoll_events(k);
        if (!(events & (ready | EPOLLERR | EPOLLHUP))) continue;
        k.in_epoll = false;
        if (k.kev.filter == EVFILT_SOCK) {
          if (!k.sock_connected) {
            bool failed = (events & (EPOLLERR | EPOLLHUP)) != 0;
            k.fired = failed ? 0x1000 : 0x800;  // disconnected / connected
            if (!failed) k.sock_connected = true;
            if (!(k.kev.fflags & k.fired)) {
              if (!failed && (k.kev.fflags & 0x1000)) k.in_epoll = true;
              continue;
            }
          } else {
            k.fired = 0x1000;  // disconnected
            if (!(k.kev.fflags & k.fired)) continue;
          }
        } else if (k.kev.filter == EVFILT_READ ? (events & (EPOLLHUP | EPOLLRDHUP)) : (events & EPOLLHUP)) {
          k.kev.flags |= EV_EOF;
        }
        activate(j);
      }
      update_epoll(fd);
    }
  }
  return nullptr;
}

// A free knote slot, or -1. The caller attaches it via attach_knote().
int free_knote() {
  for (int j = g_free_knote_hint; j < kMaxKnotes; ++j)
    if (!g_knotes[j].used) {
      if (j >= g_knote_end) g_knote_end = j + 1;
      g_free_knote_hint = j + 1;
      return j;
    }
  for (int j = 0; j < g_free_knote_hint; ++j)
    if (!g_knotes[j].used) {
      g_free_knote_hint = j + 1;
      return j;
    }
  return -1;
}

void attach_knote(int i, int kq) {
  Knote& k = g_knotes[i];
  k.used = true;
  k.kq = kq;
  uint16_t head = g_kqs[kq].knote_head;
  k.kq_prev = 0;
  k.kq_next = head;
  if (head) g_knotes[head - 1].kq_prev = static_cast<uint16_t>(i + 1);
  g_kqs[kq].knote_head = static_cast<uint16_t>(i + 1);
}

void detach_knote(int i) {
  Knote& k = g_knotes[i];
  if (!k.used) return;
  timer_list_remove(i);
  uint16_t prev = k.kq_prev, next = k.kq_next;
  if (prev) g_knotes[prev - 1].kq_next = next;
  else g_kqs[k.kq].knote_head = next;
  if (next) g_knotes[next - 1].kq_prev = prev;
  k.kq_prev = 0;
  k.kq_next = 0;
  k.used = false;
  if (i < g_free_knote_hint) g_free_knote_hint = i;
}

// The thread holding a workloop's drain lock right now (0: free), read from the dispatch
// queue state its thread request names (low 32 bits: owner port | DLOCK bits).
uint32_t wl_lock_owner(int kq) {
  for (uint16_t cur = g_kqs[kq].knote_head; cur; cur = g_knotes[cur - 1].kq_next) {
    Knote& k = g_knotes[cur - 1];
    if (k.kev.filter == EVFILT_WORKLOOP && (k.kev.fflags & NOTE_WL_THREAD_REQUEST) && k.kev.ext[1]) {
      uint64_t cur_v;
      memcpy(&cur_v, reinterpret_cast<void*>(k.kev.ext[1]), 8);
      uint32_t o = static_cast<uint32_t>(cur_v) & ~3u;
      return o ? (o | 3u) : 0;
    }
  }
  return 0;
}

// Watchdog for lost workloop wakeups: a workloop with deliverable events, no thread asked
// for and no servicer, for two passes in a row, gets a thread (and its state is logged:
// each such case is a kernel bug to find).
uint8_t g_wl_stall[kMaxKqs];
void wl_watchdog() {
  KevHold h;
  // The first deliverable knote of each kqueue, in one pass over the knotes.
  static int32_t ready[kMaxKqs];
  for (int q = 0; q < g_kq_end; ++q) ready[q] = -1;
  for (int i = 0; i < g_knote_end; ++i) {
    Knote& n = g_knotes[i];
    if (n.used && n.enabled && n.active && !n.busy && n.kq >= 0 && n.kq < g_kq_end && ready[n.kq] < 0) ready[n.kq] = i;
  }
  for (int q = 0; q < g_kq_end; ++q) {
    Kq& k = g_kqs[q];
    if (!k.used || !k.wl_id) { g_wl_stall[q] = 0; continue; }
    bool stalled = ready[q] >= 0 && !k.requested && !k.servicing && !k.owner && !wl_lock_owner(q);
    if (!stalled) { g_wl_stall[q] = 0; continue; }
    if (++g_wl_stall[q] < 2) continue;
    g_wl_stall[q] = 0;
    Knote& n = g_knotes[ready[q]];
    logf("ikernel: workloop %#llx stalled (pid %d): knote %d ident %#llx filter %d, owner %#x: thread requested",
         (unsigned long long)k.wl_id, proc::self_pid(), ready[q], (unsigned long long)n.kev.ident, n.kev.filter, k.owner);
    k.requested = true;
    threads::workloop_request(k.wl_id, k.wl_qos);
  }
}

void* timer_main(void*) {
  uint64_t watchdog_at = 0;
  uint64_t network_at = 0;
  while (true) {
    uint32_t seq = g_timer_seq.load(std::memory_order_acquire);
    uint64_t next = UINT64_MAX;
    {
      KevHold h;
      uint64_t now = commpage::absolute_time();
      for (int t = 0; t < g_ntimer_knotes; ++t) {
        int i = g_timer_knotes[t];
        Knote& k = g_knotes[i];
        if (!k.used || k.kev.filter != EVFILT_TIMER || !k.deadline) continue;
        if (k.deadline <= now) {
          if (k.interval) {
            uint64_t missed = (now - k.deadline) / k.interval + 1;
            k.fired += static_cast<int64_t>(missed);
            k.deadline += missed * k.interval;
          } else {
            k.fired += 1;
            k.deadline = 0;
          }
          activate(i);
        }
        if (k.deadline && k.deadline < next) next = k.deadline;
      }
      g_timer_next_deadline = next;
      // Record the host CLOCK_MONOTONIC wake bound inside g_lock (capped by the 1s watchdog)
      // so timer_set() catches suspend drift where CNTVCT_EL0 outruns CLOCK_MONOTONIC.
      uint64_t wait_ns = next > now ? abs_to_ns(next - now) : 0;
      if (wait_ns > 1000000000ull) wait_ns = 1000000000ull;
      g_timer_wake_mono_ns = saturating_add(mono_now_ns(), wait_ns);
    }
    // The watchdog runs once a second (this loop also turns whenever a timer is set).
    {
      uint64_t now = commpage::absolute_time(), sec = ns_to_abs(1000000000ull);
      if (now >= network_at) {
        trap::necp_route_tick();
        network_at = now + 3 * sec;
      }
      if (now >= watchdog_at) {
        wl_watchdog();
        watchdog_at = commpage::absolute_time() + sec;
      }
      if (next == UINT64_MAX || next > watchdog_at) next = watchdog_at;
    }
    struct timespec ts, *tp = nullptr;
    if (next != UINT64_MAX) {
      uint64_t now = commpage::absolute_time();
      uint64_t ns = next > now ? abs_to_ns(next - now) : 0;
      ts = {static_cast<time_t>(ns / 1000000000), static_cast<long>(ns % 1000000000)};
      tp = &ts;
    }
    futex_call(&g_timer_seq, FUTEX_WAIT_PRIVATE, static_cast<int>(seq), tp);
  }
  return nullptr;
}

constexpr uint32_t NOTE_EXIT = 0x80000000u, NOTE_FORK = 0x40000000u, NOTE_EXEC = 0x20000000u,
                   NOTE_EXITSTATUS = 0x04000000u;

// Updates EVFILT_PROC knote i from its target's state; activates it if a note it asked for
// happened. Called with g_lock held.
void proc_check(int i) {
  Knote& k = g_knotes[i];
  uint32_t execs, forks;
  bool exited;
  int32_t status;
  uint32_t notes = 0;
  if (!proc::event_state(static_cast<int32_t>(k.kev.ident), &execs, &forks, &exited, &status)) {
    exited = true;  // reaped meanwhile
    status = k.p_status;
  }
  if (execs != k.p_execs) { notes |= NOTE_EXEC; k.p_execs = execs; }
  if (forks != k.p_forks) { notes |= NOTE_FORK; k.p_forks = forks; }
  if (exited && !(k.p_pending & NOTE_EXIT) && !(k.kev.flags & EV_EOF)) { notes |= NOTE_EXIT; k.p_status = status; }
  notes &= (k.kev.fflags | NOTE_EXIT);  // exit is always reported
  if (!notes) return;
  k.p_pending |= notes;
  activate(i);
}

pthread_t g_proc_thread;

void* proc_main(void*) {
  std::atomic<uint32_t>* w = proc::events_word();
  if (!w) return nullptr;
  while (true) {
    uint32_t seq = w->load();
    // Children that were killed: looked for whenever something happens to a process and,
    // while there are children, once a second.
    bool children = proc::poll_children();
    {
      KevHold h;
      for (int i = 0; i < g_knote_end; ++i)
        if (g_knotes[i].used && g_knotes[i].kev.filter == EVFILT_PROC) proc_check(i);
    }
    shm::wait(w, seq, children ? 1000000000ll : -1);
  }
  return nullptr;
}

void start_threads() {
  if (g_threads_started) return;
  g_threads_started = true;
  g_epoll = epoll_create1(EPOLL_CLOEXEC);
  create_host_thread(&g_epoll_thread, nullptr, epoll_main, nullptr);
  create_host_thread(&g_timer_thread, nullptr, timer_main, nullptr);
  create_host_thread(&g_proc_thread, nullptr, proc_main, nullptr);
}

void kick_timers() {
  g_timer_seq.fetch_add(1, std::memory_order_release);
  queue_wake(&g_timer_seq, false);
}

void epoll_arm(int i) {
  Knote& k = g_knotes[i];
  if (k.edge_fd >= 0 || k.in_epoll || !epoll_events(k)) return;
  // Linux polls a stream socket that was never connected as hung up (and writable). XNU's
  // read and write filters report nothing there (bsd/kern/uipc_socket.c, filt_soread_common and
  // filt_sowrite_common): Network.framework adds its filters before it connects, and an EV_EOF
  // then fails the connection at once (ENETDOWN, "The Internet connection appears to be
  // offline"). Armed once the socket connects or listens (socket_ready).
  if ((k.kev.filter == EVFILT_READ || k.kev.filter == EVFILT_WRITE) && waiting_socket(static_cast<int>(k.kev.ident)))
    return;
  k.in_epoll = true;
  update_epoll(static_cast<int>(k.kev.ident));
}

void timer_set(Knote& k) {
  uint32_t f = k.kev.fflags;
  int64_t v = k.kev.data;
  uint64_t ticks;
  if (f & 0x100) ticks = static_cast<uint64_t>(v);                         // NOTE_MACHTIME
  else if (f & 0x4) ticks = ns_to_abs(static_cast<uint64_t>(v));           // NOTE_NSECONDS
  else if (f & 0x2) ticks = ns_to_abs(static_cast<uint64_t>(v) * 1000);    // NOTE_USECONDS
  else if (f & 0x1) ticks = ns_to_abs(static_cast<uint64_t>(v) * 1000000000);  // NOTE_SECONDS
  else ticks = ns_to_abs(static_cast<uint64_t>(v) * 1000000);               // milliseconds
  if (f & 0x8) {  // NOTE_ABSOLUTE
    if (f & 0x100) k.deadline = ticks ? ticks : 1;
    else {
      // absolute in wall-clock units: convert from now
      struct timespec ts;
      clock_gettime(CLOCK_REALTIME, &ts);
      uint64_t now_ns = static_cast<uint64_t>(ts.tv_sec) * 1000000000 + ts.tv_nsec;
      uint64_t target = (f & 0x4) ? v : (f & 0x2) ? v * 1000ull : (f & 0x1) ? v * 1000000000ull : v * 1000000ull;
      k.deadline = commpage::absolute_time() + (target > now_ns ? ns_to_abs(target - now_ns) : 0);
    }
    k.interval = 0;
  } else {
    k.deadline = commpage::absolute_time() + ticks;
    k.interval = (k.kev.flags & EV_ONESHOT) ? 0 : ticks;
  }
  k.fired = 0;
  if (k.deadline) {
    const uint64_t now_abs = commpage::absolute_time();
    const uint64_t now_mono = mono_now_ns();
    const uint64_t want_ns = k.deadline > now_abs ? abs_to_ns(k.deadline - now_abs) : 0;
    const uint64_t want_mono = saturating_add(now_mono, want_ns);
    if (!g_threads_started || k.deadline < g_timer_next_deadline ||
        g_timer_next_deadline <= now_abs || want_mono < g_timer_wake_mono_ns ||
        g_timer_wake_mono_ns <= now_mono) {
      g_timer_next_deadline = k.deadline;
      g_timer_wake_mono_ns = want_mono;
      kick_timers();
    }
  }
}

int find(int kq, uint64_t ident, int16_t filter, uint64_t udata, bool udata_specific) {
  for (uint16_t cur = g_kqs[kq].knote_head; cur; cur = g_knotes[cur - 1].kq_next) {
    int i = cur - 1;
    Knote& k = g_knotes[i];
    if (!k.dying && k.kev.ident == ident && k.kev.filter == filter &&
        (!udata_specific || k.kev.udata == udata))
      return i;
  }
  return -1;
}

void drop(int i) {
  Knote& k = g_knotes[i];
  if (k.edge_fd >= 0) unwatch_edge(k);
  // Out of service before g_lock is dropped below: no collector may produce it then.
  k.enabled = false;
  k.active = false;
  k.dying = true;
  if (k.kev.filter == EVFILT_MACHPORT) {
    temp_unlock();
    ipc::clear_ready_hook(static_cast<uint32_t>(k.kev.ident));
    g_lock.lock();
  }
  if (k.in_epoll) {
    k.in_epoll = false;
    update_epoll(static_cast<int>(k.kev.ident));
  }
  detach_knote(i);
}

// Flight recorder: the last events delivered and changes applied in this process.
struct Rec { char what; int kq; uint64_t ident; int16_t filter; uint16_t flags; uint32_t fflags; uint64_t udata; int err; };
constexpr int kRecs = 160;
Rec g_recs[kRecs];
std::atomic<uint32_t> g_busy_seq{0};
uint32_t g_busy_waiters = 0;
uint32_t g_collecting_thread = 0;  // the workloop thread collecting now (under g_lock)
std::atomic<uint32_t> g_rec_next{0};
void record(char what, int kq, const Kev& k, int err = 0) {
  uint32_t i = g_rec_next.fetch_add(1) % kRecs;
  g_recs[i] = {what, kq, k.ident, k.filter, k.flags, k.fflags, k.udata, err};
}

// Applies one change; returns 0 or a Darwin errno.
int apply(int kq, const Kev& c) {
  ILOG(kTrap, "  kev change kq %d ident %#llx filter %d flags %#x fflags %#x qos %#x data %lld ext %#llx/%#llx",
       kq, (unsigned long long)c.ident, c.filter, c.flags, c.fflags, c.qos, (long long)c.data,
       (unsigned long long)c.ext[0], (unsigned long long)c.ext[1]);
  bool udata_specific = c.flags & EV_UDATA_SPECIFIC;
  int i = find(kq, c.ident, c.filter, c.udata, udata_specific);
  record((c.flags & EV_DELETE) ? (i < 0 ? 'd' : 'D') : 'C', kq, c, i < 0 && (c.flags & EV_DELETE) ? 2 : 0);
  if (c.flags & EV_DELETE) {
    if (i < 0) return d::ENOENT_;
    // A knote being produced by another thread is deleted once that event is out.
    if (g_knotes[i].busy) {
      ++g_busy_waiters;
      while (i >= 0 && g_knotes[i].busy) {
        uint32_t seq = g_busy_seq.load(std::memory_order_acquire);
        temp_unlock();
        futex_call(&g_busy_seq, FUTEX_WAIT_PRIVATE, static_cast<int>(seq));
        g_lock.lock();
        i = find(kq, c.ident, c.filter, c.udata, udata_specific);
      }
      --g_busy_waiters;
    }
    if (i < 0) return 0;  // dropped meanwhile (one-shot delivery)
    // XNU (KN_DEFERDELETE): a dispatch knote that is disabled has an event out with its
    // owner; the delete is deferred until the owner acknowledges it (EV_DELETE|EV_ENABLE).
    constexpr uint16_t kDispatch2 = EV_DISPATCH | EV_UDATA_SPECIFIC;
    if ((c.flags & kDispatch2) == kDispatch2 && !(c.flags & EV_ENABLE) && !g_knotes[i].enabled &&
        c.filter != EVFILT_WORKLOOP) {
      g_knotes[i].defer_delete = true;
      return d::EINPROGRESS_;
    }
    drop(i);
    return 0;
  }
  if (i < 0) {
    if (!(c.flags & EV_ADD)) return d::ENOENT_;
    i = free_knote();
    if (i < 0) return d::ENOMEM_;
    Knote& k = g_knotes[i];
    k = {};
    attach_knote(i, kq);
    k.kev = c;
    k.enabled = !(c.flags & EV_DISABLE);
    switch (c.filter) {
      case EVFILT_MACHPORT:
        temp_unlock();
        ipc::set_ready_batch_hook(ports_ready);
        ipc::set_ready_hook(static_cast<uint32_t>(c.ident), port_ready, static_cast<uint64_t>(i));
        g_lock.lock();
        break;
      case EVFILT_TIMER:
        timer_list_add(i);
        timer_set(k);
        break;
      case EVFILT_READ:
      case EVFILT_WRITE:
        mark_tracked_fd(static_cast<int>(c.ident));
        if (fcntl(static_cast<int>(c.ident), F_GETFD) < 0) { detach_knote(i); return d::EBADF_; }
        if (persistent_edge(c.flags)) {
          int err = watch_edge(i);
          if (err) detach_knote(i);
          return err;
        }
        epoll_arm(i);
        break;
      case EVFILT_SOCK:
        mark_tracked_fd(static_cast<int>(c.ident));
        if (fcntl(static_cast<int>(c.ident), F_GETFD) < 0) { detach_knote(i); return d::EBADF_; }
        if (is_sock_connecting(static_cast<int>(c.ident))) epoll_arm(i);
        break;
      case EVFILT_USER:
        if (c.fflags & NOTE_TRIGGER) activate(i);
        break;
      case EVFILT_PROC: {
        uint32_t execs, forks;
        bool exited;
        int32_t status;
        if (!proc::event_state(static_cast<int32_t>(c.ident), &execs, &forks, &exited, &status)) {
          detach_knote(i);
          return d::ESRCH_;
        }
        k.p_execs = execs;
        k.p_forks = forks;
        k.p_status = status;
        if (exited) {
          k.p_pending = NOTE_EXIT;
          activate(i);
        }
        break;
      }
      default:
        ILOG(kMissing, "kevent filter %d ident %llu: registered, never fires", c.filter,
             (unsigned long long)c.ident);
        break;
    }
    return 0;
  }
  // Modify an existing knote.
  Knote& k = g_knotes[i];
  if (c.flags & EV_ADD) {
    if ((c.filter == EVFILT_READ || c.filter == EVFILT_WRITE) &&
        persistent_edge(c.flags) != persistent_edge(k.kev.flags)) {
      if (persistent_edge(c.flags)) {
        if (int err = watch_edge(i)) return err;
        k.in_epoll = false;
        update_epoll(static_cast<int>(c.ident));
      } else {
        unwatch_edge(k);
        epoll_arm(i);
      }
    }
    k.kev.udata = c.udata;
    k.kev.flags = static_cast<uint16_t>((k.kev.flags & EV_EOF) | c.flags);
    if (c.filter == EVFILT_SOCK) k.kev.fflags = c.fflags;
    if (c.filter == EVFILT_MACHPORT) {
      k.kev.fflags = c.fflags;
      k.kev.ext[0] = c.ext[0];
      k.kev.ext[1] = c.ext[1];
    }
    if (c.filter == EVFILT_TIMER) {
      k.kev.fflags = c.fflags;
      k.kev.data = c.data;
      timer_set(k);
    }
  }
  if (c.filter == EVFILT_USER) {
    uint32_t ctrl = c.fflags & 0xc0000000u, ff = c.fflags & 0x00ffffffu;
    if (ctrl == 0x40000000u) k.kev.fflags &= ff;        // NOTE_FFAND
    else if (ctrl == 0x80000000u) k.kev.fflags |= ff;   // NOTE_FFOR
    else if (ctrl == 0xc0000000u) k.kev.fflags = ff;    // NOTE_FFCOPY
    if (c.fflags & NOTE_TRIGGER) activate(i);
  }
  if (c.flags & EV_DISABLE) k.enabled = false;
  if (c.flags & EV_ENABLE) {
    k.enabled = true;
    if (k.kev.filter == EVFILT_READ || k.kev.filter == EVFILT_WRITE ||
        (k.kev.filter == EVFILT_SOCK && is_sock_connecting(static_cast<int>(k.kev.ident))))
      epoll_arm(i);
    if (k.kev.filter == EVFILT_MACHPORT) {
      uint32_t sz;
      temp_unlock();
      bool ready = ipc::peek(static_cast<uint32_t>(k.kev.ident), &sz);
      g_lock.lock();
      if (ready) k.active = true;
    }
    if (k.active) activate(i);
  }
  return 0;
}

// Produces the event for an active knote; false if it is no longer active.
// The debounce check of workloop changes: *addr & mask must still be value.
bool wl_stale(const Kev& c) {
  uint64_t addr = c.ext[1];
  if (!addr) return false;
  uint64_t cur;
  memcpy(&cur, reinterpret_cast<void*>(addr), 8);
  uint64_t mask = c.ext[2];  // XNU: (value at addr & mask) != (expected & mask); 0 never stale
  return (cur & mask) != (c.ext[3] & mask);
}

// Called with g_lock held; may drop it to receive a message.
bool produce(int i, Kev* out, uint64_t* data_top, uint64_t data_bottom, bool stack_data) {
  Knote& k = g_knotes[i];
  *out = k.kev;
  out->flags = static_cast<uint16_t>(k.kev.flags & (EV_EOF | EV_ONESHOT | EV_CLEAR | EV_DISPATCH | EV_UDATA_SPECIFIC));
  out->data = 0;
  switch (k.kev.filter) {
    case EVFILT_TIMER:
      out->data = k.fired;
      k.fired = 0;
      k.active = false;
      break;
    case EVFILT_SOCK:
      out->fflags = k.fired;
      k.active = false;
      break;
    case EVFILT_USER:
      if (k.kev.flags & EV_CLEAR) k.active = false;
      break;
    case EVFILT_READ:
    case EVFILT_WRITE: {
      int fd = static_cast<int>(k.kev.ident);
      int avail = 0;
      if (k.kev.filter == EVFILT_READ && ioctl(fd, FIONREAD, &avail) != 0) {
        // A listening socket: the data is its queue's length in XNU, which Linux does not
        // tell. One at least, or it would not be readable.
        int listening = 0;
        socklen_t len = sizeof listening;
        avail = !getsockopt(fd, SOL_SOCKET, SO_ACCEPTCONN, &listening, &len) && listening ? 1 : 0;
      }
      out->data = avail;
      k.active = false;
      break;
    }
    case EVFILT_MACHPORT: {
      uint32_t name = static_cast<uint32_t>(k.kev.ident);
      uint32_t size = 0, member = name;
      // g_lock is dropped to look at the port. A message that arrives meanwhile activates
      // the knote (port_ready / ports_ready), and what is found here must not undo that:
      // the knote stays active unless nothing arrived since.
      uint32_t seen = k.activations;
      if (k.kev.fflags & MACH_RCV_MSG) {
        uint64_t buf = k.kev.ext[0];
        uint32_t cap = static_cast<uint32_t>(k.kev.ext[1]);
        uint64_t opts = k.kev.fflags | 0x4 /*LARGE*/;
        if (!cap && data_top) {
          cap = static_cast<uint32_t>(*data_top - data_bottom);
          buf = data_bottom;  // filled from the bottom, then moved to the top
        }
        temp_unlock();
        uint32_t got = 0;
        bool more = false;
        uint64_t r = ipc::receive_into(name, opts, buf, cap, &got, &member, &more);
        if (r == 0x10004003 || r == 0x10004002 || r == 0x10004009) {
          g_lock.lock();
          k.active = (r == 0x10004003) && (k.activations != seen);
          return false;
        }
        if (r == 0 && stack_data && !k.kev.ext[1] && data_top) {
          uint32_t full = got + 68;
          uint64_t dst = (*data_top - full) & ~7ull;
          memmove(reinterpret_cast<void*>(dst), reinterpret_cast<void*>(buf), full);
          buf = dst;
          *data_top = dst;
        }
        if (r) ILOG(kMissing, "machport knote %#x: receive %#llx (cap %u got %u, stack %d, ext %#llx/%#llx)", name,
                    (unsigned long long)r, cap, got, stack_data, (unsigned long long)k.kev.ext[0], (unsigned long long)k.kev.ext[1]);
        out->fflags = static_cast<uint32_t>(r);
        out->ext[0] = r == 0 ? buf : 0;
        out->ext[1] = r == 0 || r == 0x10004004 ? got : 0;
        out->data = r == 0x10004004 ? member : 0;  // MACH_RCV_LARGE_IDENTITY
        g_lock.lock();
        k.active = more || k.activations != seen;
      } else {
        temp_unlock();
        bool ready = ipc::peek(name, &size, &member);
        if (!ready) {
          g_lock.lock();
          k.active = k.activations != seen;
          return false;
        }
        // Readiness only: the name of the port with a message; fflags carries receive
        // results, none here (the registration's fflags stay in the knote).
        out->data = member;
        out->fflags = 0;
        g_lock.lock();
        k.active = true;
      }
      break;
    }
    case EVFILT_PROC: {
      uint32_t notes = k.p_pending;
      k.p_pending = 0;
      k.active = false;
      if (!notes) return false;
      out->fflags = notes;
      if (notes & NOTE_EXIT) {
        if (k.kev.fflags & NOTE_EXITSTATUS) out->data = k.p_status;
        out->flags |= EV_EOF | EV_ONESHOT;
        k.kev.flags |= EV_EOF | EV_ONESHOT;  // gone after this event (XNU)
      }
      break;
    }
    case EVFILT_WORKLOOP:
      k.active = false;  // the thread request is being served
      // The request's debounce (queue state address, mask, value) checked again now: a
      // queue that went idle meanwhile must not get a thread (libdispatch asserts on it;
      // it pokes again when it enqueues).
      if ((k.kev.fflags & NOTE_WL_THREAD_REQUEST) && k.kev.ext[1] && wl_stale(k.kev)) {
        ILOG(kTrap, "  wl thread request %#llx stale at delivery: parked", (unsigned long long)k.kev.ident);
        return false;
      }
      if ((k.kev.fflags & NOTE_WL_THREAD_REQUEST) && k.kev.ext[1]) {
        // Drain-locked by a thread (a sync owner): no servicer meanwhile, as in XNU. The
        // request stays pending and is looked at again on the workloop's next change.
        uint64_t cur;
        memcpy(&cur, reinterpret_cast<void*>(k.kev.ext[1]), 8);
        uint32_t lock_owner = static_cast<uint32_t>(cur) & ~3u;
        if (lock_owner && (lock_owner | 3u) != g_collecting_thread) {
          k.active = true;  // looked at again when the workloop changes (the unlock pokes it)
          ILOG(kTrap, "  wl thread request %#llx held: queue owned by %#x", (unsigned long long)k.kev.ident,
               lock_owner | 3u);
          return false;
        }
      }
      break;
    default:
      k.active = false;
      break;
  }
  if (k.kev.filter == EVFILT_WORKLOOP) return true;
  constexpr uint16_t kDispatch2 = EV_DISPATCH | EV_UDATA_SPECIFIC;
  if ((k.kev.flags & EV_ONESHOT) && (k.kev.flags & kDispatch2) != kDispatch2) {
    drop(i);
  } else if (k.kev.flags & (EV_DISPATCH | EV_ONESHOT)) {
    // XNU (EV_DISPATCH2 + ONESHOT): disabled, dropped by the owner's EV_DELETE.
    k.enabled = false;
  } else if (k.kev.filter == EVFILT_READ || k.kev.filter == EVFILT_WRITE ||
             (k.kev.filter == EVFILT_SOCK && is_sock_connecting(static_cast<int>(k.kev.ident)))) {
    epoll_arm(i);
  }
  return true;
}

int collect(int kq, Kev* out, int max, uint64_t* data_top, uint64_t data_bottom, bool stack_data,
            int manager = -1) {
  int cands[128];
  int nc = 0;
  for (uint16_t cur = g_kqs[kq].knote_head; cur && nc < 128; cur = g_knotes[cur - 1].kq_next) {
    int i = cur - 1;
    Knote& k = g_knotes[i];
    if (!k.enabled || !k.active || k.busy) continue;
    if (manager >= 0 && is_manager(k.kev.qos) != (manager == 1)) continue;
    cands[nc++] = i;
  }
  int n = 0;
  for (int ci = 0; ci < nc && n < max; ++ci) {
    int i = cands[ci];
    Knote& k = g_knotes[i];
    if (!k.used || k.kq != kq || !k.enabled || !k.active || k.busy) continue;
    if (manager >= 0 && is_manager(k.kev.qos) != (manager == 1)) continue;
    // Busy while produced: produce may drop g_lock (to receive a message), and the knote
    // must not be delivered twice or deleted under it.
    k.busy = true;
    bool got = produce(i, &out[n], data_top, data_bottom, stack_data);
    g_knotes[i].busy = false;
    if (g_busy_waiters > 0) {
      g_busy_seq.fetch_add(1, std::memory_order_release);
      queue_wake(&g_busy_seq, true);
    }
    if (got) { g_knotes[i].delivered++; record('E', kq, out[n]); ++n; }
  }
  return n;
}

int kq_from_fd(int fd) {
  if (fd < 0) return -1;
  for (int i = 0; i < g_kq_end; ++i)
    if (g_kqs[i].used && g_kqs[i].fd == fd) return i;
  return -1;
}

int workq_kq() {
  if (g_workq_kq < 0) {
    for (int i = 0; i < kMaxKqs; ++i)
      if (!g_kqs[i].used) {
        g_kqs[i].used = true;
        g_kqs[i].workq = true;
        g_kqs[i].fd = -1;
        g_kqs[i].knote_head = 0;
        g_kqs[i].waiters.store(0, std::memory_order_relaxed);
        g_workq_kq = i;
        if (i >= g_kq_end) g_kq_end = i + 1;
        break;
      }
  }
  return g_workq_kq;
}

// Converts between the user forms and Kev.
Kev load(uint64_t addr, int which) {
  Kev k{};
  const uint8_t* p = reinterpret_cast<const uint8_t*>(addr);
  if (which == 374) {
    memcpy(&k, p, 72);
  } else if (which == 369) {  // kevent64_s: ident, filter, flags, fflags, data, udata, ext[2]
    memcpy(&k.ident, p, 8);
    memcpy(&k.filter, p + 8, 2);
    memcpy(&k.flags, p + 10, 2);
    memcpy(&k.fflags, p + 12, 4);
    memcpy(&k.data, p + 16, 8);
    memcpy(&k.udata, p + 24, 8);
    memcpy(&k.ext[0], p + 32, 16);
  } else {  // struct kevent: ident, filter, flags, fflags, data, udata (32 bytes)
    memcpy(&k.ident, p, 8);
    memcpy(&k.filter, p + 8, 2);
    memcpy(&k.flags, p + 10, 2);
    memcpy(&k.fflags, p + 12, 4);
    memcpy(&k.data, p + 16, 8);
    memcpy(&k.udata, p + 24, 8);
  }
  return k;
}

uint32_t stride(int which) { return which == 374 ? 72 : which == 369 ? 48 : 32; }

void store(uint64_t addr, int which, const Kev& k) {
  uint8_t* p = reinterpret_cast<uint8_t*>(addr);
  if (which == 374) {
    memcpy(p, &k, 72);
  } else {
    memcpy(p, &k.ident, 8);
    memcpy(p + 8, &k.filter, 2);
    memcpy(p + 10, &k.flags, 2);
    memcpy(p + 12, &k.fflags, 4);
    memcpy(p + 16, &k.data, 8);
    memcpy(p + 24, &k.udata, 8);
    if (which == 369) memcpy(p + 32, &k.ext[0], 16);
  }
}

// A workloop is a dynamic kqueue: it exists while something refers to it (a knote, the
// thread servicing or owning it, a thread request, kqueue_workloop_ctl's creation) and a
// later kevent_id with its id makes a new one. The slots of those nothing refers to are
// taken back when a new workloop finds none free.
int reclaim_workloops() {
  int freed = 0;
  for (int i = 0; i < g_kq_end; ++i) {
    Kq& q = g_kqs[i];
    if (!q.used || q.workq || q.fd != -1 || i == g_workq_kq) continue;  // not a workloop
    if (q.held || q.servicing || q.requested || q.owner || q.knote_head) continue;
    q.used = false;
    q.wl_id = 0;
    ++freed;
  }
  if (freed > 0) wl_hash_rebuild();
  return freed;
}

int find_workloop(uint64_t id, bool create) {
  if (id) {
    int hit = wl_hash_find(id);
    if (hit >= 0) return hit;
  } else {
    for (int i = 0; i < g_kq_end; ++i)
      if (g_kqs[i].used && !g_kqs[i].workq && g_kqs[i].fd == -1 && g_kqs[i].wl_id == 0) return i;
  }
  if (!create) return -1;
  for (int pass = 0; pass < 2; ++pass) {
    if (pass == 1 && reclaim_workloops() == 0) break;
    for (int i = 0; i < kMaxKqs; ++i) {
      if (g_kqs[i].used) continue;
      Kq& q = g_kqs[i];
      q.used = true;
      q.workq = false;
      q.fd = -1;
      q.knote_head = 0;
      q.waiters.store(0, std::memory_order_relaxed);
      q.wl_id = id;
      q.servicing = false;
      q.servicer = 0;
      q.requested = false;
      q.wl_qos = 0;
      q.owner = 0;
      q.held = false;
      if (i >= g_kq_end) g_kq_end = i + 1;
      wl_hash_insert(id, i);
      return i;
    }
  }
  ILOG(kMissing, "out of kqueues: %d workloops are all in use", kMaxKqs);
  return -1;
}


// EVFILT_WORKLOOP changes. Called with g_lock held; SYNC_WAIT drops it while waiting.
int apply_workloop(int kq, const Kev& c) {
  Kq& q = g_kqs[kq];
  if (log_on(Log::kTrap)) {
    uint64_t cur = 0;
    if (c.ext[1]) memcpy(&cur, reinterpret_cast<void*>(c.ext[1]), 8);
    logf("  wl %#llx change ident %#llx flags %#x fflags %#x qos %#x ext %#llx/%#llx/%#llx/%#llx cur %#llx",
         (unsigned long long)q.wl_id, (unsigned long long)c.ident, c.flags, c.fflags, c.qos,
         (unsigned long long)c.ext[0], (unsigned long long)c.ext[1], (unsigned long long)c.ext[2],
         (unsigned long long)c.ext[3], (unsigned long long)cur);
  }
  bool stale = wl_stale(c);
  record(stale ? 'S' : 'W', kq, c, static_cast<int>(q.owner));
  if (c.fflags & NOTE_WL_DISCOVER_INTERMEDIATE) {
    // iOS 17+/27+ libdispatch emits fflags=0x388 (NOTE_WL_SYNC_WAKE | NOTE_WL_DISCOVER_OWNER |
    // NOTE_WL_IGNORE_ESTALE | 0x200) when waiting on a child queue targeting this workloop
    // whose intermediate owner may itself be sleeping in NOTE_WL_SYNC_WAIT on this workloop.
    // It is purely a turnstile QoS-inheritance hint (ext[1] points to the child queue's
    // dq_state, not the workloop's): we must not overwrite q.owner, create a stray knote, or
    // wake the intermediate thread prematurely.
    return 0;
  }
  if (!stale && (c.fflags & NOTE_WL_DISCOVER_OWNER) && c.ext[1]) {
    uint64_t cur;
    memcpy(&cur, reinterpret_cast<void*>(c.ext[1]), 8);
    uint32_t name = static_cast<uint32_t>(cur) & ~3u;
    if (name) {
      uint32_t owner = name | 3u;  // the low two bits are libdispatch's flags
      // XNU: if already tracked as servicer, don't also track as owner.
      q.owner = (q.servicing && q.servicer == owner) ? 0 : owner;
    }
  }
  if (c.fflags & NOTE_WL_END_OWNERSHIP) {
    // XNU: NOTE_WL_IGNORE_ESTALE / ESTALE does not suppress NOTE_WL_END_OWNERSHIP.
    ThreadHost* th = current_thread();
    if (th && q.owner == th->thread_port) q.owner = 0;
  }
  if (!q.owner && !q.servicing && !q.requested && !wl_lock_owner(kq)) {
    // Ownership ended (or was never held): pending work gets a thread now.
    for (uint16_t cur = q.knote_head; cur; cur = g_knotes[cur - 1].kq_next) {
      Knote& k = g_knotes[cur - 1];
      if (k.enabled && k.active) {
        q.requested = true;
        threads::workloop_request(q.wl_id, q.wl_qos);
        break;
      }
    }
  }
  if (stale) {
    // XNU: with NOTE_WL_IGNORE_ESTALE a stale change is dropped silently (no activation).
    if (c.fflags & NOTE_WL_IGNORE_ESTALE) return 0;
    uint64_t cur;
    memcpy(&cur, reinterpret_cast<void*>(c.ext[1]), 8);
    ILOG(kMissing, "workloop %#llx stale: ident %#llx fflags %#x have %#llx want %#llx mask %#llx",
         (unsigned long long)q.wl_id, (unsigned long long)c.ident, c.fflags, (unsigned long long)cur,
         (unsigned long long)c.ext[3], (unsigned long long)c.ext[2]);
    return 70;  // ESTALE
  }
  int i = find(kq, c.ident, EVFILT_WORKLOOP, 0, false);
  if (c.fflags & NOTE_WL_THREAD_REQUEST) {
    if (c.flags & EV_DELETE) {
      if (i >= 0) detach_knote(i);
      if (!(c.flags & EV_ADD)) return 0;
      return 0;  // ASYNC_LEAVE: request withdrawn
    }
    if (i < 0) {
      i = free_knote();
      if (i < 0) return d::ENOMEM_;
      g_knotes[i] = {};
      attach_knote(i, kq);
    }
    g_knotes[i].kev = c;
    g_knotes[i].enabled = true;
    if ((static_cast<uint32_t>(c.qos) >> 8) & 0x3fff) {
      q.wl_qos = c.qos;
      activate(i);
    } else {
      // No QoS: the request stays registered but drives no thread (libdispatch parks it
      // this way when a sync owner took the queue).
      g_knotes[i].active = false;
      ILOG(kTrap, "  wl %#llx thread request parked (qos 0)", (unsigned long long)q.wl_id);
    }
    return 0;
  }
  if (c.fflags & NOTE_WL_SYNC_WAKE) {
    if (c.flags & EV_DELETE) {  // wake and drop: the waiter sees its knote gone and returns
      if (i < 0) return d::ENOENT_;
      detach_knote(i);
      g_wl_seq[i].fetch_add(1, std::memory_order_release);
      if (g_wl_waiters[i] > 0) queue_wake(&g_wl_seq[i], true);
      return 0;
    }
    if (i < 0) {
      i = free_knote();
      if (i < 0) return d::ENOMEM_;
      g_knotes[i] = {};
      attach_knote(i, kq);
      g_knotes[i].kev = c;
    }
    if (!(c.fflags & NOTE_WL_DISCOVER_OWNER) || c.ext[1] == 0 || true) {
      g_knotes[i].wl_woken = true;
      g_wl_seq[i].fetch_add(1, std::memory_order_release);
      if (g_wl_waiters[i] > 0) queue_wake(&g_wl_seq[i], true);
    }
    return 0;
  }
  if (c.fflags & NOTE_WL_SYNC_WAIT) {
    if (i < 0) {
      i = free_knote();
      if (i < 0) return d::ENOMEM_;
      g_knotes[i] = {};
      attach_knote(i, kq);
      g_knotes[i].kev = c;
    }
    // The waker deletes the knote (EV_DELETE) and the slot may go to a new knote before
    // this thread runs again: the token tells this wait's knote from a later tenant.
    static uint32_t next_token = 0;
    uint32_t token = ++next_token ? next_token : ++next_token;
    g_knotes[i].wait_token = token;
    auto mine = [&] { return g_knotes[i].used && g_knotes[i].wait_token == token; };
    if (mine() && !g_knotes[i].wl_woken) {
      ++g_wl_waiters[i];
      while (mine() && !g_knotes[i].wl_woken) {
        uint32_t seq = g_wl_seq[i].load(std::memory_order_acquire);
        temp_unlock();
        futex_call(&g_wl_seq[i], FUTEX_WAIT_PRIVATE, static_cast<int>(seq));
        g_lock.lock();
      }
      --g_wl_waiters[i];
    }
    if (mine()) g_knotes[i].wl_woken = false;
    return 0;
  }
  return 0;  // DISCOVER / ownership updates
}

}  // namespace

int workloop_collect(uint64_t id, uint64_t changes, int nchanges, uint64_t list,
                     uint64_t data_buf, uint64_t data_size, uint64_t* data_left, bool returning,
                     uint32_t thread) {
  KevHold h;
  int kq = find_workloop(id, true);
  // One servicer at a time: another thread finds nothing to do. Its request is spent
  // (the servicer rescans for work when it finishes), or later activations would see
  // a request outstanding forever and never ask for a thread. Its changes still apply:
  // a thread that served the queue earlier returns with the re-enables of what it handled.
  bool other_servicer = g_kqs[kq].servicing && g_kqs[kq].servicer != thread;
  if (!returning) g_kqs[kq].requested = false;
  // Changes that fail come back to the thread as EV_ERROR events (libdispatch redrives
  // ESTALE ones), ahead of the ready events.
  Kev errs[16];
  int nerr = 0;
  for (int i = 0; i < nchanges; ++i) {
    Kev ch = load(changes + static_cast<uint64_t>(i) * 72, 374);
    int err = ch.filter == EVFILT_WORKLOOP ? apply_workloop(kq, ch) : apply(kq, ch);
    if (err && nerr < 16) {
      ch.flags |= EV_ERROR;
      ch.data = err;
      if (ch.filter == EVFILT_WORKLOOP && ch.ext[1]) memcpy(&ch.ext[3], reinterpret_cast<void*>(ch.ext[1]), 8);
      errs[nerr++] = ch;
    }
  }
  Kq& q = g_kqs[kq];
  // A thread request fires once per poke (EV_ADD|EV_ENABLE); one still registered at
  // return does not ask for another round by itself.
  (void)returning;
  uint64_t top = data_buf + data_size;
  Kev evs[16];
  for (int i = 0; i < nerr; ++i) evs[i] = errs[i];
  if (other_servicer) {
    // Only the failed changes go back; the servicer picks up what the changes enabled.
    memcpy(reinterpret_cast<void*>(list), evs, static_cast<size_t>(nerr) * 72);
    memcpy(reinterpret_cast<void*>(list - 8), &id, 8);
    *data_left = data_size;
    return nerr;
  }
  // The servicer is known before collecting: producing an event may drop g_lock, and a
  // second thread must not start serving the queue meanwhile.
  q.servicing = true;
  q.servicer = thread;
  // Owned by another thread: its thread request waits for the owner (XNU binds no
  // servicer then); other events still go to this thread.
  int held[64], nheld = 0;
  if (q.owner && q.owner != thread) {
    for (uint16_t cur = q.knote_head; cur && nheld < 64; cur = g_knotes[cur - 1].kq_next) {
      int j = cur - 1;
      Knote& k = g_knotes[j];
      if (k.enabled && k.kev.filter == EVFILT_WORKLOOP) {
        k.enabled = false;
        held[nheld++] = j;
      }
    }
  }
  g_collecting_thread = thread;
  int n = nerr + collect(kq, evs + nerr, 16 - nerr, &top, data_buf, true);
  g_collecting_thread = 0;
  for (int j = 0; j < nheld; ++j) g_knotes[held[j]].enabled = true;
  q.servicing = n > 0;
  q.servicer = n > 0 ? thread : 0;
  if (n == 0 && !q.requested && !q.owner && !wl_lock_owner(kq)) {
    // Work that arrived while it was being served gets a new thread.
    for (uint16_t cur = q.knote_head; cur; cur = g_knotes[cur - 1].kq_next) {
      Knote& k = g_knotes[cur - 1];
      if (k.enabled && k.active) {
        q.requested = true;
        threads::workloop_request(q.wl_id, q.wl_qos);
        break;
      }
    }
  }
  memcpy(reinterpret_cast<void*>(list), evs, static_cast<size_t>(n) * 72);
  memcpy(reinterpret_cast<void*>(list - 8), &id, 8);  // kqueue_id_t before the list
  *data_left = top - data_buf;
  if (n) ILOG(kTrap, "  wl %#llx served by port %#x", (unsigned long long)id, thread);
  {
    Kev b{};
    b.ident = id;
    b.filter = 0;
    b.flags = static_cast<uint16_t>(returning);
    b.fflags = static_cast<uint32_t>(n);
    record('B', kq, b, static_cast<int>(thread));
  }
  for (int i = 0; i < n; ++i)
    ILOG(kTrap, "  wl %#llx deliver ident %#llx filter %d fflags %#x", (unsigned long long)id,
         (unsigned long long)evs[i].ident, evs[i].filter, evs[i].fflags);
  return n;
}

void socket_waiting(int fd) {
  mark_tracked_fd(fd);
  KevHold h;
  if (g_nwaiting < kMaxKnotes) {
    g_waiting[g_nwaiting++] = {fd, ++g_next_socket};
    sync_waiting_count();
  }
}

void socket_duplicated(int from, int to) {
  if (from == to || g_nwaiting_atomic.load(std::memory_order_acquire) == 0) return;
  KevHold h;
  forget_socket(to);
  uint64_t serial = waiting_socket(from);
  if (serial && g_nwaiting < kMaxKnotes) {
    mark_tracked_fd(to);
    g_waiting[g_nwaiting++] = {to, serial};
    sync_waiting_count();
  }
}

// Arms the read and write filters a waiting socket held back, on fd and on every waiting
// descriptor for the same socket (dup, dup2, dup3, F_DUPFD): the state is the socket's, as
// in XNU, so a connect or listen through any one of them wakes them all. Called with g_lock
// held.
static void arm_waiting(int fd) {
  uint64_t serial = waiting_socket(fd);
  if (!serial) return;
  for (int j = g_nwaiting - 1; j >= 0; --j) {
    if (g_waiting[j].serial != serial) continue;
    int alias = g_waiting[j].fd;
    g_waiting[j] = g_waiting[--g_nwaiting];
    sync_waiting_count();
    for (int i = 0; i < g_knote_end; ++i) {
      auto& k = g_knotes[i];
      if (!k.used || k.dying || k.kev.ident != uint64_t(alias)) continue;
      if (k.edge_fd >= 0) {
        if (int err = register_edge(i, k.edge_fd))
          ILOG(kMissing, "kevent: arming edge fd %d failed: errno %d", k.edge_fd, err);
      } else if (k.kev.filter == EVFILT_READ || k.kev.filter == EVFILT_WRITE) {
        epoll_arm(i);
      }
    }
  }
}

void socket_ready(int fd) {
  if (g_nwaiting_atomic.load(std::memory_order_acquire) == 0) return;
  KevHold h;
  arm_waiting(fd);
}

void socket_gone(int fd) {
  if (g_nwaiting_atomic.load(std::memory_order_acquire) == 0) return;
  KevHold h;
  forget_socket(fd);
}

void socket_connecting(int fd) {
  mark_tracked_fd(fd);
  KevHold h;
  set_sock_connecting(fd, true);
  arm_waiting(fd);
  for (int i = 0; i < g_knote_end; ++i) {
    auto& k = g_knotes[i];
    if (k.used && !k.dying && k.kev.ident == uint64_t(fd) && k.kev.filter == EVFILT_SOCK) epoll_arm(i);
  }
}

void fd_replaced(int fd) {
  if (fd < 0) return;
  KevHold h;
  forget_socket(fd);
  update_epoll(fd);  // the old file's registration went with it: MOD fails, ADD takes the new one
  // Loopback conversion replaces every alias, including the edge duplicate.
  // Wait for that duplicate's own dup3 before registering the new socket.
  for (int i = 0; i < g_knote_end; ++i) {
    auto& k = g_knotes[i];
    if (!k.used || k.edge_fd != fd) continue;
    k.edge_token = 0;
    if (int err = register_edge(i, fd))
      ILOG(kMissing, "kevent: restoring edge fd %d failed: errno %d", fd, err);
    break;
  }
}

int fd_closed(int fd) {
  if (fd < 0) return 0;
  if (fd < kEdgeFdMin && fd < 1024 &&
      !(g_ever_tracked_fd[fd >> 6].load(std::memory_order_acquire) & (1ull << (fd & 63))))
    return 0;
  KevHold h;
  // A guest close or dup2 can target the private duplicate. Move the watch
  // while fd is still occupied, then leave fd itself to the caller.
  if (fd >= kEdgeFdMin) {
    for (int i = 0; i < g_knote_end; ++i) {
      auto& k = g_knotes[i];
      if (!k.used || k.edge_fd != fd) continue;
      if (int err = watch_edge(i)) return err;
      epoll_ctl(g_epoll, EPOLL_CTL_DEL, fd, nullptr);
      break;
    }
  }
  // A later socket may reuse this kqueue's fd. Don't signal the socket or
  // close it in a forked child. -1 is reserved for workloops and workqueues.
  int queue = kq_from_fd(fd);
  if (queue >= 0) g_kqs[queue].fd = -2;
  set_sock_connecting(fd, false);
  forget_socket(fd);
  for (int i = 0; i < g_knote_end; ++i) {
    auto& k = g_knotes[i];
    if (queue >= 0 && k.used && k.kq == queue && k.edge_fd >= 0) {
      drop(i);
      continue;
    }
    if (!k.used || k.dying || k.kev.ident != uint64_t(fd)) continue;
    if (k.kev.filter != EVFILT_READ && k.kev.filter != EVFILT_WRITE && k.kev.filter != EVFILT_SOCK) continue;
    if (k.busy) {
      k.enabled = false;
      k.active = false;
      k.dying = true;
      if (k.in_epoll) {
        k.in_epoll = false;
        update_epoll(fd);
      }
    } else {
      drop(i);
    }
  }
  return 0;
}

void reset_after_fork() {
  new (&g_lock) Lock();
  g_kev_wakes = nullptr;
  g_busy_waiters = 0;
  memset(g_sock_connecting, 0, sizeof g_sock_connecting);
  // Spawn file actions can replace inherited descriptors without fd_closed.
  g_nwaiting = 0;
  g_nwaiting_atomic.store(0, std::memory_order_relaxed);
  g_ntimer_knotes = 0;
  g_timer_next_deadline = UINT64_MAX;
  g_timer_wake_mono_ns = UINT64_MAX;
  for (auto& w : g_ever_tracked_fd) w.store(0, std::memory_order_relaxed);
  // Only what the parent used is written: the tables are megabytes, and a page that is
  // written becomes this process's own (every guest process is a fork of its parent).
  for (int i = 0; i < g_knote_end; ++i) {
    if (g_knotes[i].used) {
      if (g_knotes[i].edge_fd >= 0) close(g_knotes[i].edge_fd);
      g_knotes[i] = {};
    }
    if (g_wl_waiters[i]) g_wl_waiters[i] = 0;
  }
  g_knote_end = 0;
  g_free_knote_hint = 0;
  for (int i = 0; i < g_kq_end; ++i) {
    Kq& q = g_kqs[i];
    if (!q.used) continue;
    if (q.fd >= 0) close(q.fd);
    q.used = false;
    q.workq = false;
    q.fd = -1;
    q.knote_head = 0;
    q.waiters.store(0, std::memory_order_relaxed);
    q.wl_id = 0;
    q.servicing = false;
    q.servicer = 0;
    q.requested = false;
    q.wl_qos = 0;
    q.owner = 0;
    q.held = false;
  }
  if (g_kq_end > 0) {
    for (auto& v : g_wl_hash)
      if (v) v = 0;
    g_wl_tombstones = 0;
    g_kq_end = 0;
  }
  g_workq_kq = -1;
  if (g_epoll >= 0) close(g_epoll);
  g_epoll = -1;
  g_threads_started = false;
}

bool watch_network(int fd) {
  KevHold h;
  start_threads();
  if (fd < 0) return true;  // periodic checks only
  epoll_event ev{};
  ev.events = EPOLLIN;
  ev.data.u64 = kNetworkEvent;
  return epoll_ctl(g_epoll, EPOLL_CTL_ADD, fd, &ev) == 0;
}

trap::Sys kqueue_create() {
  KevHold h;
  start_threads();
  for (int i = 0; i < kMaxKqs; ++i) {
    if (g_kqs[i].used) continue;
    int fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (fd < 0) return trap::Sys::fail(d::EMFILE_);
    g_kqs[i].used = true;
    g_kqs[i].workq = false;
    g_kqs[i].fd = fd;
    g_kqs[i].knote_head = 0;
    g_kqs[i].waiters.store(0, std::memory_order_relaxed);
    if (i >= g_kq_end) g_kq_end = i + 1;
    mark_tracked_fd(fd);
    return trap::Sys::ok(static_cast<uint64_t>(fd));
  }
  return trap::Sys::fail(d::ENOMEM_);
}

// kevent(kq, changelist, nchanges, eventlist, nevents, timeout)
// kevent64(kq, changelist, nchanges, eventlist, nevents, flags, timeout)
// kevent_qos(kq, changelist, nchanges, eventlist, nevents, data_out, data_available, flags)
// kqueue_workloop_ctl(cmd, options, params, size): KQ_WORKLOOP_CREATE (1) makes a
// workloop with scheduling parameters ahead of its first kevent_id, DESTROY (2) ends it.
// Without it libdispatch falls back to the Simulator path (a pthread root queue per such
// workloop) whose drain expects a real workloop. Scheduling parameters are not applied.
trap::Sys workloop_ctl(const uint64_t* a) {
  // struct kqueue_workloop_params { int version, flags; uint64_t id; int pri, pol, cpu_percent, refill_ms; }
  if (a[3] < 16 || !a[2]) return trap::Sys::fail(d::EINVAL_);
  uint64_t id;
  memcpy(&id, reinterpret_cast<void*>(a[2] + 8), 8);
  KevHold h;
  switch (a[0]) {
    case 1:
      if (find_workloop(id, false) >= 0) return trap::Sys::fail(d::EEXIST_);
      if (int q = find_workloop(id, true); q < 0) return trap::Sys::fail(d::ENOMEM_);
      else g_kqs[q].held = true;
      return trap::Sys::ok(0);
    case 2:
      // Its creation no longer holds it (libdispatch deletes its knotes first).
      if (int q = find_workloop(id, false); q < 0) return trap::Sys::fail(d::ENOENT_);
      else g_kqs[q].held = false;
      return trap::Sys::ok(0);
    default:
      return trap::Sys::fail(d::EINVAL_);
  }
}

trap::Sys kevent(trap::Ctx& c, int which, const uint64_t* a) {
  uint32_t flags = which == 369 ? static_cast<uint32_t>(a[5]) : which == 374 ? static_cast<uint32_t>(a[7]) : 0;
  uint64_t timeout_ptr = which == 363 ? a[5] : which == 369 ? a[6] : 0;
  int nchanges = static_cast<int>(a[2]), nevents = static_cast<int>(a[4]);
  if (which == 375) flags = static_cast<uint32_t>(a[7]);
  if (which == 375) {
    // kevent_id(id, changelist, nchanges, eventlist, nevents, data_out, data_available, flags)
    int out = 0, first_err = 0;
    KevHold h;
    int wkq = find_workloop(a[0], true);
    if (wkq < 0) return trap::Sys::fail(d::ENOMEM_);
    for (int i = 0; i < nchanges; ++i) {
      Kev ch = load(a[1] + static_cast<uint64_t>(i) * 72, 374);
      int err = ch.filter == EVFILT_WORKLOOP ? apply_workloop(wkq, ch) : apply(wkq, ch);
      if (err) {
        // As kevent: an error goes into the event list when there is room.
        if (out < nevents) {
          Kev e = ch;
          e.flags |= EV_ERROR;
          e.data = err;
          if (ch.filter == EVFILT_WORKLOOP && ch.ext[1])
            memcpy(&e.ext[3], reinterpret_cast<void*>(ch.ext[1]), 8);  // the value seen
          store(a[3] + static_cast<uint64_t>(out) * 72, 374, e);
          ++out;
        } else if (!first_err) {
          first_err = err;
        }
      }
    }
    if (first_err && !out) {
      ILOG(kMissing, "kevent_id %#llx flags %#x: errno %d", (unsigned long long)a[0], flags, first_err);
      return trap::Sys::fail(first_err);
    }
    return trap::Sys::ok(static_cast<uint64_t>(out));
  }
  int kq;
  int out = 0;
  {
    KevHold h;
    start_threads();
    if (flags & (KEVENT_FLAG_WORKQ | KEVENT_FLAG_WORKQ_MANAGER)) kq = workq_kq();
    else kq = kq_from_fd(static_cast<int>(a[0]));
    if (kq < 0) return trap::Sys::fail(d::EBADF_);
    for (int i = 0; i < nchanges; ++i) {
      Kev ch = load(a[1] + static_cast<uint64_t>(i) * stride(which), which);
      int err = apply(kq, ch);
      if ((err || (ch.flags & EV_RECEIPT)) && out < nevents) {
        Kev e = ch;
        e.flags = EV_ERROR;
        e.data = err;
        store(a[3] + static_cast<uint64_t>(out) * stride(which), which, e);
        ++out;
      } else if (err) {
        ILOG(kMissing, "kevent change ident %llu filter %d: errno %d", (unsigned long long)ch.ident, ch.filter, err);
      }
    }
  }
  if (out || nevents == 0 || (flags & KEVENT_FLAG_ERROR_EVENTS) || g_kqs[kq].workq)
    return trap::Sys::ok(static_cast<uint64_t>(out));

  // Wait for events.
  int64_t timeout_ns = -1;
  if (flags & KEVENT_FLAG_IMMEDIATE) timeout_ns = 0;
  if (timeout_ptr) {
    int64_t ts[2];
    memcpy(ts, reinterpret_cast<void*>(timeout_ptr), 16);
    timeout_ns = ts[0] * 1000000000 + ts[1];
  }
  struct timespec deadline;
  clock_gettime(CLOCK_MONOTONIC, &deadline);
  if (timeout_ns > 0) {
    deadline.tv_sec += timeout_ns / 1000000000;
    deadline.tv_nsec += timeout_ns % 1000000000;
    if (deadline.tv_nsec >= 1000000000) { deadline.tv_sec++; deadline.tv_nsec -= 1000000000; }
  }
  uint64_t data_top = 0, data_bottom = 0;
  if (which == 374 && a[5] && a[6]) {
    uint64_t avail;
    memcpy(&avail, reinterpret_cast<void*>(a[6]), 8);
    data_bottom = a[5];
    data_top = a[5] + avail;
  }
  Kev evs[64];
  while (true) {
    uint32_t seq = 0;
    int n = 0;
    bool will_wait = false;
    {
      KevHold h;
      int max = nevents < 64 ? nevents : 64;
      n = collect(kq, evs, max, data_top ? &data_top : nullptr, data_bottom, flags & KEVENT_FLAG_STACK_DATA);
      if (n == 0 && timeout_ns != 0) {
        seq = g_kqs[kq].seq.load(std::memory_order_relaxed);
        g_kqs[kq].waiters.fetch_add(1, std::memory_order_relaxed);
        will_wait = true;
      }
    }
    if (n > 0) {
      for (int i = 0; i < n; ++i) store(a[3] + static_cast<uint64_t>(i) * stride(which), which, evs[i]);
      if (which == 374 && a[6]) {
        uint64_t left = data_top - data_bottom;
        memcpy(reinterpret_cast<void*>(a[6]), &left, 8);
      }
      return trap::Sys::ok(static_cast<uint64_t>(n));
    }
    if (!will_wait) return trap::Sys::ok(0);
    struct timespec rel, *tp = nullptr;
    if (timeout_ns > 0) {
      struct timespec now;
      clock_gettime(CLOCK_MONOTONIC, &now);
      int64_t left = (deadline.tv_sec - now.tv_sec) * 1000000000ll + (deadline.tv_nsec - now.tv_nsec);
      if (left <= 0) {
        g_kqs[kq].waiters.fetch_sub(1, std::memory_order_relaxed);
        return trap::Sys::ok(0);
      }
      rel = {static_cast<time_t>(left / 1000000000), static_cast<long>(left % 1000000000)};
      tp = &rel;
    }
    futex_call(&g_kqs[kq].seq, FUTEX_WAIT_PRIVATE, static_cast<int>(seq), tp);
    g_kqs[kq].waiters.fetch_sub(1, std::memory_order_relaxed);
  }
}

int workq_collect(uint64_t changes, int nchanges, uint64_t list, uint64_t data_buf,
                  uint64_t data_size, uint64_t* data_left, bool manager) {
  KevHold h;
  int kq = workq_kq();
  for (int i = 0; i < nchanges; ++i) {
    Kev ch = load(changes + static_cast<uint64_t>(i) * 72, 374);
    int err = apply(kq, ch);
    if (err) ILOG(kMissing, "workq kevent change ident %llu filter %d: errno %d", (unsigned long long)ch.ident, ch.filter, err);
  }
  uint64_t top = data_buf + data_size;
  Kev evs[16];
  int n = collect(kq, evs, 16, &top, data_buf, true, manager ? 1 : 0);
  memcpy(reinterpret_cast<void*>(list), evs, static_cast<size_t>(n) * 72);
  for (int i = 0; i < n; ++i)
    ILOG(kTrap, "  kev deliver ident %#llx filter %d flags %#x fflags %#x data %lld",
         (unsigned long long)evs[i].ident, evs[i].filter, evs[i].flags, evs[i].fflags, (long long)evs[i].data);
  *data_left = top - data_buf;
  return n;
}

void workq_apply(uint64_t changes, int nchanges) {
  KevHold h;
  int kq = workq_kq();
  for (int i = 0; i < nchanges; ++i) {
    Kev ch = load(changes + static_cast<uint64_t>(i) * 72, 374);
    int err = apply(kq, ch);
    if (err) ILOG(kMissing, "workq kevent change ident %llu filter %d: errno %d", (unsigned long long)ch.ident, ch.filter, err);
  }
}

bool workq_pending(bool manager) {
  KevHold h;
  if (g_workq_kq < 0) return false;
  for (uint16_t cur = g_kqs[g_workq_kq].knote_head; cur; cur = g_knotes[cur - 1].kq_next) {
    Knote& k = g_knotes[cur - 1];
    if (k.enabled && k.active && is_manager(k.kev.qos) == manager)
      return true;
  }
  return false;
}

// Every kqueue of this process with its workloop state and its knotes (crash reports).
static void dump_state() {
  for (int q = 0; q < g_kq_end; ++q) {
    const Kq& k = g_kqs[q];
    if (!k.used) continue;
    logf("  kq %d%s wl %#llx servicing %d servicer %#x requested %d owner %#x qos %d", q, k.workq ? " (workq)" : "",
         (unsigned long long)k.wl_id, k.servicing, k.servicer, k.requested, k.owner, k.wl_qos);
    for (int i = 0; i < g_knote_end; ++i) {
      const Knote& n = g_knotes[i];
      if (!n.used || n.kq != q) continue;
      logf("    knote ident %#llx filter %d flags %#x fflags %#x udata %#llx enabled %d active %d busy %d dying %d deferred %d delivered %u",
           (unsigned long long)n.kev.ident, n.kev.filter, n.kev.flags, n.kev.fflags, (unsigned long long)n.kev.udata,
           n.enabled, n.active, n.busy, n.dying, n.defer_delete, n.delivered);
    }
  }
}

void dump_recent() {
  dump_state();
  uint32_t end = g_rec_next.load();
  uint32_t start = end > kRecs ? end - kRecs : 0;
  for (uint32_t j = start; j < end; ++j) {
    const Rec& r = g_recs[j % kRecs];
    logf("  kev %c kq %d ident %#llx filter %d flags %#x fflags %#x udata %#llx err/owner %#x%s", r.what, r.kq,
         (unsigned long long)r.ident, r.filter, r.flags, r.fflags, (unsigned long long)r.udata, r.err,
         r.what == 'd' ? " (no such knote)" : "");
  }
}

}  // namespace idroid::kevent
