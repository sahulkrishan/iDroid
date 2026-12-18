// SPDX-License-Identifier: GPL-3.0-or-later

// Mach traps. P1: one process; port names are handed out but messages are not routed
// yet (P2 brings the shared port space and real IPC).
#include <sched.h>
#include <sys/mman.h>
#include <unistd.h>

#include <atomic>
#include <cstring>
#include <ctime>

#include "commpage.h"
#include "mig.h"
#include "iokit.h"
#include "ipc.h"
#include "proc.h"
#include "log.h"
#include "signals.h"
#include "threads.h"
#include "trap.h"
#include "vm.h"
#include "gen/trap_names.inc"

namespace idroid::trap {
namespace {

using namespace idroid::gen;

constexpr uint64_t KERN_SUCCESS = 0;
constexpr uint64_t KERN_INVALID_ARGUMENT = 4;
constexpr uint64_t KERN_FAILURE = 5;
constexpr uint64_t KERN_NOT_SUPPORTED = 46;

}  // namespace
}  // namespace idroid::trap
namespace idroid::mach {
// Thread ports and reply ports are allocated by the IPC layer.
uint32_t new_port_name() { return ipc::port_allocate(1); }
}  // namespace idroid::mach
namespace idroid::trap {
namespace {

template <typename T>
void put(uint64_t addr, T v) { memcpy(reinterpret_cast<void*>(addr), &v, sizeof v); }
template <typename T>
T get(uint64_t addr) { T v; memcpy(&v, reinterpret_cast<void*>(addr), sizeof v); return v; }

int host_prot(uint64_t p) { return static_cast<int>(p & 7); }

uint64_t vm_allocate(uint64_t addr_ptr, uint64_t size, uint64_t flags, uint64_t mask, int prot) {
  uint64_t addr = get<uint64_t>(addr_ptr);
  int kr = vm::map_anon(&addr, size, mask, static_cast<uint32_t>(flags), prot);
  if (kr == 0) put<uint64_t>(addr_ptr, addr);
  return static_cast<uint64_t>(kr);
}

uint64_t mach_msg2(Ctx& c, const uint64_t* a) {
  uint64_t options = a[1];
  ipc::MsgArgs m{};
  uint64_t aux_rcv = 0;
  if (options & 0x100000000ull) {
    // MACH64_MSG_VECTOR: a[0] -> mach_msg_vector_t[] {data, rcv_addr, send_size, rcv_size};
    // [0] is the message, [1] auxiliary data (none is ever produced here).
    uint32_t nsend = static_cast<uint32_t>(a[2] >> 32), nrcv = static_cast<uint32_t>(a[6]);
    uint32_t n = nsend > nrcv ? nsend : nrcv;
    uint64_t v0[3];
    memcpy(v0, reinterpret_cast<void*>(a[0]), 24);
    m.buf = v0[0];
    m.send_size = static_cast<uint32_t>(v0[2]);
    m.rcv_size = static_cast<uint32_t>(v0[2] >> 32);
    if (n > 1) {
      uint64_t v1[3];
      memcpy(v1, reinterpret_cast<void*>(a[0] + 24), 24);
      aux_rcv = v1[1] ? v1[1] : v1[0];
      if (static_cast<uint32_t>(v1[2] >> 32) < 8) aux_rcv = 0;
    }
    if (v0[1]) {
      // A separate receive address: send from data, receive there.
      m.options = options & ~2ull;
      m.bits = static_cast<uint32_t>(a[2]);
      m.remote = static_cast<uint32_t>(a[3]);
      m.local = static_cast<uint32_t>(a[3] >> 32);
      m.voucher = static_cast<uint32_t>(a[4]);
      m.id = static_cast<uint32_t>(a[4] >> 32);
      m.timeout_ms = a[7];
      if (options & 1) {
        uint64_t r = ipc::mach_msg(c, m);
        if (r) return r;
      }
      m.options = options & ~1ull;
      m.buf = v0[1];
      m.rcv_name = static_cast<uint32_t>(a[5] >> 32);
      if (aux_rcv) memset(reinterpret_cast<void*>(aux_rcv), 0, 8);
      return (options & 2) ? ipc::mach_msg(c, m) : 0;
    }
  } else {
    m.buf = a[0];
    m.send_size = static_cast<uint32_t>(a[2] >> 32);
    m.rcv_size = static_cast<uint32_t>(a[6]);
  }
  m.options = options;
  m.bits = static_cast<uint32_t>(a[2]);
  m.remote = static_cast<uint32_t>(a[3]);
  m.local = static_cast<uint32_t>(a[3] >> 32);
  m.voucher = static_cast<uint32_t>(a[4]);
  m.id = static_cast<uint32_t>(a[4] >> 32);
  m.rcv_name = static_cast<uint32_t>(a[5] >> 32);
  m.timeout_ms = a[7];
  if (aux_rcv) memset(reinterpret_cast<void*>(aux_rcv), 0, 8);  // no auxiliary data
  return ipc::mach_msg(c, m);
}

// For a port trap served only in the caller's own space: 0 when `task` stands for it, else
// what XNU answers for a task argument that is none (ipc::task_target_error:
// MACH_SEND_INVALID_DEST or KERN_INVALID_TASK) or KERN_INVALID_ARGUMENT (another task's,
// whose names would mean other ports here).
uint64_t own_space_only(uint64_t task) {
  int t = ipc::task_target(static_cast<uint32_t>(task));
  if (t < 0) return static_cast<uint64_t>(ipc::task_target_error(t));
  return t == ipc::current_task() ? 0 : 4;
}

}  // namespace

uint64_t mach(Ctx& c, int n, const uint64_t* a) {
  switch (n) {
    case M_task_self_trap: return ipc::kTaskName;
    case M_host_self_trap: return ipc::kHostName;
    case M_thread_self_trap: {
      ThreadHost* th = c.th;
      if (!th) return 0;
      // XNU's thread_self_trap copies out a new send right on every call; callers balance
      // it with mach_port_deallocate(mach_task_self(), port).
      if (!th->thread_port_key && th->thread_port)
        th->thread_port_key = ipc::kobject_key(th->thread_port, mig::Kobj::kThread);
      uint32_t cur = ipc::kobject_copyout_send(th->thread_port_key, mig::Kobj::kThread);
      if (!cur) {
        cur = ipc::kobject_port(mig::Kobj::kThread, 0);
        th->thread_port_key = ipc::kobject_key(cur, mig::Kobj::kThread);
      }
      if (th->thread_port != cur) __atomic_store_n(&th->thread_port, cur, __ATOMIC_RELEASE);
      return cur;
    }
    case M_mach_reply_port: return ipc::port_allocate(1);
    case M_thread_get_special_reply_port: {
      // XNU binds a new port each call (the old one stays the caller's to destroy):
      // libdispatch asks again after destroying it when a sync wait fails.
      uint32_t n = ipc::port_allocate(1);
      if (c.th) c.th->reply_port = n;
      return n;
    }
    case M__kernelrpc_mach_port_allocate_trap: {  // (task, right, name*)
      // In the space of the task named: Firefox's IPC broker makes a content process's
      // receive right through its task port (ipc_channel_posix.cc TransferMachPorts).
      uint32_t n = 0;
      if (int kr = ipc::port_allocate_task(static_cast<uint32_t>(a[0]), static_cast<uint32_t>(a[1]), &n))
        return static_cast<uint64_t>(kr);
      put<uint32_t>(a[2], n);
      return KERN_SUCCESS;
    }
    // The name-taking traps below act in the space of the task named (a name may be another
    // task's, as one mach_port_allocate in it returns), or, where only the caller's own space
    // is served, refuse another task's: its names are other ports here.
    case M__kernelrpc_mach_port_construct_trap: {  // (task, options*, context, name*)
      if (uint64_t kr = own_space_only(a[0])) return kr;
      int kr = 0;
      uint32_t n = ipc::port_construct(a[1], a[2], &kr);
      if (kr) return static_cast<uint64_t>(kr);
      put<uint32_t>(a[3], n);
      return KERN_SUCCESS;
    }
    case M__kernelrpc_mach_port_destruct_trap:   // (task, name, srdelta, guard)
      if (uint64_t kr = own_space_only(a[0])) return kr;
      return static_cast<uint64_t>(ipc::port_destruct(static_cast<uint32_t>(a[1]), static_cast<int32_t>(a[2]), a[3]));
    case M__kernelrpc_mach_port_deallocate_trap:  // (task, name)
      return static_cast<uint64_t>(ipc::port_deallocate_task(static_cast<uint32_t>(a[0]), static_cast<uint32_t>(a[1])));
    case M__kernelrpc_mach_port_mod_refs_trap:   // (task, name, right, delta)
      return static_cast<uint64_t>(ipc::port_mod_refs_task(static_cast<uint32_t>(a[0]), static_cast<uint32_t>(a[1]),
                                                           static_cast<uint32_t>(a[2]), static_cast<int32_t>(a[3])));
    case M__kernelrpc_mach_port_insert_right_trap:  // (task, name, poly, disposition)
      return static_cast<uint64_t>(ipc::port_insert_right_task(static_cast<uint32_t>(a[0]), static_cast<uint32_t>(a[1]),
                                                               static_cast<uint32_t>(a[2]), static_cast<uint32_t>(a[3])));
    case M__kernelrpc_mach_port_move_member_trap:
      if (uint64_t kr = own_space_only(a[0])) return kr;
      return static_cast<uint64_t>(ipc::port_move_member(static_cast<uint32_t>(a[1]), static_cast<uint32_t>(a[2])));
    case M__kernelrpc_mach_port_insert_member_trap:
      if (uint64_t kr = own_space_only(a[0])) return kr;
      return static_cast<uint64_t>(ipc::port_insert_member(static_cast<uint32_t>(a[1]), static_cast<uint32_t>(a[2])));
    case M__kernelrpc_mach_port_extract_member_trap:
      if (uint64_t kr = own_space_only(a[0])) return kr;
      return static_cast<uint64_t>(ipc::port_extract_member(static_cast<uint32_t>(a[1]), static_cast<uint32_t>(a[2])));
    case M__kernelrpc_mach_port_guard_trap:  // (task, name, guard, strict): the guard is the context
      if (uint64_t kr = own_space_only(a[0])) return kr;
      return static_cast<uint64_t>(ipc::port_set_context(static_cast<uint32_t>(a[1]), a[2]));
    case M__kernelrpc_mach_port_unguard_trap:  // (task, name, guard)
      if (uint64_t kr = own_space_only(a[0])) return kr;
      return static_cast<uint64_t>(ipc::port_set_context(static_cast<uint32_t>(a[1]), 0));
    case M__kernelrpc_mach_port_request_notification_trap: {
      // (task, name, msgid, sync, notify, notifyPoly, previous*)
      uint32_t prev = 0;
      uint64_t kr = static_cast<uint64_t>(ipc::port_request_notification_task(
          static_cast<uint32_t>(a[0]), static_cast<uint32_t>(a[1]), static_cast<int32_t>(a[2]),
          static_cast<uint32_t>(a[3]), static_cast<uint32_t>(a[4]), static_cast<uint32_t>(a[5]), &prev));
      if (a[6]) put<uint32_t>(a[6], prev);
      return kr;
    }
    case M__kernelrpc_mach_port_type_trap: {  // (task, name, type*)
      uint32_t t = 0;
      uint64_t kr = static_cast<uint64_t>(ipc::port_type_task(static_cast<uint32_t>(a[0]), static_cast<uint32_t>(a[1]), &t));
      if (!kr) put<uint32_t>(a[2], t);
      return kr;
    }
    case M__kernelrpc_mach_port_get_attributes_trap:  // (task, name, flavor, info, count*)
      if (uint64_t kr = own_space_only(a[0])) return kr;
      return static_cast<uint64_t>(ipc::port_get_attributes(static_cast<uint32_t>(a[1]), static_cast<int32_t>(a[2]), a[3], a[4]));
    case M_mk_timer_create_trap: return ipc::mk_timer_create();
    case M_mk_timer_destroy_trap: return static_cast<uint64_t>(ipc::mk_timer_destroy(static_cast<uint32_t>(a[0])));
    case M_mk_timer_arm_trap: return static_cast<uint64_t>(ipc::mk_timer_arm(static_cast<uint32_t>(a[0]), a[1]));
    case M_mk_timer_arm_leeway_trap:  // (name, flags, deadline, leeway)
      return static_cast<uint64_t>(ipc::mk_timer_arm(static_cast<uint32_t>(a[0]), a[2]));
    case M_mk_timer_cancel_trap: {
      uint64_t t = 0;
      uint64_t kr = static_cast<uint64_t>(ipc::mk_timer_cancel(static_cast<uint32_t>(a[0]), &t));
      if (a[1]) put<uint64_t>(a[1], t);
      return kr;
    }

    case M__kernelrpc_mach_vm_allocate_trap:
      return vm_allocate(a[1], a[2], a[3], 0, PROT_READ | PROT_WRITE);
    case M__kernelrpc_mach_vm_map_trap:
      // (target, address*, size, mask, flags, cur_protection)
      return vm_allocate(a[1], a[2], a[4], a[3], host_prot(a[5]));
    case M__kernelrpc_mach_vm_deallocate_trap:
      return static_cast<uint64_t>(vm::deallocate(a[1], a[2]));
    case M__kernelrpc_mach_vm_protect_trap:
      if (a[3]) return KERN_SUCCESS;  // set_maximum: no maximum protections kept
      return static_cast<uint64_t>(vm::protect(a[1], a[2], host_prot(a[4])));
    case M__kernelrpc_mach_vm_purgable_control_trap:
      if (a[3]) put<int32_t>(a[3], 0);
      return KERN_SUCCESS;
    case M_mach_vm_reclaim_update_kernel_accounting_trap: {
      // (target_task, uint64_t* bytes_reclaimed_out, uint64_t* timestamp_out)
      uint64_t data = 0;
      if (ipc::kobject_of(static_cast<uint32_t>(a[0]), &data) != mig::Kobj::kTask ||
          static_cast<int>(data) != ipc::current_task())
        return 16;  // KERN_INVALID_TASK
      uint64_t bytes = 0, ts = 0;
      int kr = vm::reclaim_update_accounting(&bytes, &ts);
      if (!kr && a[1] && !copy_out(a[1], &bytes, sizeof bytes)) return 1;  // KERN_INVALID_ADDRESS
      if (!kr && a[2] && !copy_out(a[2], &ts, sizeof ts)) return 1;        // KERN_INVALID_ADDRESS
      return static_cast<uint64_t>(kr);
    }

    case M_mach_msg2_trap: return mach_msg2(c, a);
    case M_mach_msg_trap: case M_mach_msg_overwrite_trap: {
      // mach_msg(msg, option, send_size, rcv_size, rcv_name, timeout, notify)
      ipc::MsgArgs m{};
      m.options = static_cast<uint32_t>(a[1]);
      m.bits = get<uint32_t>(a[0]);
      m.send_size = static_cast<uint32_t>(a[2]);
      m.remote = get<uint32_t>(a[0] + 8);
      m.local = get<uint32_t>(a[0] + 12);
      m.voucher = get<uint32_t>(a[0] + 16);
      m.id = get<uint32_t>(a[0] + 20);
      m.buf = a[0];
      m.rcv_size = static_cast<uint32_t>(a[3]);
      m.rcv_name = static_cast<uint32_t>(a[4]);
      m.timeout_ms = static_cast<uint32_t>(a[5]);
      return ipc::mach_msg(c, m);
    }

    case M_mach_timebase_info_trap: {
      uint32_t tb[2] = {commpage::kTimebaseNumer, commpage::kTimebaseDenom};
      memcpy(reinterpret_cast<void*>(a[0]), tb, 8);
      return KERN_SUCCESS;
    }
    case M_mach_wait_until_trap: {
      const uint64_t now = commpage::absolute_time();
      if (a[0] > now) {
        uint64_t ns = commpage::ticks_to_ns_saturating(a[0] - now);
        struct timespec ts = {static_cast<time_t>(ns / 1000000000), static_cast<long>(ns % 1000000000)};
        threads::BlockingGuard bg;
        nanosleep(&ts, nullptr);
      }
      return KERN_SUCCESS;
    }
    case M_semaphore_signal_trap: return ipc::semaphore_signal(static_cast<uint32_t>(a[0]), false);
    case M_semaphore_signal_all_trap: return ipc::semaphore_signal(static_cast<uint32_t>(a[0]), true);
    case M_semaphore_wait_trap: return ipc::semaphore_wait(static_cast<uint32_t>(a[0]), -1);
    case M_semaphore_wait_signal_trap:
      return ipc::semaphore_wait(static_cast<uint32_t>(a[0]), -1, static_cast<uint32_t>(a[1]));
    case M_semaphore_timedwait_trap:
    case M_semaphore_timedwait_signal_trap: {
      const bool signal = n == M_semaphore_timedwait_signal_trap;
      const uint32_t sec = static_cast<uint32_t>(a[signal ? 2 : 1]);
      const uint32_t ns = static_cast<uint32_t>(a[signal ? 3 : 2]);
      if (ns >= 1000000000) return 18;  // KERN_INVALID_VALUE, before either port lookup
      const int64_t timeout = static_cast<int64_t>(sec) * 1000000000 + ns;
      if (signal) return ipc::semaphore_wait(static_cast<uint32_t>(a[0]), timeout, static_cast<uint32_t>(a[1]));
      return ipc::semaphore_wait(static_cast<uint32_t>(a[0]), timeout);
    }
    case M_swtch_pri: case M_swtch: case M_thread_switch:
      sched_yield();
      return KERN_SUCCESS;
    case M_pid_for_task: {
      // (task, int* pid)
      uint64_t t = 0;
      if (static_cast<uint32_t>(a[0]) == ipc::kTaskName) {
        put<int32_t>(a[1], proc::self_pid());
        return KERN_SUCCESS;
      }
      mig::Kobj k = ipc::kobject_of(static_cast<uint32_t>(a[0]), &t);
      int32_t pid = -1;
      if (k == mig::Kobj::kTask || k == mig::Kobj::kTaskName) {
        pid = ipc::pid_of_task(static_cast<int>(t));
      } else if (k == mig::Kobj::kTaskInfo) {
        int32_t want_pid = static_cast<int32_t>(t >> 32);
        int want_task = static_cast<int>(static_cast<uint32_t>(t));
        if (want_pid > 0 && proc::task_of_pid(want_pid) == want_task &&
            ipc::pid_of_task(want_task) == want_pid)
          pid = want_pid;
      } else {
        return KERN_FAILURE;
      }
      if (pid < 0) return KERN_FAILURE;
      put<int32_t>(a[1], pid);
      return KERN_SUCCESS;
    }
    case M_task_for_pid: {
      // (target_tport, pid, mach_port_name_t* t): launchd watches its jobs through these
      int32_t pid = static_cast<int32_t>(a[1]);
      int t = proc::task_of_pid(pid);
      uint32_t name = t >= 0 ? ipc::task_port_name(t, pid) : 0;
      put<uint32_t>(a[2], name);
      return name ? KERN_SUCCESS : KERN_FAILURE;
    }
    case M_task_name_for_pid: {
      // Returns a restricted task_name port (disallows TASK_DYLD_INFO and control ops).
      int32_t pid = static_cast<int32_t>(a[1]);
      int t = proc::task_of_pid(pid);
      uint32_t name = t >= 0 ? ipc::task_name_port_name(t, pid) : 0;
      put<uint32_t>(a[2], name);
      return name ? KERN_SUCCESS : KERN_FAILURE;
    }
    case M_mach_generate_activity_id: {
      static std::atomic<uint64_t> next{1};
      put<uint64_t>(a[2], next.fetch_add(a[1] ? a[1] : 1));
      return KERN_SUCCESS;
    }
    case M_host_create_mach_voucher_trap: {
      // host_create_mach_voucher(host, recipes, size, voucher*). Of a voucher's attributes
      // this kernel keeps one, the bank attribute's persona: how a thread acts as another
      // persona (libdispatch asks the adopted voucher for it). A voucher without a bank
      // attribute is the null voucher, which every client takes for "nothing to carry".
      // Vouchers do not travel in messages here (msgh_voucher_port is not carried).
      // Recipes: {u32 key, command, previous_voucher, content_size; content}.
      constexpr uint32_t kKeyAll = ~0u, kKeyBank = 3, kCopy = 1, kRemove = 2, kSendPreprocess = 5, kRedeem = 10,
                         kBankCreate = 610, kModifyPersona = 611;
      uint32_t persona = 0;
      bool have = false;
      if (a[2] > 5120) return KERN_INVALID_ARGUMENT;
      for (uint64_t off = 0; off + 16 <= a[2];) {
        uint32_t r[4];
        memcpy(r, reinterpret_cast<void*>(a[1] + off), 16);
        if (r[3] > a[2] - off - 16) return KERN_INVALID_ARGUMENT;
        bool bank = r[0] == kKeyBank;
        if ((r[0] == kKeyAll && r[1] == kCopy) || (bank && (r[1] == kCopy || r[1] == kRedeem))) {
          uint64_t data = 0;
          if (r[2] && ipc::kobject_of(r[2], &data) == mig::Kobj::kVoucher) {
            persona = static_cast<uint32_t>(data);
            have = true;
          } else if (bank && r[1] == kRedeem) {
            return 0x14;  // KERN_INVALID_CAPABILITY: nothing to redeem
          }
        } else if (bank && r[1] == kBankCreate) {
          // The calling task's own bank attribute: its persona (mach_voucher_persona_self;
          // libdispatch's task voucher).
          persona = proc::persona_of_pid(proc::self_pid());
          have = true;
        } else if (bank && r[1] == kSendPreprocess) {
          // (made ready to travel in a message: the same attribute)
        } else if (bank && r[1] == kModifyPersona && r[3] >= 4) {
          // struct persona_modify_info { persona_id; unique_pid }. (XNU asks for the
          // persona-management entitlement; entitlements are not enforced here.)
          memcpy(&persona, reinterpret_cast<void*>(a[1] + off + 16), 4);
          have = true;
        } else if ((bank || r[0] == kKeyAll) && r[1] == kRemove) {
          have = false;
        } else if (bank) {
          ILOG(kMissing, "voucher recipe: bank command %u (previous %#x, %u bytes) not understood", r[1], r[2], r[3]);
        }
        off += 16 + r[3];
      }
      put<uint32_t>(a[3], have ? ipc::kobject_port(mig::Kobj::kVoucher, persona) : 0);
      return KERN_SUCCESS;
    }
    case M_task_dyld_process_info_notify_get_trap:
      if (a[1]) put<uint32_t>(a[1], 0);
      return KERN_SUCCESS;
    case M_macx_triggers: return KERN_SUCCESS;
    case M_iokit_user_client_trap: return iokit::user_client_trap(a);
    default:
      ILOG(kMissing, "mach %s (%d)", mach_name(n), n);
      return KERN_NOT_SUPPORTED;
  }
}

}  // namespace idroid::trap
