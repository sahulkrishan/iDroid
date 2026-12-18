// SPDX-License-Identifier: GPL-3.0-or-later

// Native Linux/Android host test for kernel/threads.cpp workqueues (no firmware):
// 1. Fork while the parent's event manager is serving a kevent; child gets its own manager.
// 2. Non-workqueue threads calling WQOPS_THREAD_*_RETURN get EINVAL rather than fatal().
// 3. A worker whose TSD thread port is deallocated and restored by thread_self_trap parks,
//    restores a send right to its kThread object when needed, and restarts on reuse without fatal().
// 4. A workloop servicer whose thread port changes mid-upcall rebinds the workloop servicer
//    and continues draining ready events on WQOPS_THREAD_WORKLOOP_RETURN.
// 5. Repeated drop-and-return cycles (with and without thread_self_trap) reuse the worker's
//    underlying kThread port so processor_set_counts and port-name usage stay bounded.
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../../kernel/commpage.h"
#include "../../kernel/darwin.h"
#include "../../kernel/fileport.h"
#include "../../kernel/gen/trap_names.inc"
#include "../../kernel/ipc.h"
#include "../../kernel/kevent.h"
#include "../../kernel/log.h"
#include "../../kernel/path.h"
#include "../../kernel/proc.h"
#include "../../kernel/shm.h"
#include "../../kernel/signals.h"
#include "../../kernel/threads.h"
#include "../../kernel/trap.h"
#include "../../kernel/vm.h"

namespace idroid {
char g_exe_path[1024];  // the test replaces kernel/main.cpp
}

namespace {

int events[2];
int ctl_pipe[2];

struct Event {
  uint64_t id;
  int16_t filter;
  uint16_t flags;
  int32_t qos;
  uint64_t udata;
  uint32_t fflags, xflags;
  uint64_t data, ext[4];
};

// Raw Linux syscalls safe to issue from guest upcalls (where TPIDR_EL0 is ThreadHost*).
void linux_write(int fd, const void* buf, size_t n) {
  register long x0 asm("x0") = fd;
  register const void* x1 asm("x1") = buf;
  register size_t x2 asm("x2") = n;
  register long x8 asm("x8") = SYS_write;
  asm volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x8) : "memory");
}

void linux_read(int fd, void* buf, size_t n) {
  register long x0 asm("x0") = fd;
  register void* x1 asm("x1") = buf;
  register size_t x2 asm("x2") = n;
  register long x8 asm("x8") = SYS_read;
  asm volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x8) : "memory");
}

// Invokes a Darwin trap from inside a guest upcall through idroid_fast_svc_entry,
// capturing both x0 and the Darwin BSD error carry flag (NZCV.C).
struct DarwinTrapResult {
  uint64_t v0;
  bool err;
};

DarwinTrapResult guest_darwin_trap_checked(int64_t nr, uint64_t a0 = 0, uint64_t a1 = 0,
                                           uint64_t a2 = 0, uint64_t a3 = 0, uint64_t a4 = 0,
                                           uint64_t a5 = 0, uint64_t a6 = 0, uint64_t a7 = 0) {
  static_assert(__builtin_offsetof(idroid::ThreadHost, fast_uc) +
                    __builtin_offsetof(ucontext_t, uc_mcontext) +
                    __builtin_offsetof(mcontext_t, pc) ==
                1048);
  register uint64_t x0 asm("x0") = a0;
  register uint64_t x1 asm("x1") = a1;
  register uint64_t x2 asm("x2") = a2;
  register uint64_t x3 asm("x3") = a3;
  register uint64_t x4 asm("x4") = a4;
  register uint64_t x5 asm("x5") = a5;
  register uint64_t x6 asm("x6") = a6;
  register uint64_t x7 asm("x7") = a7;
  register int64_t x16 asm("x16") = nr;
  uint32_t carry = 0;
  asm volatile(
      "mrs x17, tpidr_el0\n"
      "str x15, [x17, #64]\n"
      "str x16, [x17, #72]\n"
      "adr x15, 1f\n"
      "str x15, [x17, #1048]\n"
      "b idroid_fast_svc_entry\n"
      "1:\n"
      "cset %w[carry], cs\n"
      : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7),
        "+r"(x16), [carry] "=r"(carry)
      :
      : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x17", "cc", "memory");
  return {x0, carry != 0};
}

uint64_t guest_darwin_trap(int64_t nr, uint64_t a0 = 0, uint64_t a1 = 0, uint64_t a2 = 0,
                           uint64_t a3 = 0, uint64_t a4 = 0, uint64_t a5 = 0) {
  return guest_darwin_trap_checked(nr, a0, a1, a2, a3, a4, a5).v0;
}

// The workqueue upcall runs as guest code, without host libc's thread pointer.
// Send the event's ident back through the pipe and stay in the upcall.
[[noreturn]] void manager(uint64_t, uint64_t, uint64_t, const uint64_t* list, uint64_t flags,
                          uint64_t n) {
  if (n == 1 && (flags & 0x00100000 /* WQ_FLAG_THREAD_EVENT_MANAGER */)) {
    linux_write(events[1], list, sizeof(*list));
  }
  for (;;) asm volatile("wfe");
}

bool delivered(uint64_t ident) {
  // kevent_qos_s (kernel/kevent.cpp): EVFILT_USER, EV_ADD | EV_ONESHOT,
  // _PTHREAD_PRIORITY_EVENT_MANAGER_FLAG, NOTE_TRIGGER.
  Event ev{ident, -10, 0x11, 0x02000000, 0, 0x01000000, 0, 0, {}};
  idroid::kevent::workq_apply(reinterpret_cast<uint64_t>(&ev), 1);
  pollfd p{events[0], POLLIN, 0};
  uint64_t got = 0;
  if (poll(&p, 1, 2000) == 1 && read(events[0], &got, sizeof got) == sizeof got && got == ident)
    return true;
  fprintf(stderr, "manager event %llu not delivered (pending: %d)\n",
          static_cast<unsigned long long>(ident), idroid::kevent::workq_pending(true));
  return false;
}

struct WorkerReport {
  uint32_t step;
  uint32_t kport;
  uint32_t self_port;
  uint32_t tsd_port;
};

[[noreturn]] void remint_worker_upcall(uint64_t self, uint64_t kport, uint64_t, const uint64_t*,
                                       uint64_t flags, uint64_t) {
  using namespace idroid::gen;
  const uint32_t tsd_port = *reinterpret_cast<const uint32_t*>(self + 16 + 8);
  const uint64_t task = guest_darwin_trap(-static_cast<int64_t>(M_task_self_trap));
  if (!(flags & 0x00020000 /* WQ_FLAG_THREAD_REUSE */)) {
    // Drop initial TSD send right, force M_thread_self_trap to mint a new port name (changing
    // th->thread_port while w->port had the old name), then drop that send right too.
    guest_darwin_trap(-static_cast<int64_t>(M__kernelrpc_mach_port_deallocate_trap), task, kport);
    uint32_t p2 =
        static_cast<uint32_t>(guest_darwin_trap(-static_cast<int64_t>(M_thread_self_trap)));
    guest_darwin_trap(-static_cast<int64_t>(M__kernelrpc_mach_port_deallocate_trap), task, p2);
    WorkerReport rep{1, static_cast<uint32_t>(kport), p2, tsd_port};
    linux_write(events[1], &rep, sizeof rep);
    guest_darwin_trap(B_workq_kernreturn, 0x004 /* WQOPS_THREAD_RETURN */);
  }
  uint32_t live =
      static_cast<uint32_t>(guest_darwin_trap(-static_cast<int64_t>(M_thread_self_trap)));
  WorkerReport rep{2, static_cast<uint32_t>(kport), live, tsd_port};
  linux_write(events[1], &rep, sizeof rep);
  for (;;) asm volatile("wfe");
}

bool test_worker_reminted_port() {
  using namespace idroid;
  threads::g_reg = {0, reinterpret_cast<uint64_t>(remint_worker_upcall), 16384, 0, 16, 8};
  ThreadHost* th = thread_prepare();
  ucontext_t uc{};
  trap::Ctx ctx{&uc, th};

  // Non-workqueue threads (with a valid ThreadHost*) calling WQOPS_THREAD_*_RETURN get EINVAL
  // rather than fatal().
  const uint64_t ret_ops[] = {0x004, 0x040, 0x100};
  for (uint64_t op : ret_ops) {
    uint64_t a[4] = {op, 0, 0, 0};
    if (threads::workq_kernreturn(ctx, a).err != darwin::EINVAL_) {
      fprintf(stderr, "non-worker workq_kernreturn(%#llx) did not return EINVAL\n",
              static_cast<unsigned long long>(op));
      return false;
    }
  }

  // Request an overcommit worker; after upcall #1 drops/re-mints its port and calls
  // WQOPS_THREAD_RETURN, issue follow-up requests until a parked worker is reused (step 2).
  uint64_t req[4] = {0x020 /* WQOPS_QUEUE_REQTHREADS */, 0, 1, 0x80000400ull};
  if (threads::workq_kernreturn(ctx, req).err != 0) return false;

  pollfd p{events[0], POLLIN, 0};
  bool saw_step1 = false;
  bool saw_step2 = false;
  for (int tries = 0; tries < 64 && !saw_step2; ++tries) {
    if (saw_step1) {
      if (threads::workq_kernreturn(ctx, req).err != 0) return false;
    }
    int pr = poll(&p, 1, saw_step1 ? 50 : 2000);
    if (pr < 0) return false;
    if (pr == 0) {
      if (!saw_step1) {
        fprintf(stderr, "timed out waiting for worker upcall #1\n");
        return false;
      }
      continue;
    }
    WorkerReport rep{};
    if (read(events[0], &rep, sizeof rep) != sizeof rep) return false;
    if (rep.step == 1) {
      if (!rep.kport || rep.tsd_port != rep.kport || !rep.self_port ||
          rep.self_port == rep.kport) {
        fprintf(stderr, "unexpected upcall #1 ports: kport=%#x self=%#x tsd=%#x\n", rep.kport,
                rep.self_port, rep.tsd_port);
        return false;
      }
      saw_step1 = true;
    } else if (rep.step == 2) {
      if (!rep.kport || rep.tsd_port != rep.kport || rep.self_port != rep.kport) {
        fprintf(stderr, "unexpected reused upcall #2 ports: kport=%#x self=%#x tsd=%#x\n",
                rep.kport, rep.self_port, rep.tsd_port);
        return false;
      }
      saw_step2 = true;
    } else {
      return false;
    }
  }
  if (!saw_step1 || !saw_step2) {
    fprintf(stderr, "reused worker upcall #2 never observed (step1=%d step2=%d)\n", saw_step1,
            saw_step2);
    return false;
  }
  return true;
}

[[noreturn]] void workloop_rebind_upcall(uint64_t, uint64_t kport, uint64_t, const uint64_t* list,
                                         uint64_t flags, uint64_t n) {
  using namespace idroid::gen;
  if (n >= 1 && (flags & 0x00400000 /* WQ_FLAG_THREAD_WORKLOOP */)) {
    uint64_t ident = list[0];
    if (ident == 10) {
      const uint64_t task = guest_darwin_trap(-static_cast<int64_t>(M_task_self_trap));
      guest_darwin_trap(-static_cast<int64_t>(M__kernelrpc_mach_port_deallocate_trap), task, kport);
      (void)guest_darwin_trap(-static_cast<int64_t>(M_thread_self_trap));
      linux_write(events[1], &ident, sizeof ident);
      char go = 0;
      linux_read(ctl_pipe[0], &go, 1);
      guest_darwin_trap(B_workq_kernreturn, 0x100 /* WQOPS_THREAD_WORKLOOP_RETURN */, 0, 0);
    }
    linux_write(events[1], &ident, sizeof ident);
  }
  for (;;) asm volatile("wfe");
}

bool test_workloop_servicer_rebind() {
  using namespace idroid;
  threads::g_reg = {0, reinterpret_cast<uint64_t>(workloop_rebind_upcall), 16384, 0, 16, 8};
  ucontext_t uc{};
  trap::Ctx ctx{&uc, current_thread()};

  constexpr uint64_t kWlId = 0x7777;
  Event ev10{10, -10 /* EVFILT_USER */, 0x11 /* EV_ADD|EV_ONESHOT */, 0x400, 0,
             0x01000000 /* NOTE_TRIGGER */, 0, 0, {}};
  uint64_t ka1[8] = {kWlId, reinterpret_cast<uint64_t>(&ev10), 1, 0, 0, 0, 0, 0};
  if (kevent::kevent(ctx, 375, ka1).err != 0) return false;

  pollfd p{events[0], POLLIN, 0};
  uint64_t got = 0;
  if (poll(&p, 1, 2000) != 1 || read(events[0], &got, sizeof got) != sizeof got || got != 10) {
    fprintf(stderr, "workloop event 10 not delivered (got %llu)\n",
            static_cast<unsigned long long>(got));
    return false;
  }

  // Queue event 20 on the same workloop while the servicer (with a re-minted thread port) is
  // still active, then let it return via WQOPS_THREAD_WORKLOOP_RETURN to drain event 20.
  Event ev20{20, -10, 0x11, 0x400, 0, 0x01000000, 0, 0, {}};
  uint64_t ka2[8] = {kWlId, reinterpret_cast<uint64_t>(&ev20), 1, 0, 0, 0, 0, 0};
  if (kevent::kevent(ctx, 375, ka2).err != 0) return false;
  char go = 1;
  if (write(ctl_pipe[1], &go, 1) != 1) return false;

  got = 0;
  if (poll(&p, 1, 2000) != 1 || read(events[0], &got, sizeof got) != sizeof got || got != 20) {
    fprintf(stderr, "workloop event 20 not drained after servicer port rebind (got %llu)\n",
            static_cast<unsigned long long>(got));
    return false;
  }
  return true;
}

constexpr uint32_t kDropCycles = 16;

[[noreturn]] void bounded_drop_upcall(uint64_t self, uint64_t kport, uint64_t, const uint64_t* list,
                                      uint64_t flags, uint64_t n) {
  using namespace idroid::gen;
  if (n >= 1 && (flags & 0x00400000 /* WQ_FLAG_THREAD_WORKLOOP */)) {
    const uint32_t step = static_cast<uint32_t>(list[0]);
    const uint32_t tsd_port = *reinterpret_cast<const uint32_t*>(self + 16 + 8);
    const uint32_t reused = (flags & 0x00020000 /* WQ_FLAG_THREAD_REUSE */) ? 1u : 0u;
    WorkerReport rep{step, static_cast<uint32_t>(kport), reused, tsd_port};
    linux_write(events[1], &rep, sizeof rep);
    if (step < kDropCycles) {
      char go = 0;
      linux_read(ctl_pipe[0], &go, 1);
      const uint64_t task = guest_darwin_trap(-static_cast<int64_t>(M_task_self_trap));
      guest_darwin_trap(-static_cast<int64_t>(M__kernelrpc_mach_port_deallocate_trap), task, kport);
      if ((step & 1u) == 0) {
        // Alternate pure drop-and-return with drop + thread_self_trap + drop.
        uint32_t p2 =
            static_cast<uint32_t>(guest_darwin_trap(-static_cast<int64_t>(M_thread_self_trap)));
        guest_darwin_trap(-static_cast<int64_t>(M__kernelrpc_mach_port_deallocate_trap), task, p2);
      }
      guest_darwin_trap(B_workq_kernreturn, 0x100 /* WQOPS_THREAD_WORKLOOP_RETURN */, 0, 0);
    }
  }
  for (;;) asm volatile("wfe");
}

bool test_repeated_drop_bounded_ports() {
  using namespace idroid;
  threads::g_reg = {0, reinterpret_cast<uint64_t>(bounded_drop_upcall), 16384, 0, 16, 8};
  ucontext_t uc{};
  trap::Ctx ctx{&uc, current_thread()};

  constexpr uint64_t kWlId = 0x8888;
  auto trigger = [&](uint64_t ident) {
    Event ev{ident, -10 /* EVFILT_USER */, 0x11 /* EV_ADD|EV_ONESHOT */, 0x400, 0,
             0x01000000 /* NOTE_TRIGGER */, 0, 0, {}};
    uint64_t ka[8] = {kWlId, reinterpret_cast<uint64_t>(&ev), 1, 0, 0, 0, 0, 0};
    return kevent::kevent(ctx, 375, ka).err == 0;
  };
  if (!trigger(1)) return false;

  pollfd p{events[0], POLLIN, 0};
  WorkerReport rep{};
  if (poll(&p, 1, 2000) != 1 || read(events[0], &rep, sizeof rep) != sizeof rep || rep.step != 1 ||
      !rep.kport || rep.tsd_port != rep.kport) {
    fprintf(stderr, "bounded-drop step 1 failed: step=%u kport=%#x tsd=%#x\n", rep.step, rep.kport,
            rep.tsd_port);
    return false;
  }

  const uint64_t orig_key = ipc::kobject_key(rep.kport, mig::Kobj::kThread);
  if (!orig_key) {
    fprintf(stderr, "bounded-drop step 1 kport %#x has no kThread key\n", rep.kport);
    return false;
  }
  uint32_t tasks0 = 0, threads0 = 0, tsize0 = 0, inuse0 = 0;
  ipc::processor_set_counts(tasks0, threads0);
  if (!ipc::port_space_basic_info(ipc::current_task(), tsize0, inuse0)) return false;

  uint32_t prev_kport = rep.kport;
  for (uint32_t step = 2; step <= kDropCycles; ++step) {
    if (!trigger(step)) return false;
    char go = 1;
    if (write(ctl_pipe[1], &go, 1) != 1) return false;
    rep = {};
    if (poll(&p, 1, 2000) != 1 || read(events[0], &rep, sizeof rep) != sizeof rep) {
      fprintf(stderr, "bounded-drop timed out at step %u\n", step);
      return false;
    }
    if (rep.step != step || !rep.kport || rep.tsd_port != rep.kport || rep.self_port != 1 ||
        rep.kport == prev_kport) {
      fprintf(stderr, "bounded-drop step %u mismatch: kport=%#x prev=%#x tsd=%#x reused=%u\n", step,
              rep.kport, prev_kport, rep.tsd_port, rep.self_port);
      return false;
    }
    if (ipc::kobject_key(rep.kport, mig::Kobj::kThread) != orig_key) {
      fprintf(stderr, "bounded-drop step %u allocated a different kThread object\n", step);
      return false;
    }
    prev_kport = rep.kport;
  }

  uint32_t tasks1 = 0, threads1 = 0, tsize1 = 0, inuse1 = 0;
  ipc::processor_set_counts(tasks1, threads1);
  if (!ipc::port_space_basic_info(ipc::current_task(), tsize1, inuse1)) return false;
  if (threads1 != threads0 || inuse1 != inuse0) {
    fprintf(stderr, "bounded-drop leaked ports: threads %u->%u inuse %u->%u\n", threads0, threads1,
            inuse0, inuse1);
    return false;
  }
  return true;
}

bool test_kqueue_close_reclaims_slots_and_knotes() {
  using namespace idroid;
  int pfd[2] = {-1, -1};
  if (pipe(pfd) != 0) return false;
  ThreadHost* th = thread_prepare();
  ucontext_t uc{};
  trap::Ctx ctx{&uc, th};

  // Register EVFILT_READ, EVFILT_TIMER, and EVFILT_USER on a kqueue, then close it
  // without EV_DELETE. Run 6,000 cycles (> kMaxKqs=4096 and > kMaxKnotes=16384 total).
  auto fill_kev = [](uint8_t* dst, uint64_t ident, int16_t filter, uint16_t flags, uint32_t fflags,
                     int64_t data, uint64_t udata) {
    std::memset(dst, 0, 32);
    std::memcpy(dst + 0, &ident, 8);
    std::memcpy(dst + 8, &filter, 2);
    std::memcpy(dst + 10, &flags, 2);
    std::memcpy(dst + 12, &fflags, 4);
    std::memcpy(dst + 16, &data, 8);
    std::memcpy(dst + 24, &udata, 8);
  };
  for (int i = 0; i < 6000; ++i) {
    auto kr = kevent::kqueue_create();
    if (kr.err != 0) {
      fprintf(stderr, "kqueue_create failed at iter %d: err=%d\n", i, kr.err);
      close(pfd[0]);
      close(pfd[1]);
      return false;
    }
    int kq = static_cast<int>(kr.v0);
    uint8_t ch[3 * 32], evs[3 * 32]{};
    // EV_ADD | EV_RECEIPT (0x1 | 0x40) verifies every knote registration actually succeeded.
    fill_kev(ch + 0, static_cast<uint64_t>(pfd[0]), -1 /* EVFILT_READ */, 0x41, 0, 0, 1);
    fill_kev(ch + 32, 42, -7 /* EVFILT_TIMER */, 0x41, 0, 60000, 2);
    fill_kev(ch + 64, 99, -10 /* EVFILT_USER */, 0x41, 0, 0, 3);
    uint64_t ka[6] = {static_cast<uint64_t>(kq), reinterpret_cast<uint64_t>(ch), 3,
                      reinterpret_cast<uint64_t>(evs), 3, 0};
    auto r = kevent::kevent(ctx, 363, ka);
    bool receipts_ok = (r.err == 0 && r.v0 == 3);
    for (int e = 0; e < 3 && receipts_ok; ++e) {
      uint16_t eflags = 0;
      int64_t edata = -1;
      std::memcpy(&eflags, evs + e * 32 + 10, 2);
      std::memcpy(&edata, evs + e * 32 + 16, 8);
      if (!(eflags & 0x4000) /* EV_ERROR */ || edata != 0) receipts_ok = false;
    }
    if (!receipts_ok) {
      fprintf(stderr, "kevent EV_ADD|EV_RECEIPT failed at iter %d (err=%d n=%llu)\n", i, r.err,
              static_cast<unsigned long long>(r.v0));
      kevent::fd_closed(kq);
      close(kq);
      close(pfd[0]);
      close(pfd[1]);
      return false;
    }
    if (kevent::fd_closed(kq) != 0) {
      close(kq);
      close(pfd[0]);
      close(pfd[1]);
      return false;
    }
    close(kq);
  }
  close(pfd[0]);
  close(pfd[1]);

  // Verify multiple threads blocked inside kevent() both wake with EBADF on close(kq),
  // even when a new kqueue immediately reuses the slot and becomes ready.
  auto kr = kevent::kqueue_create();
  if (kr.err != 0) return false;
  struct WaitState {
    int kq;
    int err;
    uint64_t took_ms;
  } ws[2]{{static_cast<int>(kr.v0), 0, 0}, {static_cast<int>(kr.v0), 0, 0}};
  pthread_t wt[2];
  auto waiter_fn = [](void* arg) -> void* {
    auto* w = static_cast<WaitState*>(arg);
    ucontext_t wuc{};
    idroid::trap::Ctx wctx{&wuc, nullptr};
    int64_t ts[2] = {5, 0};
    uint8_t ev[32]{};
    uint64_t args[6] = {static_cast<uint64_t>(w->kq), 0, 0,
                        reinterpret_cast<uint64_t>(ev), 1, reinterpret_cast<uint64_t>(ts)};
    struct timespec t0 {}, t1{};
    clock_gettime(CLOCK_MONOTONIC, &t0);
    auto r = idroid::kevent::kevent(wctx, 363, args);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    w->err = r.err;
    w->took_ms = static_cast<uint64_t>(
        (t1.tv_sec - t0.tv_sec) * 1000ll + (t1.tv_nsec - t0.tv_nsec) / 1000000ll);
    return nullptr;
  };
  for (int i = 0; i < 2; ++i) {
    if (pthread_create(&wt[i], nullptr, waiter_fn, &ws[i]) != 0) {
      kevent::fd_closed(ws[0].kq);
      close(ws[0].kq);
      if (i > 0) pthread_join(wt[0], nullptr);
      return false;
    }
  }
  usleep(30000);
  kevent::fd_closed(ws[0].kq);
  close(ws[0].kq);
  // Immediately create a replacement kqueue and post a ready event to verify neither
  // awakened waiter from the closed queue steals or stalls on the replacement slot.
  auto kr2 = kevent::kqueue_create();
  if (kr2.err == 0) {
    int kq2 = static_cast<int>(kr2.v0);
    uint8_t ch[32], ev[32]{};
    fill_kev(ch, 777, -10 /* EVFILT_USER */, 0x21 /* EV_ADD | EV_CLEAR */, 0x01000000 /* NOTE_TRIGGER */, 0, 0x777);
    uint64_t ka2[6] = {static_cast<uint64_t>(kq2), reinterpret_cast<uint64_t>(ch), 1, 0, 0, 0};
    if (kevent::kevent(ctx, 363, ka2).err != 0) {
      kevent::fd_closed(kq2);
      close(kq2);
      for (int i = 0; i < 2; ++i) pthread_join(wt[i], nullptr);
      return false;
    }
    for (int i = 0; i < 2; ++i) pthread_join(wt[i], nullptr);
    int64_t zero_ts[2] = {0, 0};
    uint64_t poll2[6] = {static_cast<uint64_t>(kq2), 0, 0, reinterpret_cast<uint64_t>(ev), 1,
                         reinterpret_cast<uint64_t>(zero_ts)};
    auto pr2 = kevent::kevent(ctx, 363, poll2);
    uint64_t got_ident = 0;
    std::memcpy(&got_ident, ev, 8);
    kevent::fd_closed(kq2);
    close(kq2);
    if (pr2.err != 0 || pr2.v0 != 1 || got_ident != 777) {
      fprintf(stderr, "replacement kqueue lost event: err=%d n=%llu ident=%llu\n", pr2.err,
              static_cast<unsigned long long>(pr2.v0), static_cast<unsigned long long>(got_ident));
      return false;
    }
  } else {
    for (int i = 0; i < 2; ++i) pthread_join(wt[i], nullptr);
    return false;
  }
  for (int i = 0; i < 2; ++i) {
    if (ws[i].err != darwin::EBADF_ || ws[i].took_ms >= 2000) {
      fprintf(stderr, "blocked kevent waiter %d on close: err=%d took_ms=%llu\n", i, ws[i].err,
              static_cast<unsigned long long>(ws[i].took_ms));
      return false;
    }
  }

  // Register the same Mach port on queue A then queue B, close A, and verify B still fires.
  uint32_t mport = ipc::port_allocate(1 /* MACH_PORT_RIGHT_RECEIVE */);
  if (!mport) return false;
  auto ka_res = kevent::kqueue_create();
  auto kb_res = kevent::kqueue_create();
  if (ka_res.err != 0 || kb_res.err != 0) {
    if (ka_res.err == 0) { kevent::fd_closed(static_cast<int>(ka_res.v0)); close(static_cast<int>(ka_res.v0)); }
    if (kb_res.err == 0) { kevent::fd_closed(static_cast<int>(kb_res.v0)); close(static_cast<int>(kb_res.v0)); }
    ipc::port_deallocate(mport);
    return false;
  }
  int kqA = static_cast<int>(ka_res.v0);
  int kqB = static_cast<int>(kb_res.v0);
  uint8_t ch_m[32], ev_m[32]{};
  fill_kev(ch_m, mport, -8 /* EVFILT_MACHPORT */, 1 /* EV_ADD */, 0, 0, 0x888);
  uint64_t regA[6] = {static_cast<uint64_t>(kqA), reinterpret_cast<uint64_t>(ch_m), 1, 0, 0, 0};
  uint64_t regB[6] = {static_cast<uint64_t>(kqB), reinterpret_cast<uint64_t>(ch_m), 1, 0, 0, 0};
  bool m_ok = kevent::kevent(ctx, 363, regA).err == 0 && kevent::kevent(ctx, 363, regB).err == 0;
  kevent::fd_closed(kqA);
  close(kqA);
  if (m_ok) {
    uint8_t msg[24]{};
    uint64_t sr = ipc::kernel_send(mport, 20 /* MACH_MSG_TYPE_MAKE_SEND */, msg, sizeof msg);
    int64_t wait_ts[2] = {2, 0};
    uint64_t pollB[6] = {static_cast<uint64_t>(kqB), 0, 0, reinterpret_cast<uint64_t>(ev_m), 1,
                         reinterpret_cast<uint64_t>(wait_ts)};
    auto rb = kevent::kevent(ctx, 363, pollB);
    uint64_t got_port = 0;
    std::memcpy(&got_port, ev_m, 8);
    if (sr != 0 || rb.err != 0 || rb.v0 != 1 || got_port != mport) {
      fprintf(stderr, "overlapping machport close broke kqB: sr=%#llx err=%d n=%llu ident=%llu\n",
              static_cast<unsigned long long>(sr), rb.err, static_cast<unsigned long long>(rb.v0),
              static_cast<unsigned long long>(got_port));
      m_ok = false;
    }
  }
  kevent::fd_closed(kqB);
  close(kqB);
  ipc::port_deallocate(mport);
  if (!m_ok) return false;

  // Register an already-readable Mach port while another thread is waiting on the queue.
  uint32_t rport = ipc::port_allocate(1 /* MACH_PORT_RIGHT_RECEIVE */);
  if (!rport) return false;
  uint8_t rmsg[24]{};
  if (ipc::kernel_send(rport, 20 /* MACH_MSG_TYPE_MAKE_SEND */, rmsg, sizeof rmsg) != 0) {
    ipc::port_deallocate(rport);
    return false;
  }
  auto kc_res = kevent::kqueue_create();
  if (kc_res.err != 0) {
    ipc::port_deallocate(rport);
    return false;
  }
  struct ReadyWaitState {
    int kq;
    int err;
    uint64_t count;
    uint64_t ident;
    uint64_t took_ms;
  } rws{static_cast<int>(kc_res.v0), 0, 0, 0, 0};
  pthread_t rwt;
  if (pthread_create(
          &rwt, nullptr,
          [](void* arg) -> void* {
            auto* w = static_cast<ReadyWaitState*>(arg);
            ucontext_t wuc{};
            idroid::trap::Ctx wctx{&wuc, nullptr};
            int64_t ts[2] = {5, 0};
            uint8_t ev[32]{};
            uint64_t args[6] = {static_cast<uint64_t>(w->kq), 0, 0,
                                reinterpret_cast<uint64_t>(ev), 1, reinterpret_cast<uint64_t>(ts)};
            struct timespec t0 {}, t1{};
            clock_gettime(CLOCK_MONOTONIC, &t0);
            auto r = idroid::kevent::kevent(wctx, 363, args);
            clock_gettime(CLOCK_MONOTONIC, &t1);
            w->err = r.err;
            w->count = r.v0;
            std::memcpy(&w->ident, ev, 8);
            w->took_ms = static_cast<uint64_t>(
                (t1.tv_sec - t0.tv_sec) * 1000ll + (t1.tv_nsec - t0.tv_nsec) / 1000000ll);
            return nullptr;
          },
          &rws) != 0) {
    kevent::fd_closed(rws.kq);
    close(rws.kq);
    ipc::port_deallocate(rport);
    return false;
  }
  usleep(20000);
  uint8_t ch_r[32];
  fill_kev(ch_r, rport, -8 /* EVFILT_MACHPORT */, 1 /* EV_ADD */, 0, 0, 0x999);
  uint64_t regC[6] = {static_cast<uint64_t>(rws.kq), reinterpret_cast<uint64_t>(ch_r), 1, 0, 0, 0};
  bool reg_ok = kevent::kevent(ctx, 363, regC).err == 0;
  pthread_join(rwt, nullptr);
  kevent::fd_closed(rws.kq);
  close(rws.kq);
  ipc::port_deallocate(rport);
  if (!reg_ok || rws.err != 0 || rws.count != 1 || rws.ident != rport || rws.took_ms >= 2000) {
    fprintf(stderr, "already-readable machport registration missed waiter wakeup: reg_ok=%d err=%d n=%llu ident=%llu took_ms=%llu\n",
            reg_ok, rws.err, static_cast<unsigned long long>(rws.count),
            static_cast<unsigned long long>(rws.ident), static_cast<unsigned long long>(rws.took_ms));
    return false;
  }
  return true;
}

bool run_in_fork(bool (*fn)()) {
  auto child = idroid::proc::fork();
  if (child.err) return false;
  if (child.v1) _exit(fn() ? 0 : 1);
  int status = 0;
  return wait(&status) >= 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

// ---- Constrained active-concurrency cap, BlockingGuard admission, and error cleanup ----
std::atomic<int> g_cap_in_flight{0};
std::atomic<int> g_cap_peak{0};
std::atomic<int> g_cap_done{0};
std::atomic<int> g_cap_gate{0};

[[noreturn]] void cap_worker_upcall(uint64_t, uint64_t, uint64_t, const uint64_t*, uint64_t,
                                    uint64_t) {
  int cur = g_cap_in_flight.fetch_add(1, std::memory_order_acq_rel) + 1;
  int prev = g_cap_peak.load(std::memory_order_relaxed);
  while (cur > prev && !g_cap_peak.compare_exchange_weak(prev, cur, std::memory_order_relaxed)) {}
  // Hold the core in guest userspace on an atomic gate (cannot be optimized away) until the
  // test verifies no extra constrained workers were admitted past max_active.
  for (uint64_t spins = 0; g_cap_gate.load(std::memory_order_acquire) == 0 && spins < 500000000ull;
       ++spins) {
    asm volatile("yield" ::: "memory");
  }
  g_cap_in_flight.fetch_sub(1, std::memory_order_acq_rel);
  g_cap_done.fetch_add(1, std::memory_order_release);
  guest_darwin_trap(idroid::gen::B_workq_kernreturn, 0x004 /* WQOPS_THREAD_RETURN */);
  for (;;) asm volatile("wfe");
}

std::atomic<int> g_blk_seq{0};
std::atomic<uint32_t>* g_blk_gate = nullptr;
std::atomic<int> g_blk_done{0};

[[noreturn]] void blocking_worker_upcall(uint64_t, uint64_t, uint64_t, const uint64_t*, uint64_t,
                                         uint64_t) {
  using namespace idroid::gen;
  int id = g_blk_seq.fetch_add(1, std::memory_order_acq_rel);
  if (id < 2) {
    // First two workers fill the max_active=2 cap and block in ulock_wait until the 3rd runs.
    while (g_blk_gate->load(std::memory_order_acquire) == 0) {
      guest_darwin_trap(B_ulock_wait, 1 /* UL_COMPARE_AND_WAIT */,
                        reinterpret_cast<uint64_t>(g_blk_gate), 0, 0);
    }
  } else {
    g_blk_gate->store(1, std::memory_order_release);
    guest_darwin_trap(B_ulock_wake, 1 | 0x100 /* UL_COMPARE_AND_WAIT | ULF_WAKE_ALL */,
                      reinterpret_cast<uint64_t>(g_blk_gate), 0);
  }
  g_blk_done.fetch_add(1, std::memory_order_release);
  guest_darwin_trap(B_workq_kernreturn, 0x004 /* WQOPS_THREAD_RETURN */);
  for (;;) asm volatile("wfe");
}

bool test_constrained_cap_and_blocking() {
  using namespace idroid;
  threads::g_max_active_constrained_override = 2;
  ThreadHost* th = thread_prepare();
  ucontext_t uc{};
  trap::Ctx ctx{&uc, th};

  // Part 1: 6 CPU-bound constrained requests with max_active=2 must hold strictly at 2 while
  // the atomic gate is closed, then finish all 6 once released.
  g_cap_in_flight.store(0);
  g_cap_peak.store(0);
  g_cap_done.store(0);
  g_cap_gate.store(0);
  threads::g_reg = {0, reinterpret_cast<uint64_t>(cap_worker_upcall), 16384, 0, 16, 8};
  uint64_t req6[4] = {0x020 /* WQOPS_QUEUE_REQTHREADS */, 0, 6, 0x00000400ull /* constrained */};
  if (threads::workq_kernreturn(ctx, req6).err != 0) return false;
  for (int i = 0; i < 2000 && g_cap_in_flight.load(std::memory_order_acquire) < 2; ++i) usleep(1000);
  if (g_cap_in_flight.load(std::memory_order_acquire) != 2) {
    g_cap_gate.store(1, std::memory_order_release);
    fprintf(stderr, "constrained cap: expected 2 in-flight workers, got %d\n",
            g_cap_in_flight.load());
    return false;
  }
  // Keep the gate closed briefly so any broken admission check has time to admit worker #3.
  usleep(20000);
  const int held_in_flight = g_cap_in_flight.load(std::memory_order_acquire);
  const int held_peak = g_cap_peak.load(std::memory_order_acquire);
  const int held_done = g_cap_done.load(std::memory_order_acquire);
  g_cap_gate.store(1, std::memory_order_release);
  if (held_in_flight != 2 || held_peak != 2 || held_done != 0) {
    fprintf(stderr, "constrained cap violated while gated: in_flight=%d peak=%d done=%d\n",
            held_in_flight, held_peak, held_done);
    return false;
  }
  for (int i = 0; i < 4000 && g_cap_done.load(std::memory_order_acquire) < 6; ++i) usleep(1000);
  if (g_cap_done.load() != 6) {
    fprintf(stderr, "constrained cap: only %d/6 completed\n", g_cap_done.load());
    return false;
  }
  if (g_cap_peak.load() > 2) {
    fprintf(stderr, "constrained cap exceeded: peak=%d > 2\n", g_cap_peak.load());
    return false;
  }
  for (int i = 0; i < 200 && threads::active_constrained_count() != 0; ++i) usleep(1000);
  if (threads::active_constrained_count() != 0) {
    fprintf(stderr, "constrained cap leaked active count: %d\n", threads::active_constrained_count());
    return false;
  }

  // Part 2: 2 constrained workers block in ulock_wait (filling max_active=2); a 3rd constrained
  // worker must still be admitted via BlockingGuard to wake them (no deadlock).
  uint64_t gate_addr = 0x170000000ull;
  if (vm::map_anon(&gate_addr, vm::kPage, 0, 1 /* ANYWHERE */, 3) != 0) return false;
  g_blk_gate = reinterpret_cast<std::atomic<uint32_t>*>(gate_addr);
  g_blk_gate->store(0, std::memory_order_relaxed);
  g_blk_seq.store(0);
  g_blk_done.store(0);
  threads::g_reg = {0, reinterpret_cast<uint64_t>(blocking_worker_upcall), 16384, 0, 16, 8};
  uint64_t req3[4] = {0x020, 0, 3, 0x00000400ull};
  if (threads::workq_kernreturn(ctx, req3).err != 0) return false;
  for (int i = 0; i < 3000 && g_blk_done.load(std::memory_order_acquire) < 3; ++i) usleep(1000);
  if (g_blk_done.load() != 3) {
    fprintf(stderr, "blocking admission deadlocked: done=%d/3 gate=%u active=%d\n", g_blk_done.load(),
            g_blk_gate->load(), threads::active_constrained_count());
    return false;
  }
  for (int i = 0; i < 200 && threads::active_constrained_count() != 0; ++i) usleep(1000);
  if (threads::active_constrained_count() != 0) {
    fprintf(stderr, "blocking admission leaked active count: %d\n", threads::active_constrained_count());
    return false;
  }
  return true;
}

std::atomic<int> g_wv_seq{0};
std::atomic<int> g_wv_done{0};
std::atomic<size_t> g_wv_read_total{0};
int g_wv_pipes[2][2] = {{-1, -1}, {-1, -1}};
uint64_t g_wv_page = 0;
constexpr size_t kWvChunkBytes = 4096;
size_t g_wv_bytes_per_pipe = 0;

[[noreturn]] void writev_blocking_worker_upcall(uint64_t, uint64_t, uint64_t, const uint64_t*,
                                                uint64_t, uint64_t) {
  using namespace idroid::gen;
  int id = g_wv_seq.fetch_add(1, std::memory_order_acq_rel);
  if (id < 2) {
    // Each writer fills its own pipe via blocking B_writev, occupying both max_active=2 slots
    // until BlockingGuard releases them and admits worker #2 to drain both pipes.
    uint64_t iov_addr = g_wv_page + static_cast<uint64_t>(id) * 64;
    uint64_t data_addr = g_wv_page + 4096;
    auto* iov = reinterpret_cast<struct iovec*>(iov_addr);
    iov[0] = {reinterpret_cast<void*>(data_addr), kWvChunkBytes / 2};
    iov[1] = {reinterpret_cast<void*>(data_addr + kWvChunkBytes / 2), kWvChunkBytes / 2};
    size_t remaining = g_wv_bytes_per_pipe;
    while (remaining > 0) {
      size_t want = remaining < kWvChunkBytes ? remaining : kWvChunkBytes;
      iov[0].iov_len = want / 2;
      iov[1].iov_len = want - iov[0].iov_len;
      uint64_t n = guest_darwin_trap(B_writev, static_cast<uint64_t>(g_wv_pipes[id][1]), iov_addr, 2);
      if (n == 0 || n > want) break;
      remaining -= n;
    }
    guest_darwin_trap(B_close, static_cast<uint64_t>(g_wv_pipes[id][1]));
  } else {
    uint64_t rbuf = g_wv_page + 8192;
    size_t got = 0;
    for (int p = 0; p < 2; ++p) {
      while (true) {
        uint64_t n = guest_darwin_trap(B_read, static_cast<uint64_t>(g_wv_pipes[p][0]), rbuf, 4096);
        if (n == 0 || n > 4096) break;
        got += n;
      }
      guest_darwin_trap(B_close, static_cast<uint64_t>(g_wv_pipes[p][0]));
    }
    g_wv_read_total.store(got, std::memory_order_release);
  }
  g_wv_done.fetch_add(1, std::memory_order_release);
  guest_darwin_trap(B_workq_kernreturn, 0x004 /* WQOPS_THREAD_RETURN */);
  for (;;) asm volatile("wfe");
}

bool test_blocking_writev_admission() {
  using namespace idroid;
  threads::g_max_active_constrained_override = 2;
  ThreadHost* th = thread_prepare();
  ucontext_t uc{};
  trap::Ctx ctx{&uc, th};
  if (pipe(g_wv_pipes[0]) != 0 || pipe(g_wv_pipes[1]) != 0) return false;
  // Query the actual Linux pipe capacity (differs on 4 KiB vs 16 KiB/64 KiB page kernels)
  // and write strictly more than that capacity per pipe so both writers are forced to block.
  size_t max_cap = 65536;
  for (int p = 0; p < 2; ++p) {
    int sz = fcntl(g_wv_pipes[p][1], F_GETPIPE_SZ);
    if (sz > 0 && static_cast<size_t>(sz) > max_cap) max_cap = static_cast<size_t>(sz);
  }
  g_wv_bytes_per_pipe = ((max_cap + 65536 + kWvChunkBytes - 1) / kWvChunkBytes) * kWvChunkBytes;
  uint64_t page = 0x170000000ull;
  if (vm::map_anon(&page, vm::kPage * 4, 0, 1 /* ANYWHERE */, 3) != 0) return false;
  g_wv_page = page;
  memset(reinterpret_cast<void*>(page + 4096), 0x5a, kWvChunkBytes);
  g_wv_seq.store(0);
  g_wv_done.store(0);
  g_wv_read_total.store(0);
  threads::g_reg = {0, reinterpret_cast<uint64_t>(writev_blocking_worker_upcall), 16384, 0, 16, 8};
  uint64_t req3[4] = {0x020, 0, 3, 0x00000400ull};
  if (threads::workq_kernreturn(ctx, req3).err != 0) return false;
  for (int i = 0; i < 4000 && g_wv_done.load(std::memory_order_acquire) < 3; ++i) usleep(1000);
  const size_t expected = 2u * g_wv_bytes_per_pipe;
  if (g_wv_done.load() != 3 || g_wv_read_total.load() != expected) {
    fprintf(stderr, "writev blocking admission failed: done=%d/3 read=%zu/%zu active=%d\n",
            g_wv_done.load(), g_wv_read_total.load(), expected, threads::active_constrained_count());
    return false;
  }
  for (int i = 0; i < 200 && threads::active_constrained_count() != 0; ++i) usleep(1000);
  if (threads::active_constrained_count() != 0) {
    fprintf(stderr, "writev blocking admission leaked active count: %d\n",
            threads::active_constrained_count());
    return false;
  }
  return true;
}

std::atomic<int> g_open_seq{0};
std::atomic<int> g_open_done{0};
std::atomic<int> g_open_ok{0};
std::atomic<int> g_open_released{0};
int g_open_held[2] = {-1, -1};
uint64_t g_open_paths[2] = {0, 0};

[[noreturn]] void blocking_open_worker_upcall(uint64_t, uint64_t, uint64_t, const uint64_t*,
                                              uint64_t, uint64_t) {
  using namespace idroid::gen;
  int id = g_open_seq.fetch_add(1, std::memory_order_acq_rel);
  if (id < 2) {
    // Both slots block in O_EXLOCK open until worker #2 is admitted to release the held locks.
    auto res = guest_darwin_trap_checked(
        B_open, g_open_paths[id],
        static_cast<uint64_t>(O_RDWR | idroid::darwin::O_EXLOCK_), 0600);
    if (!res.err && static_cast<int>(res.v0) >= 3 &&
        g_open_released.load(std::memory_order_acquire) != 0) {
      g_open_ok.fetch_add(1, std::memory_order_release);
      guest_darwin_trap_checked(B_close, res.v0);
    } else if (!res.err && static_cast<int>(res.v0) >= 3) {
      guest_darwin_trap_checked(B_close, res.v0);
    }
  } else {
    g_open_released.store(1, std::memory_order_release);
    guest_darwin_trap_checked(B_close, static_cast<uint64_t>(g_open_held[0]));
    guest_darwin_trap_checked(B_close, static_cast<uint64_t>(g_open_held[1]));
  }
  g_open_done.fetch_add(1, std::memory_order_release);
  guest_darwin_trap(B_workq_kernreturn, 0x004 /* WQOPS_THREAD_RETURN */);
  for (;;) asm volatile("wfe");
}

bool test_blocking_open_exlock_admission() {
  using namespace idroid;
  threads::g_max_active_constrained_override = 2;
  rlimit was{}, now{};
  fileport::raise_open_files(was, now);
  if (now.rlim_cur <= static_cast<rlim_t>(fileport::kPrivate + 16)) {
    fprintf(stderr, "blocking O_EXLOCK open: RLIMIT_NOFILE too low (%llu <= %d)\n",
            static_cast<unsigned long long>(now.rlim_cur), fileport::kPrivate + 16);
    return false;
  }
  trap::init_status_lock();
  char tmpl[128];
  const char* base_tmp = getenv("TMPDIR");
  if (!base_tmp || !*base_tmp || access(base_tmp, W_OK) != 0)
    base_tmp = access("/tmp", W_OK) == 0 ? "/tmp" : "/data/local/tmp";
  snprintf(tmpl, sizeof tmpl, "%s/wq_open_XXXXXX", base_tmp);
  char* dir = mkdtemp(tmpl);
  if (!dir) return false;
  path::set_root(dir);
  char p0[256], p1[256];
  snprintf(p0, sizeof p0, "%s/lock0", dir);
  snprintf(p1, sizeof p1, "%s/lock1", dir);
  g_open_held[0] = open(p0, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  g_open_held[1] = open(p1, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (g_open_held[0] < 0 || g_open_held[1] < 0 ||
      flock(g_open_held[0], LOCK_EX) != 0 || flock(g_open_held[1], LOCK_EX) != 0) {
    if (g_open_held[0] >= 0) close(g_open_held[0]);
    if (g_open_held[1] >= 0) close(g_open_held[1]);
    unlink(p0);
    unlink(p1);
    rmdir(dir);
    return false;
  }
  uint64_t page = 0x170000000ull;
  if (vm::map_anon(&page, vm::kPage, 0, 1 /* ANYWHERE */, 3) != 0) return false;
  strcpy(reinterpret_cast<char*>(page), "/lock0");
  strcpy(reinterpret_cast<char*>(page + 64), "/lock1");
  g_open_paths[0] = page;
  g_open_paths[1] = page + 64;
  g_open_seq.store(0);
  g_open_done.store(0);
  g_open_ok.store(0);
  g_open_released.store(0);

  ThreadHost* th = thread_prepare();
  ucontext_t uc{};
  trap::Ctx ctx{&uc, th};
  threads::g_reg = {0, reinterpret_cast<uint64_t>(blocking_open_worker_upcall), 16384, 0, 16, 8};
  uint64_t req3[4] = {0x020, 0, 3, 0x00000400ull};
  bool ok = threads::workq_kernreturn(ctx, req3).err == 0;
  for (int i = 0; ok && i < 4000 && g_open_done.load(std::memory_order_acquire) < 3; ++i)
    usleep(1000);
  if (!ok || g_open_done.load() != 3 || g_open_ok.load() != 2) {
    fprintf(stderr, "blocking O_EXLOCK open failed: done=%d/3 opened=%d/2 released=%d active=%d\n",
            g_open_done.load(), g_open_ok.load(), g_open_released.load(),
            threads::active_constrained_count());
    ok = false;
  }
  for (int i = 0; ok && i < 200 && threads::active_constrained_count() != 0; ++i) usleep(1000);
  if (ok && threads::active_constrained_count() != 0) {
    fprintf(stderr, "blocking O_EXLOCK open leaked active count: %d\n",
            threads::active_constrained_count());
    ok = false;
  }
  unlink(p0);
  unlink(p1);
  rmdir(dir);
  return ok;
}

std::atomic<int> g_cx_seq{0};
std::atomic<int> g_cx_done{0};
std::atomic<int> g_cx_ok{0};
std::atomic<int> g_cx_draining{0};
int g_cx_srv = -1;
int g_cx_cli[2] = {-1, -1};
uint64_t g_cx_ep_addr = 0;
int g_cx_drain_target = 0;

[[noreturn]] void blocking_connectx_worker_upcall(uint64_t, uint64_t, uint64_t, const uint64_t*,
                                                  uint64_t, uint64_t) {
  using namespace idroid::gen;
  int id = g_cx_seq.fetch_add(1, std::memory_order_acq_rel);
  if (id < 2) {
    // Both slots block in B_connectx against a full accept queue until worker #2 drains it.
    auto res = guest_darwin_trap_checked(B_connectx, static_cast<uint64_t>(g_cx_cli[id]),
                                         g_cx_ep_addr, 0, 0, 0, 0, 0, 0);
    if (!res.err && g_cx_draining.load(std::memory_order_acquire) != 0)
      g_cx_ok.fetch_add(1, std::memory_order_release);
    guest_darwin_trap_checked(B_close, static_cast<uint64_t>(g_cx_cli[id]));
  } else {
    g_cx_draining.store(1, std::memory_order_release);
    for (int k = 0; k < g_cx_drain_target; ++k) {
      auto acc = guest_darwin_trap_checked(B_accept, static_cast<uint64_t>(g_cx_srv), 0, 0);
      if (!acc.err) guest_darwin_trap_checked(B_close, acc.v0);
    }
  }
  g_cx_done.fetch_add(1, std::memory_order_release);
  guest_darwin_trap(B_workq_kernreturn, 0x004 /* WQOPS_THREAD_RETURN */);
  for (;;) asm volatile("wfe");
}

bool test_blocking_connectx_admission() {
  using namespace idroid;
  threads::g_max_active_constrained_override = 2;
  struct DarwinEndpoints {
    uint32_t srcif;
    uint64_t src;
    uint32_t src_len;
    uint64_t dst;
    uint32_t dst_len;
  };

  uint64_t page = 0x170000000ull;
  if (vm::map_anon(&page, vm::kPage, 0, 1 /* ANYWHERE */, 3) != 0) return false;
  memset(reinterpret_cast<void*>(page), 0, vm::kPage);

  // Prefer AF_UNIX pathname stream (unblocks in <1 ms once accepted); fall back to AF_INET
  // loopback if the host SELinux policy denies pathname socket binds (e.g. Android shell).
  char tmpl[128];
  const char* base_tmp = getenv("TMPDIR");
  if (!base_tmp || !*base_tmp || access(base_tmp, W_OK) != 0)
    base_tmp = access("/tmp", W_OK) == 0 ? "/tmp" : "/data/local/tmp";
  snprintf(tmpl, sizeof tmpl, "%s/wq_cx_XXXXXX", base_tmp);
  char* dir = mkdtemp(tmpl);
  char sock_path[256] = {};
  int pre[2] = {-1, -1};
  bool use_unix = false;
  g_cx_srv = -1;

  if (dir) {
    path::set_root(dir);
    snprintf(sock_path, sizeof sock_path, "%s/s", dir);
    int srv = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_un un{};
    un.sun_family = AF_UNIX;
    strncpy(un.sun_path, sock_path, sizeof(un.sun_path) - 1);
    if (srv >= 0 && bind(srv, reinterpret_cast<sockaddr*>(&un), sizeof un) == 0 &&
        listen(srv, 1) == 0) {
      g_cx_srv = srv;
      use_unix = true;
      for (int i = 0; i < 2; ++i) {
        pre[i] = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (pre[i] < 0 || connect(pre[i], reinterpret_cast<sockaddr*>(&un), sizeof un) != 0)
          use_unix = false;
      }
      if (use_unix) {
        g_cx_cli[0] = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        g_cx_cli[1] = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        // Darwin sockaddr_un: { uint8_t sun_len; uint8_t sun_family = 1; char sun_path[104]; }
        uint8_t* dst = reinterpret_cast<uint8_t*>(page + 128);
        const char* gpath = "/s";
        dst[0] = static_cast<uint8_t>(2 + strlen(gpath) + 1);
        dst[1] = 1;  // AF_UNIX
        strcpy(reinterpret_cast<char*>(dst + 2), gpath);
        auto* ep = reinterpret_cast<DarwinEndpoints*>(page);
        ep->dst = page + 128;
        ep->dst_len = dst[0];
      } else {
        for (int i = 0; i < 2; ++i) if (pre[i] >= 0) { close(pre[i]); pre[i] = -1; }
        close(srv);
        g_cx_srv = -1;
      }
    } else if (srv >= 0) {
      close(srv);
    }
  }

  if (!use_unix) {
    int srv = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (srv < 0) return false;
    sockaddr_in sin{};
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sin.sin_port = 0;
    socklen_t slen = sizeof sin;
    if (bind(srv, reinterpret_cast<sockaddr*>(&sin), sizeof sin) != 0 ||
        getsockname(srv, reinterpret_cast<sockaddr*>(&sin), &slen) != 0 ||
        listen(srv, 1) != 0) {
      close(srv);
      return false;
    }
    g_cx_srv = srv;
    for (int i = 0; i < 2; ++i) {
      pre[i] = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
      if (pre[i] < 0 || connect(pre[i], reinterpret_cast<sockaddr*>(&sin), sizeof sin) != 0) {
        for (int j = 0; j <= i; ++j) if (pre[j] >= 0) close(pre[j]);
        close(srv);
        return false;
      }
    }
    g_cx_cli[0] = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    g_cx_cli[1] = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    // Darwin sockaddr_in: { uint8_t sin_len; uint8_t sin_family = 2; uint16_t sin_port; ... }
    uint8_t* dst = reinterpret_cast<uint8_t*>(page + 128);
    dst[0] = 16;
    dst[1] = 2;  // AF_INET
    memcpy(dst + 2, &sin.sin_port, 2);
    memcpy(dst + 4, &sin.sin_addr, 4);
    auto* ep = reinterpret_cast<DarwinEndpoints*>(page);
    ep->dst = page + 128;
    ep->dst_len = 16;
  }

  g_cx_ep_addr = page;
  g_cx_drain_target = 4;  // 2 pre-connected + 2 workers blocked in B_connectx
  g_cx_seq.store(0);
  g_cx_done.store(0);
  g_cx_ok.store(0);
  g_cx_draining.store(0);

  ThreadHost* th = thread_prepare();
  ucontext_t uc{};
  trap::Ctx ctx{&uc, th};
  threads::g_reg = {0, reinterpret_cast<uint64_t>(blocking_connectx_worker_upcall), 16384, 0, 16, 8};
  uint64_t req3[4] = {0x020, 0, 3, 0x00000400ull};
  bool ok = g_cx_cli[0] >= 0 && g_cx_cli[1] >= 0 && threads::workq_kernreturn(ctx, req3).err == 0;
  for (int i = 0; ok && i < 6000 && g_cx_done.load(std::memory_order_acquire) < 3; ++i)
    usleep(1000);
  if (!ok || g_cx_done.load() != 3 || g_cx_ok.load() != 2) {
    fprintf(stderr, "blocking connectx failed: done=%d/3 connected=%d/2 draining=%d active=%d\n",
            g_cx_done.load(), g_cx_ok.load(), g_cx_draining.load(),
            threads::active_constrained_count());
    ok = false;
  }
  for (int i = 0; ok && i < 200 && threads::active_constrained_count() != 0; ++i) usleep(1000);
  if (ok && threads::active_constrained_count() != 0) {
    fprintf(stderr, "blocking connectx leaked active count: %d\n",
            threads::active_constrained_count());
    ok = false;
  }
  for (int i = 0; i < 2; ++i) if (pre[i] >= 0) close(pre[i]);
  if (g_cx_srv >= 0) close(g_cx_srv);
  if (sock_path[0]) unlink(sock_path);
  if (dir) rmdir(dir);
  return ok;
}

std::atomic<int> g_nb_in_flight{0};
std::atomic<int> g_nb_peak{0};
std::atomic<int> g_nb_calls{0};
std::atomic<int> g_nb_done{0};
std::atomic<int> g_nb_gate{0};
int g_nb_sock = -1;
int g_nb_dgram_sock = -1;
uint64_t g_nb_buf = 0;
uint64_t g_nb_msghdr = 0;

[[noreturn]] void nonblocking_sock_worker_upcall(uint64_t, uint64_t, uint64_t, const uint64_t*,
                                                 uint64_t, uint64_t) {
  using namespace idroid::gen;
  int cur = g_nb_in_flight.fetch_add(1, std::memory_order_acq_rel) + 1;
  int prev = g_nb_peak.load(std::memory_order_relaxed);
  while (cur > prev && !g_nb_peak.compare_exchange_weak(prev, cur, std::memory_order_relaxed)) {}
  // Repeatedly exercise both (a) recvfrom(flags=0) on an empty O_NONBLOCK socket and
  // (b) sendmsg(flags=0) on a blocking AF_UNIX SOCK_DGRAM socket (which forces MSG_DONTWAIT
  // internally): neither may release a constrained slot or admit worker #3 past max_active=2.
  for (int i = 0; g_nb_gate.load(std::memory_order_acquire) == 0 && i < 200000; ++i) {
    guest_darwin_trap_checked(B_recvfrom, static_cast<uint64_t>(g_nb_sock), g_nb_buf, 64, 0, 0, 0);
    guest_darwin_trap_checked(B_sendmsg, static_cast<uint64_t>(g_nb_dgram_sock), g_nb_msghdr, 0);
    g_nb_calls.fetch_add(1, std::memory_order_release);
  }
  g_nb_in_flight.fetch_sub(1, std::memory_order_acq_rel);
  g_nb_done.fetch_add(1, std::memory_order_release);
  guest_darwin_trap(B_workq_kernreturn, 0x004 /* WQOPS_THREAD_RETURN */);
  for (;;) asm volatile("wfe");
}

bool test_nonblocking_socket_preserves_cap() {
  using namespace idroid;
  threads::g_max_active_constrained_override = 2;
  int fds[2] = {-1, -1};
  int dfds[2] = {-1, -1};
  if (socketpair(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, fds) != 0) return false;
  if (socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0, dfds) != 0) {
    close(fds[0]);
    close(fds[1]);
    return false;
  }
  g_nb_sock = fds[0];
  g_nb_dgram_sock = dfds[0];
  uint64_t buf = 0x170000000ull;
  if (vm::map_anon(&buf, vm::kPage, 0, 1 /* ANYWHERE */, 3) != 0) {
    close(fds[0]);
    close(fds[1]);
    close(dfds[0]);
    close(dfds[1]);
    return false;
  }
  memset(reinterpret_cast<void*>(buf), 0, vm::kPage);
  // Build a Darwin msghdr + single iovec in guest memory for B_sendmsg(flags=0).
  struct DarwinMsghdr {
    uint64_t name;
    uint32_t name_len;
    uint32_t pad0;
    uint64_t iov;
    int32_t count;
    uint32_t pad1;
    uint64_t control;
    uint32_t control_len;
    int32_t flags;
  };
  auto* iov = reinterpret_cast<struct iovec*>(buf + 128);
  iov->iov_base = reinterpret_cast<void*>(buf + 256);
  iov->iov_len = 32;
  auto* mh = reinterpret_cast<DarwinMsghdr*>(buf + 192);
  mh->iov = buf + 128;
  mh->count = 1;
  g_nb_buf = buf;
  g_nb_msghdr = buf + 192;
  g_nb_in_flight.store(0);
  g_nb_peak.store(0);
  g_nb_calls.store(0);
  g_nb_done.store(0);
  g_nb_gate.store(0);

  ThreadHost* th = thread_prepare();
  ucontext_t uc{};
  trap::Ctx ctx{&uc, th};
  threads::g_reg = {0, reinterpret_cast<uint64_t>(nonblocking_sock_worker_upcall), 16384, 0, 16, 8};
  uint64_t req3[4] = {0x020, 0, 3, 0x00000400ull};
  bool ok = threads::workq_kernreturn(ctx, req3).err == 0;
  for (int i = 0; ok && i < 2000 &&
                  (g_nb_in_flight.load(std::memory_order_acquire) < 2 ||
                   g_nb_calls.load(std::memory_order_acquire) < 200);
       ++i)
    usleep(1000);
  if (ok) usleep(15000);
  const int held_in_flight = g_nb_in_flight.load(std::memory_order_acquire);
  const int held_peak = g_nb_peak.load(std::memory_order_acquire);
  const int held_calls = g_nb_calls.load(std::memory_order_acquire);
  g_nb_gate.store(1, std::memory_order_release);
  if (!ok || held_in_flight != 2 || held_peak != 2 || held_calls < 200) {
    fprintf(stderr, "nonblocking/local-dgram cap violated: in_flight=%d peak=%d calls=%d\n",
            held_in_flight, held_peak, held_calls);
    ok = false;
  }
  for (int i = 0; ok && i < 3000 && g_nb_done.load(std::memory_order_acquire) < 3; ++i)
    usleep(1000);
  if (ok && (g_nb_done.load() != 3 || g_nb_peak.load() > 2)) {
    fprintf(stderr, "nonblocking/local-dgram test failed: done=%d/3 peak=%d\n", g_nb_done.load(),
            g_nb_peak.load());
    ok = false;
  }
  for (int i = 0; ok && i < 200 && threads::active_constrained_count() != 0; ++i) usleep(1000);
  if (ok && threads::active_constrained_count() != 0) {
    fprintf(stderr, "nonblocking/local-dgram test leaked active count: %d\n",
            threads::active_constrained_count());
    ok = false;
  }
  close(fds[0]);
  close(fds[1]);
  close(dfds[0]);
  close(dfds[1]);
  return ok;
}

std::atomic<int> g_stress_done{0};

[[noreturn]] void stress_worker_upcall(uint64_t, uint64_t, uint64_t, const uint64_t*, uint64_t,
                                       uint64_t) {
  g_stress_done.fetch_add(1, std::memory_order_release);
  guest_darwin_trap(idroid::gen::B_workq_kernreturn, 0x004 /* WQOPS_THREAD_RETURN */);
  for (;;) asm volatile("wfe");
}

bool test_failed_worker_create_cleanup() {
  using namespace idroid;
  threads::g_max_active_constrained_override = 4;
  ThreadHost* th = thread_prepare();
  ucontext_t uc{};
  trap::Ctx ctx{&uc, th};
  g_stress_done.store(0);
  threads::g_reg = {0, reinterpret_cast<uint64_t>(stress_worker_upcall), 16384, 0, 16, 8};

  // Repeated thread-creation failures must roll back worker/active counters and release
  // guest stacks and thread ports cleanly rather than leaking on every retry.
  const int before_workers = threads::worker_count();
  const int before_active = threads::active_constrained_count();
  uint32_t tasks0 = 0, threads0 = 0, tsize0 = 0, inuse0 = 0;
  ipc::processor_set_counts(tasks0, threads0);
  if (!ipc::port_space_basic_info(ipc::current_task(), tsize0, inuse0)) return false;
  uint64_t probe0 = 0x170000000ull;
  if (vm::map_anon(&probe0, vm::kPage, 0, 1 /* ANYWHERE */, 3) != 0) return false;
  vm::deallocate(probe0, vm::kPage);

  constexpr int kFails = 64;
  threads::g_fail_worker_create_count = kFails;
  for (int i = 0; i < kFails; ++i) {
    uint64_t req[4] = {0x020, 0, 1, 0x00000400ull};
    if (threads::workq_kernreturn(ctx, req).err != 0) return false;
  }
  if (threads::g_fail_worker_create_count != 0) {
    fprintf(stderr, "failed create test did not consume failures: left=%d\n",
            threads::g_fail_worker_create_count);
    return false;
  }
  uint32_t tasks1 = 0, threads1 = 0, tsize1 = 0, inuse1 = 0;
  ipc::processor_set_counts(tasks1, threads1);
  if (!ipc::port_space_basic_info(ipc::current_task(), tsize1, inuse1)) return false;
  uint64_t probe1 = 0x170000000ull;
  if (vm::map_anon(&probe1, vm::kPage, 0, 1 /* ANYWHERE */, 3) != 0) return false;
  vm::deallocate(probe1, vm::kPage);
  if (threads::worker_count() != before_workers ||
      threads::active_constrained_count() != before_active ||
      threads1 != threads0 || inuse1 != inuse0 || probe1 != probe0) {
    fprintf(stderr,
            "failed create leaked resources: workers %d->%d active %d->%d "
            "kthreads %u->%u ports %u->%u vm %#llx->%#llx\n",
            before_workers, threads::worker_count(), before_active,
            threads::active_constrained_count(), threads0, threads1, inuse0, inuse1,
            static_cast<unsigned long long>(probe0), static_cast<unsigned long long>(probe1));
    return false;
  }
  // A subsequent real worker creation must still succeed cleanly.
  uint64_t req1[4] = {0x020, 0, 1, 0x00000400ull};
  if (threads::workq_kernreturn(ctx, req1).err != 0) return false;
  for (int i = 0; i < 2000 && g_stress_done.load(std::memory_order_acquire) < 1; ++i) usleep(1000);
  if (g_stress_done.load() != 1) {
    fprintf(stderr, "worker creation after simulated failures did not run\n");
    return false;
  }
  for (int i = 0; i < 200 && threads::active_constrained_count() != 0; ++i) usleep(1000);
  if (threads::active_constrained_count() != 0) {
    fprintf(stderr, "post-failure worker leaked active count: %d\n",
            threads::active_constrained_count());
    return false;
  }
  return true;
}

bool test_constrained_wake_burst_stress() {
  using namespace idroid;
  threads::g_max_active_constrained_override = 4;
  ThreadHost* th = thread_prepare();
  ucontext_t uc{};
  trap::Ctx ctx{&uc, th};
  g_stress_done.store(0);
  threads::g_reg = {0, reinterpret_cast<uint64_t>(stress_worker_upcall), 16384, 0, 16, 8};

  const int delays_us[4] = {0, 20, 80, 200};
  int expected = 0;
  for (int round = 0; round < 60; ++round) {
    uint64_t req[4] = {0x020, 0, 4, 0x00000400ull};
    if (threads::workq_kernreturn(ctx, req).err != 0) return false;
    expected += 4;
    for (int i = 0; i < 2000 && g_stress_done.load(std::memory_order_acquire) < expected; ++i)
      usleep(500);
    if (g_stress_done.load() != expected) {
      fprintf(stderr, "wake burst stress lost wakeup at round %d: done=%d/%d\n", round,
              g_stress_done.load(), expected);
      return false;
    }
    if (delays_us[round & 3] > 0) usleep(static_cast<useconds_t>(delays_us[round & 3]));
  }
  for (int i = 0; i < 200 && threads::active_constrained_count() != 0; ++i) usleep(1000);
  if (threads::active_constrained_count() != 0) {
    fprintf(stderr, "wake burst stress leaked active count: %d\n",
            threads::active_constrained_count());
    return false;
  }
  return true;
}

}  // namespace

int main() {
  using namespace idroid;
  if (pipe(events) != 0 || pipe(ctl_pipe) != 0) return 1;
  log_init();
  shm::init();
  ipc::init(1);
  proc::init_first(1);
  vm::reserve_all();
  commpage::install();
  if (!run_in_fork(test_worker_reminted_port)) return 1;
  if (!run_in_fork(test_workloop_servicer_rebind)) return 1;
  if (!run_in_fork(test_repeated_drop_bounded_ports)) return 1;
  if (!run_in_fork(test_kqueue_close_reclaims_slots_and_knotes)) return 1;
  if (!run_in_fork(test_constrained_cap_and_blocking)) return 1;
  if (!run_in_fork(test_blocking_writev_admission)) return 1;
  if (!run_in_fork(test_blocking_open_exlock_admission)) return 1;
  if (!run_in_fork(test_blocking_connectx_admission)) return 1;
  if (!run_in_fork(test_nonblocking_socket_preserves_cap)) return 1;
  if (!run_in_fork(test_failed_worker_create_cleanup)) return 1;
  if (!run_in_fork(test_constrained_wake_burst_stress)) return 1;
  threads::g_reg = {0, reinterpret_cast<uint64_t>(manager), 16384, 0, 16, 8};
  if (!delivered(1)) return 1;
  auto child = proc::fork();
  if (child.err) return 1;
  if (child.v1) _exit(delivered(2) ? 0 : 1);
  int status;
  if (wait(&status) < 0 || !WIFEXITED(status) || WEXITSTATUS(status)) return 1;
  puts("workqueue: parent and child both received their manager event");
  return 0;
}
