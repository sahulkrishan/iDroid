// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of Mach thread_info (MIG_thread_info = 3612, kernel/mig.cpp + kernel/signals.cpp):
// verifies THREAD_BASIC_INFO (3), THREAD_IDENTIFIER_INFO (4), and THREAD_EXTENDED_INFO (5)
// on both the calling thread (RUSAGE_THREAD fast path) and a peer thread (/proc/self/task/<tid>),
// plus short-buffer, unknown-flavor, retired-thread, and invalid-kobject error handling.
//   scripts/test-host.sh
#include <pthread.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/uio.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../../kernel/ipc.h"
#include "../../kernel/iokit.h"
#include "../../kernel/memobj.h"
#include "../../kernel/mig.h"
#include "../../kernel/proc.h"
#include "../../kernel/signals.h"
#include "../../kernel/threads.h"
#include "../../kernel/vm.h"

namespace idroid {

uint32_t g_log_mask = 0;
char g_exe_path[1024] = "threadinfotest";

void logf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
}

[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
  abort();
}

// Stubs for unused subsystems referenced by other switch arms in mig.cpp / signals.cpp.
namespace vm {
int map_anon(uint64_t*, uint64_t, uint64_t, uint32_t, int) { return 1; }
int protect(uint64_t, uint64_t, int) { return 0; }
int deallocate(uint64_t, uint64_t) { return 0; }
bool write_held(uint64_t) { return false; }
uint64_t mapped_bytes() { return 0; }
int reclaim_allocate(uint32_t, uint32_t, uint64_t*, uint64_t*) { return 4; }
int reclaim_flush(uint32_t, uint64_t*, uint64_t*) { return 4; }
int reclaim_resize(uint32_t, uint64_t*, uint64_t*) { return 4; }
int reclaim_query(uint64_t*, uint64_t*) { return 4; }
}  // namespace vm

namespace ipc {
int current_task() { return 0; }
int32_t pid_of_task(int) { return getpid(); }
uint32_t task_port_name(int, int32_t) { return 0; }
int host_special_get(int, uint32_t*) { return 4; }
int host_special_set(int, uint32_t) { return 0; }
int special_port_get(int, int, uint32_t*) { return 4; }
int special_port_set(int, int, uint32_t) { return 0; }
uint32_t semaphore_create(int32_t) { return 0; }
uint64_t semaphore_destroy(uint32_t) { return 0; }
void eventlink_create(uint32_t[2]) {}
uint64_t eventlink_destroy(uint32_t) { return 0; }
uint64_t eventlink_associate(uint32_t, uint8_t) { return 0; }
int registered_get(int, int, uint32_t*) { return 4; }
int registered_set(int, int, uint32_t) { return 0; }
int port_deallocate(uint32_t) { return 0; }
static int port_destroy_calls = 0;
static int port_destroy_task = -1;
static uint32_t port_destroy_name = 0;
static int32_t port_destroy_pid = -1;
static int port_destroy_rc = 0;
int port_destroy(int task, uint32_t name, int32_t expected_pid) {
  ++port_destroy_calls;
  port_destroy_task = task;
  port_destroy_name = name;
  port_destroy_pid = expected_pid;
  return port_destroy_rc;
}
int port_get_refs(int, uint32_t, uint32_t, uint32_t*) { return 4; }
int port_get_context(uint32_t, uint64_t*) { return 4; }
int port_set_context(uint32_t, uint64_t) { return 0; }
static int extract_calls = 0;
static int extract_task = -1;
static int32_t extract_pid = -1;
static uint32_t extract_name = 0, extract_disp = 0;
static int extract_rc = 0;
int port_extract_right(int task, int32_t expected_pid, uint32_t name, uint32_t disposition,
                       uint32_t* out_name, uint32_t* out_disposition) {
  ++extract_calls;
  extract_task = task;
  extract_pid = expected_pid;
  extract_name = name;
  extract_disp = disposition;
  if (extract_rc) return extract_rc;
  if (task == 0) {  // current_task(): checked only, the reply takes the right as it stands
    *out_name = name;
    *out_disposition = disposition;
    return 0;
  }
  *out_name = 0x7703;
  *out_disposition = 16;  // MOVE_RECEIVE
  return 0;
}
mig::Kobj kobject_of(uint32_t, uint64_t*) { return mig::Kobj::kNone; }
uint32_t kobject_port(mig::Kobj, uint64_t) { return 0; }
void kobject_destroy(uint32_t) {}
void kobject_destroy_key(uint64_t) {}
static uint32_t owned_thread;
static uint32_t owned_self;
// A thread's port as copyout_send hands it out again after the thread dropped its own right:
// another name for the same port, which has the same key.
static uint32_t remap_from, remap_to;
uint64_t kobject_key(uint32_t name, mig::Kobj kind) {
  if (!name || kind != mig::Kobj::kThread) return 0;
  if (remap_to && name == remap_to) return (1ull << 32) | remap_from;
  return name == owned_thread || name == owned_self ? (1ull << 32) | name : 0;
}
uint32_t kobject_copyout_send(uint64_t key, mig::Kobj kind) {
  if (!key || kind != mig::Kobj::kThread) return 0;
  uint32_t name = static_cast<uint32_t>(key);
  return remap_to && name == remap_from ? remap_to : name;
}
void processor_set_counts(uint32_t& tasks, uint32_t& threads) { tasks = 1; threads = 1; }
bool port_space_basic_info(int, uint32_t& table_size, uint32_t& inuse) { table_size = 0; inuse = 0; return false; }
void set_reclaim_buffer(uint64_t, uint64_t) {}
bool get_reclaim_buffer(int, uint64_t*, uint64_t*) { return false; }
}  // namespace ipc

namespace threads {
int spawn_state(const GuestState&, uint32_t) { return EAGAIN; }
}  // namespace threads

namespace proc {
int32_t self_pid() { return getpid(); }
void stay_if_ending() {}
int32_t asid_of_pid(int32_t) { return 100000; }
bool cred_of_pid(int32_t, Cred*) { return false; }
bool dyld_info_of_pid(int32_t, uint64_t*, uint64_t*) { return false; }
Cred& cred() { static Cred c{}; return c; }
int32_t host_pid_of(int32_t p) { return p == getpid() ? getpid() : -1; }
int task_of_pid(int32_t) { return -1; }
static MemoryPressure pressure{80, false};
static int host_reads;
static constexpr uint64_t kFreeBytes = 4096;
MemoryPressure memory_pressure() { return pressure; }
bool host_mem_available_bytes(uint64_t* out) {
  ++host_reads;
  *out = kFreeBytes;
  return true;
}
int task_suspend_resume(int, bool) { return 0; }
bool task_role_of_pid(int32_t, int32_t*) { return false; }
bool set_task_role_of_pid(int32_t, int32_t) { return false; }
bool crash_report(int, int, uint64_t, uint64_t, uint64_t, uint64_t) { return false; }
int darwin_signal_to_linux(int s) { return s; }
void note_exit(int) {}
}  // namespace proc

namespace memobj {
int make_entry(uint64_t*, uint64_t, uint32_t, uint32_t, uint32_t*) { return 4; }
int map_entry(uint64_t, uint64_t*, uint64_t, uint64_t, uint32_t, uint64_t, bool, int) { return 4; }
int map_entry_remote(int, uint64_t, uint64_t*, uint64_t, uint64_t, uint32_t, uint64_t, bool, int) { return 4; }
int remap_remote(int, uint64_t*, uint64_t, uint64_t, uint32_t, uint64_t, bool, int*, int*) { return 4; }
int remap(uint64_t*, uint64_t, uint64_t, uint32_t, uint64_t, bool, int*, int*) { return 4; }
int vm_copy(uint64_t, uint64_t, uint64_t) { return 4; }
Ledger ledger_of(uint64_t) { return Ledger::kNone; }
int logical_prot(uint64_t, int p) { return p; }
bool cow_fault(uint64_t) { return false; }
bool prepare_write(uint64_t, uint64_t) { return false; }
bool region(uint64_t, Region*) { return false; }
bool region_from_maps_fd(int, uint64_t, Region*) { return false; }
}  // namespace memobj

namespace identity {
bool ios() { return true; }
bool mac() { return false; }
}  // namespace identity

namespace iokit {
bool serve(mig::Kobj, const mig::Request&, mig::ReplySpec&) { return false; }
}  // namespace iokit

namespace kevent {
void dump_state() {}
}  // namespace kevent

namespace trap {
void dispatch(Ctx&, int) {}
void task_counters(int, uint8_t (&)[96], bool) {}
bool copy_out(uint64_t dst, const void* src, size_t n) {
  if (!vm::range_in_guest(dst, n)) return false;
  iovec local{const_cast<void*>(src), n}, remote{reinterpret_cast<void*>(dst), n};
  return process_vm_writev(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(n);
}
int translate_signal(int s) { return s; }
bool deliver_signal(int, const siginfo_t*, ucontext_t*) { return false; }
AuditIdentity audit_identity_of_pid(int32_t pid) { return {proc::asid_of_pid(pid), -1}; }
bool entitlement(const char*, const char*, char*, size_t) { return false; }
}  // namespace trap

namespace loader {
struct CrashInfo { uint64_t addr; const char* name; };
int crash_infos(CrashInfo*, int) { return 0; }
bool image_at(uint64_t, char*, size_t, uint64_t*) { return false; }
}  // namespace loader

namespace isa {
bool emulate(ucontext_t*, uint32_t) { return false; }
}  // namespace isa

namespace isa_compat {
void note_copy(uint64_t, uint64_t, uint64_t) {}
}  // namespace isa_compat

namespace commpage {
uint64_t absolute_time() { return 0; }
}  // namespace commpage

}  // namespace idroid

using namespace idroid;

static int failures = 0;

static void check(bool ok, const char* what) {
  if (!ok) {
    printf("FAIL %s\n", what);
    ++failures;
  } else {
    printf("ok   %s\n", what);
  }
}

static constexpr uint32_t kMigThreadInfo = 3612;
static constexpr int32_t kKernSuccess = 0;
static constexpr int32_t kKernInvalidArgument = 4;
static constexpr int32_t kKernFailure = 5;

struct ReplyView {
  uint32_t id = 0;
  int32_t ret = -1;
  uint32_t count = 0;
  uint32_t words[128] = {};
};

static bool call_thread_info(uint32_t port, mig::Kobj kind, int32_t flavor, uint32_t count,
                             uint32_t payload_bytes, ReplyView* out, uint32_t id = kMigThreadInfo) {
  uint8_t body[16] = {};
  static const uint8_t kNdr[8] = {0, 0, 0, 0, 1, 0, 0, 0};
  memcpy(body, kNdr, 8);
  memcpy(body + 8, &flavor, 4);
  memcpy(body + 12, &count, 4);

  mig::Request rq{};
  rq.size = 24 + 8 + payload_bytes;
  rq.remote = port;
  rq.local = 0x2003;
  rq.id = id;
  rq.body = body;
  if (!mig::parse(rq)) return false;

  trap::Ctx ctx{};
  uint8_t reply[1024] = {};
  uint32_t rsize = 0;
  uint64_t notifier = 0;
  mig::serve(ctx, kind, rq, reply, sizeof reply, &rsize, &notifier);
  if (rsize < 36) return false;
  memcpy(&out->id, reply + 20, 4);
  memcpy(&out->ret, reply + 32, 4);
  if (out->ret == kKernSuccess) {
    if (rsize < 40) return false;
    memcpy(&out->count, reply + 36, 4);
    if (out->count > 128 || rsize < 40 + 4 * out->count) return false;
    memcpy(out->words, reply + 40, 4 * out->count);
  }
  return true;
}

struct PeerState {
  static constexpr uint32_t kPort = 0x5103;
  static constexpr uint64_t kTsd = 0x16f056780ull;
  std::atomic<bool> ready{false};
  std::atomic<bool> stop{false};
  std::atomic<ThreadHost*> th{nullptr};
  std::atomic<int32_t> tid{0};
};

static void* peer_main(void* arg) {
  auto* p = static_cast<PeerState*>(arg);
  prctl(PR_SET_NAME, "peer ) worker", 0, 0, 0);
  ThreadHost* th = thread_prepare();
  th->tsd = PeerState::kTsd;
  __atomic_store_n(&th->thread_port, PeerState::kPort, __ATOMIC_RELEASE);
  p->tid.store(th->host_tid, std::memory_order_release);
  p->th.store(th, std::memory_order_release);
  p->ready.store(true, std::memory_order_release);
  while (!p->stop.load(std::memory_order_acquire)) usleep(1000);
  thread_retire();
  return nullptr;
}

// Both os_proc_available_memory and TASK_VM_INFO use the same RSS budget.
// A missing MemAvailable must not publish zero or skip the host cap.
static void check_budget(long available, int expected_level, bool capped) {
  proc::pressure = proc::pressure.sample(10000, available);
  check(proc::memorystatus_level() == expected_level, "guest pressure reading");
  proc::host_reads = 0;
  const uint64_t self = mig::self_limit_bytes_remaining();
  check(capped ? self == proc::kFreeBytes : self > proc::kFreeBytes, "self memory budget");
  check(proc::host_reads == (capped ? 1 : 0), "self fallback count");

  ReplyView reply{};
  proc::host_reads = 0;
  constexpr uint32_t kTaskPort = 0x4003, kTaskInfo = 3405;
  check(call_thread_info(kTaskPort, mig::Kobj::kTask, 22, 93, 8, &reply, kTaskInfo) &&
            reply.id == kTaskInfo + 100 && reply.ret == kKernSuccess && reply.count == 93,
        "TASK_VM_INFO reply");
  uint64_t remaining = 0;
  memcpy(&remaining, reply.words + 336 / 4, sizeof remaining);
  check(capped ? remaining == proc::kFreeBytes : remaining > proc::kFreeBytes, "task memory budget");
  check(proc::host_reads == (capped ? 1 : 0), "task fallback count");
}

int main() {
  constexpr uint32_t kSelfPort = 0x5003;
  constexpr uint64_t kSelfTsd = 0x16f012340ull;
  prctl(PR_SET_NAME, "twoyi-test", 0, 0, 0);
  ThreadHost* self = thread_prepare();
  self->tsd = kSelfTsd;
  __atomic_store_n(&self->thread_port, kSelfPort, __ATOMIC_RELEASE);

  check_budget(6000, 60, false);
  check_budget(-1, 60, true);  // MemTotal only
  check_budget(-1, 60, true);
  check_budget(2500, 25, false);
  check_budget(2499, 24, true);
  check_budget(7000, 70, false);

  // 1. Self THREAD_BASIC_INFO (flavor 3, count 10), including larger input count.
  ReplyView r1{};
  check(call_thread_info(kSelfPort, mig::Kobj::kThread, 3, 10, 8, &r1), "self basic reply parsed");
  check(r1.id == kMigThreadInfo + 100, "self basic reply id");
  check(r1.ret == kKernSuccess && r1.count == 10, "self basic KERN_SUCCESS count 10");
  int32_t b1[10];
  memcpy(b1, r1.words, sizeof b1);
  check(b1[0] >= 0 && b1[1] >= 0 && b1[1] < 1000000, "self basic user_time range");
  check(b1[2] >= 0 && b1[3] >= 0 && b1[3] < 1000000, "self basic system_time range");
  check(b1[5] == 1 && b1[6] == 1 && b1[8] == 0, "self basic policy=TIMESHARE state=RUNNING susp=0");

  // Burn some user CPU and verify CPU sample stays valid and monotonic.
  volatile uint64_t sink = 0;
  for (uint64_t i = 0; i < 2000000; ++i) sink = sink + i;
  (void)sink;

  ReplyView r2{};
  check(call_thread_info(kSelfPort, mig::Kobj::kThread, 3, 32, 8, &r2), "self basic oversized count parsed");
  check(r2.ret == kKernSuccess && r2.count == 10, "self basic oversized count clamped to 10");
  int32_t b2[10];
  memcpy(b2, r2.words, sizeof b2);
  uint64_t t1 = static_cast<uint64_t>(b1[0]) * 1000000ull + static_cast<uint64_t>(b1[1]) +
                static_cast<uint64_t>(b1[2]) * 1000000ull + static_cast<uint64_t>(b1[3]);
  uint64_t t2 = static_cast<uint64_t>(b2[0]) * 1000000ull + static_cast<uint64_t>(b2[1]) +
                static_cast<uint64_t>(b2[2]) * 1000000ull + static_cast<uint64_t>(b2[3]);
  check(t2 >= t1, "self basic CPU time monotonic");

  // 2. Self THREAD_IDENTIFIER_INFO (flavor 4, count 6; oversized count preserved like XNU).
  ReplyView rid{};
  check(call_thread_info(kSelfPort, mig::Kobj::kThread, 4, 6, 8, &rid), "self identifier parsed");
  check(rid.ret == kKernSuccess && rid.count == 6, "self identifier KERN_SUCCESS count 6");
  uint64_t ids[3];
  memcpy(ids, rid.words, sizeof ids);
  check(ids[0] == static_cast<uint64_t>(gettid()), "self identifier thread_id == host tid");
  check(ids[1] == kSelfTsd && ids[2] == 0, "self identifier thread_handle == tsd");

  ReplyView rid_big{};
  check(call_thread_info(kSelfPort, mig::Kobj::kThread, 4, 32, 8, &rid_big),
        "self identifier oversized parsed");
  check(rid_big.ret == kKernSuccess && rid_big.count == 32,
        "self identifier oversized count preserved (matches XNU)");

  // 3. Self THREAD_EXTENDED_INFO (flavor 5, count 28).
  ReplyView rext{};
  check(call_thread_info(kSelfPort, mig::Kobj::kThread, 5, 28, 8, &rext), "self extended parsed");
  check(rext.ret == kKernSuccess && rext.count == 28, "self extended KERN_SUCCESS count 28");
  const uint8_t* eb = reinterpret_cast<const uint8_t*>(rext.words);
  uint64_t ext_ns[2];
  memcpy(ext_ns, eb, sizeof ext_ns);
  check(ext_ns[0] + ext_ns[1] >= t2 * 1000ull, "self extended CPU time in nanoseconds >= basic");
  int32_t ext_meta[8];
  memcpy(ext_meta, eb + 16, sizeof ext_meta);
  check(ext_meta[1] == 1 && ext_meta[2] == 1 && ext_meta[5] == 31 && ext_meta[7] == 63,
        "self extended policy/state/pri");
  check(strcmp(reinterpret_cast<const char*>(eb + 48), "twoyi-test") == 0, "self extended name");

  // 4. Peer thread (/proc/self/task/<tid>/stat + comm + suspended state + retired).
  PeerState peer{};
  pthread_t pt{};
  int prc = create_host_thread(&pt, nullptr, peer_main, &peer);
  check(prc == 0, "peer thread created");
  if (prc != 0) fatal("create_host_thread failed: %d", prc);
  while (!peer.ready.load(std::memory_order_acquire)) usleep(500);

  ReplyView pb{};
  check(call_thread_info(PeerState::kPort, mig::Kobj::kThread, 3, 10, 8, &pb), "peer basic parsed");
  check(pb.ret == kKernSuccess && pb.count == 10, "peer basic KERN_SUCCESS count 10");
  int32_t pbi[10];
  memcpy(pbi, pb.words, sizeof pbi);
  check(pbi[0] >= 0 && pbi[1] >= 0 && pbi[1] < 1000000 && pbi[2] >= 0 && pbi[3] >= 0 && pbi[3] < 1000000,
        "peer basic CPU time range");
  check(pbi[5] == 1 && (pbi[6] == 1 || pbi[6] == 3) && pbi[8] == 0, "peer basic running/waiting");

  ReplyView sched{};
  check(call_thread_info(PeerState::kPort, mig::Kobj::kThread, 10, 5, 8, &sched) &&
        sched.ret == kKernInvalidArgument, "timeshare requires a live local send right");
  ipc::owned_thread = PeerState::kPort;
  check(call_thread_info(PeerState::kPort, mig::Kobj::kThread, 10, 32, 8, &sched) &&
        sched.ret == kKernSuccess && sched.count == 5 && sched.words[0] == 63 && sched.words[1] == 31 &&
        sched.words[2] == 31 && !sched.words[3] && sched.words[4] == ~0u, "peer timeshare defaults");
  check(call_thread_info(PeerState::kPort, mig::Kobj::kThread, 10, 4, 8, &sched) &&
        sched.ret == kKernInvalidArgument, "timeshare short count rejected");

  ReplyView pidr{};
  check(call_thread_info(PeerState::kPort, mig::Kobj::kThread, 4, 6, 8, &pidr), "peer identifier parsed");
  check(pidr.ret == kKernSuccess && pidr.count == 6, "peer identifier KERN_SUCCESS count 6");
  uint64_t pids[3];
  memcpy(pids, pidr.words, sizeof pids);
  check(pids[0] == static_cast<uint64_t>(peer.tid.load()) && pids[1] == PeerState::kTsd,
        "peer identifier matches tid/tsd");

  ReplyView pext{};
  check(call_thread_info(PeerState::kPort, mig::Kobj::kThread, 5, 28, 8, &pext), "peer extended parsed");
  check(pext.ret == kKernSuccess && pext.count == 28, "peer extended KERN_SUCCESS count 28");
  uint64_t pext_ns[2];
  memcpy(pext_ns, pext.words, sizeof pext_ns);
  uint64_t pt1 = static_cast<uint64_t>(pbi[0]) * 1000000ull + static_cast<uint64_t>(pbi[1]) +
                 static_cast<uint64_t>(pbi[2]) * 1000000ull + static_cast<uint64_t>(pbi[3]);
  check(pext_ns[0] + pext_ns[1] >= pt1 * 1000ull, "peer extended CPU time in nanoseconds >= basic");
  check(strcmp(reinterpret_cast<const char*>(pext.words) + 48, "peer ) worker") == 0, "peer extended name");

  // Unrecoverable procfs sampling failure (EMFILE) on a live peer must return KERN_FAILURE,
  // not fabricated zero CPU times / running state.
  struct rlimit orig_nofile{};
  if (getrlimit(RLIMIT_NOFILE, &orig_nofile) == 0) {
    struct rlimit zero_nofile = orig_nofile;
    zero_nofile.rlim_cur = 0;
    if (setrlimit(RLIMIT_NOFILE, &zero_nofile) == 0) {
      ReplyView pfail{};
      bool parsed = call_thread_info(PeerState::kPort, mig::Kobj::kThread, 3, 10, 8, &pfail);
      (void)setrlimit(RLIMIT_NOFILE, &orig_nofile);
      check(parsed && pfail.ret == kKernFailure, "live peer stat EMFILE returns KERN_FAILURE");
    }
  }

  // Suspended thread reports TH_STATE_STOPPED (2) and suspend_count == 1.
  ThreadHost* pth = peer.th.load(std::memory_order_acquire);
  __atomic_store_n(&pth->suspend_count, 1, __ATOMIC_SEQ_CST);
  ReplyView psusp{};
  check(call_thread_info(PeerState::kPort, mig::Kobj::kThread, 3, 10, 8, &psusp), "peer suspended parsed");
  int32_t psbi[10];
  memcpy(psbi, psusp.words, sizeof psbi);
  check(psusp.ret == kKernSuccess && psbi[6] == 2 && psbi[8] == 1, "peer suspended state=STOPPED susp=1");
  __atomic_store_n(&pth->suspend_count, 0, __ATOMIC_SEQ_CST);

  // 4a. task_threads (MIG 3402): an OOL array of send rights, one per live thread of this task.
  {
    ipc::owned_self = kSelfPort;
    auto task_threads = [&](mig::Kobj kind, uint64_t task, uint32_t* count, uint32_t out[8], uint8_t* dtype,
                            uint8_t* ddisp, uint32_t* ret) {
      uint8_t body[8] = {0, 0, 0, 0, 1, 0, 0, 0};
      mig::Request rq{};
      rq.size = 24 + 8;
      rq.remote = 0x2003;
      rq.local = 0x2003;
      rq.id = 3402;
      rq.body = body;
      if (!mig::parse(rq)) return false;
      rq.kobj_data = task;
      trap::Ctx ctx{};
      uint8_t reply[256] = {};
      uint32_t rsize = 0;
      uint64_t notifier = 0;
      mig::serve(ctx, kind, rq, reply, sizeof reply, &rsize, &notifier);
      uint32_t bits;
      memcpy(&bits, reply, 4);
      if (!(bits & 0x80000000u)) {
        if (rsize < 36) return false;
        memcpy(ret, reply + 32, 4);
        *count = 0;
        return true;
      }
      uint32_t ndesc, dcount, cnt2;
      uint64_t addr;
      memcpy(&ndesc, reply + 24, 4);
      memcpy(&addr, reply + 28, 8);
      *ddisp = reply[38];
      *dtype = reply[39];
      memcpy(&dcount, reply + 40, 4);
      if (rsize < 56) return false;
      memcpy(&cnt2, reply + 52, 4);
      *ret = (ndesc == 1 && dcount == cnt2) ? 0 : 0xffffffffu;
      *count = dcount;
      for (uint32_t i = 0; i < dcount && i < 8; ++i) out[i] = reinterpret_cast<const uint32_t*>(addr)[i];
      return true;
    };
    auto has = [](const uint32_t* a, uint32_t n, uint32_t v) {
      for (uint32_t i = 0; i < n; ++i)
        if (a[i] == v) return true;
      return false;
    };
    uint32_t names[8] = {}, cnt = 0, ret = 99;
    uint8_t dtype = 0, ddisp = 0;
    check(task_threads(mig::Kobj::kTask, 0, &cnt, names, &dtype, &ddisp, &ret) && ret == 0,
          "task_threads complex reply parsed");
    check(dtype == 2 && ddisp == 17, "task_threads descriptor is OOL ports, MOVE_SEND");
    check(cnt == 2 && has(names, cnt, kSelfPort) && has(names, cnt, PeerState::kPort),
          "task_threads lists exactly the self and peer thread ports");
    printf("     task_threads count %u names %#x %#x\n", cnt, names[0], names[1]);
    uint32_t c2 = 7, r2v = 0;
    check(task_threads(mig::Kobj::kTask, 1, &c2, names, &dtype, &ddisp, &r2v) && r2v == kKernInvalidArgument,
          "task_threads of another task is KERN_INVALID_ARGUMENT");
    check(task_threads(mig::Kobj::kThread, 0, &c2, names, &dtype, &ddisp, &r2v) && r2v == kKernInvalidArgument,
          "task_threads on a non-task port is KERN_INVALID_ARGUMENT");

    // live_threads keeps a key a thread already has and only derives one for a thread without.
    {
      const uint64_t kKept = (1ull << 32) | 0x7777, kDerived = (1ull << 32) | PeerState::kPort;
      uint64_t self_saved = __atomic_load_n(&self->thread_port_key, __ATOMIC_ACQUIRE);
      __atomic_store_n(&self->thread_port_key, kKept, __ATOMIC_RELEASE);
      __atomic_store_n(&pth->thread_port_key, 0, __ATOMIC_RELEASE);
      LiveThread lt[8];
      uint32_t ln = live_threads(lt, 8);
      uint64_t self_key = 0, peer_key = 0;
      for (uint32_t i = 0; i < ln; ++i) {
        if (lt[i].port == kSelfPort) self_key = lt[i].key;
        if (lt[i].port == PeerState::kPort) peer_key = lt[i].key;
      }
      check(self_key == kKept && __atomic_load_n(&self->thread_port_key, __ATOMIC_ACQUIRE) == kKept,
            "live_threads keeps a thread's existing port key");
      check(peer_key == kDerived && __atomic_load_n(&pth->thread_port_key, __ATOMIC_ACQUIRE) == kDerived,
            "live_threads derives and caches a key for a thread without one");
      __atomic_store_n(&self->thread_port_key, self_saved, __ATOMIC_RELEASE);
    }

    // The peer dropped its own right: copyout_send makes another name for the same port, and
    // thread_info must resolve it through the port's key.
    ipc::owned_thread = 0;
    ipc::remap_from = PeerState::kPort;
    ipc::remap_to = 0x5999;
    cnt = 0;
    check(task_threads(mig::Kobj::kTask, 0, &cnt, names, &dtype, &ddisp, &ret) && ret == 0 && cnt == 2,
          "task_threads after the peer dropped its right parsed");
    check(has(names, cnt, 0x5999) && !has(names, cnt, PeerState::kPort),
          "task_threads gives the dropped-right peer a different name");
    ReplyView viaNew{};
    check(call_thread_info(0x5999, mig::Kobj::kThread, 3, 10, 8, &viaNew) && viaNew.ret == kKernSuccess &&
              viaNew.count == 10,
          "thread_info resolves the returned name of a dropped-right thread");
    ReplyView viaOld{};
    check(call_thread_info(0x5998, mig::Kobj::kThread, 3, 10, 8, &viaOld) && viaOld.ret == kKernInvalidArgument,
          "thread_info still rejects an unrelated name");
    ipc::remap_from = ipc::remap_to = 0;
    ipc::owned_self = 0;
    ipc::owned_thread = PeerState::kPort;
  }

  // thread_terminate finds its thread by the port's key, never by a thread's own name: the
  // peer's own name (kPort) is stale here, a name that now stands for this thread's port. Taking
  // the peer would send it kTerminateSignal, which this test has no handler for; this thread is
  // only marked (it would end as its call returned).
  {
    const uint64_t kSelfKey = (1ull << 32) | kSelfPort, kPeerKey = (1ull << 32) | PeerState::kPort;
    const uint64_t self_saved = __atomic_load_n(&self->thread_port_key, __ATOMIC_ACQUIRE);
    const uint64_t peer_saved = __atomic_load_n(&pth->thread_port_key, __ATOMIC_ACQUIRE);
    __atomic_store_n(&self->thread_port_key, kSelfKey, __ATOMIC_RELEASE);
    __atomic_store_n(&pth->thread_port_key, kPeerKey, __ATOMIC_RELEASE);
    ipc::owned_thread = 0;
    ipc::remap_from = kSelfPort;
    ipc::remap_to = PeerState::kPort;
    const int32_t self_count = __atomic_load_n(&self->suspend_count, __ATOMIC_SEQ_CST);
    check(thread_terminate_port(PeerState::kPort) == 0 && __atomic_load_n(&self->terminating, __ATOMIC_SEQ_CST) == 1 &&
              __atomic_load_n(&pth->terminating, __ATOMIC_SEQ_CST) == 0,
          "thread_terminate takes the thread whose port a stale own name now names, by its key");
    check(thread_terminate_port(PeerState::kPort) == 37, "a second thread_terminate is KERN_TERMINATED");
    __atomic_store_n(&self->terminating, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&self->suspend_count, self_count, __ATOMIC_SEQ_CST);
    // A pthread's thread (bsdthread_create's, a workqueue thread's) is refused, as XNU does.
    ipc::remap_from = ipc::remap_to = 0;
    ipc::owned_thread = PeerState::kPort;
    __atomic_store_n(&pth->pthread_made, 1, __ATOMIC_SEQ_CST);
    check(thread_terminate_port(PeerState::kPort) == 53 && __atomic_load_n(&pth->terminating, __ATOMIC_SEQ_CST) == 0 &&
              __atomic_load_n(&pth->suspend_count, __ATOMIC_SEQ_CST) == 0,
          "thread_terminate refuses a pthread's thread with KERN_DENIED and marks nothing");
    __atomic_store_n(&pth->pthread_made, 0, __ATOMIC_SEQ_CST);
    check(thread_terminate_port(0x5998) == 4, "thread_terminate of a name that is no thread is KERN_INVALID_ARGUMENT");
    __atomic_store_n(&self->thread_port_key, self_saved, __ATOMIC_RELEASE);
    __atomic_store_n(&pth->thread_port_key, peer_saved, __ATOMIC_RELEASE);
  }

  peer.stop.store(true, std::memory_order_release);
  pthread_join(pt, nullptr);

  ReplyView pgone{};
  check(call_thread_info(PeerState::kPort, mig::Kobj::kThread, 3, 10, 8, &pgone), "retired peer reply parsed");
  check(pgone.ret == kKernInvalidArgument, "retired peer returns KERN_INVALID_ARGUMENT");
  check(call_thread_info(PeerState::kPort, mig::Kobj::kThread, 10, 5, 8, &sched) &&
        sched.ret == kKernInvalidArgument, "retired peer timeshare rejected");

  // 4b. mach_port_destroy (MIG 3205) wire validation, kobject checks, and argument forwarding.
  {
    auto call_port_destroy = [](mig::Kobj kind, uint64_t kdata, int32_t kpid, uint32_t bits,
                                uint32_t name, uint32_t payload_bytes, uint32_t* rsize_out,
                                uint32_t* rid_out, int32_t* ret_out) {
      uint8_t body[24] = {0, 0, 0, 0, 1, 0, 0, 0};
      uint32_t hdr_len = 8;
      if (bits & 0x80000000u) {
        memset(body, 0, sizeof body);
        static const uint8_t kNdr[8] = {0, 0, 0, 0, 1, 0, 0, 0};
        memcpy(body + 4, kNdr, 8);  // 0 descriptors + NDR
        memcpy(body + 12, &name, 4);
        hdr_len = 12;
      } else {
        memcpy(body + 8, &name, 4);
      }
      mig::Request rq{};
      rq.bits = bits;
      rq.size = 24 + hdr_len + payload_bytes;
      rq.remote = 0x103;
      rq.local = 0x2003;
      rq.id = 3205;  // MIG_mach_port_destroy
      rq.body = body;
      rq.kobj_data = kdata;
      rq.kobj_pid = kpid;
      if (!mig::parse(rq)) return false;
      trap::Ctx ctx{};
      uint8_t reply[128] = {};
      uint32_t rsize = 0;
      uint64_t notifier = 0;
      mig::serve(ctx, kind, rq, reply, sizeof reply, &rsize, &notifier);
      if (rsize < 36) return false;
      *rsize_out = rsize;
      memcpy(rid_out, reply + 20, 4);
      memcpy(ret_out, reply + 32, 4);
      return true;
    };

    uint32_t rsize = 0, rid = 0;
    int32_t ret = -1;
    ipc::port_destroy_calls = 0;
    ipc::port_destroy_rc = 0;
    check(call_port_destroy(mig::Kobj::kTask, 3, 4242, 0, 0x1503, 4, &rsize, &rid, &ret) &&
              rsize == 36 && rid == 3305 && ret == kKernSuccess &&
              ipc::port_destroy_calls == 1 && ipc::port_destroy_task == 3 &&
              ipc::port_destroy_name == 0x1503 && ipc::port_destroy_pid == 4242,
          "mach_port_destroy forwards task, name, and pid and returns 36-byte reply");

    ipc::port_destroy_rc = 15;  // KERN_INVALID_NAME
    check(call_port_destroy(mig::Kobj::kTask, 3, 4242, 0, 0x9903, 4, &rsize, &rid, &ret) &&
              rsize == 36 && rid == 3305 && ret == 15 && ipc::port_destroy_calls == 2,
          "mach_port_destroy propagates KERN_INVALID_NAME");

    ipc::port_destroy_rc = 0;
    int before = ipc::port_destroy_calls;
    check(call_port_destroy(mig::Kobj::kTask, 3, 4242, 0x80000000u, 0x1503, 4, &rsize, &rid, &ret) &&
              ret == -304 && ipc::port_destroy_calls == before,
          "mach_port_destroy rejects complex request with MIG_BAD_ARGUMENTS");
    check(call_port_destroy(mig::Kobj::kTask, 3, 4242, 0, 0x1503, 0, &rsize, &rid, &ret) &&
              ret == -304 && ipc::port_destroy_calls == before,
          "mach_port_destroy rejects truncated request with MIG_BAD_ARGUMENTS");
    check(call_port_destroy(mig::Kobj::kTask, 3, 4242, 0, 0x1503, 8, &rsize, &rid, &ret) &&
              ret == -304 && ipc::port_destroy_calls == before,
          "mach_port_destroy rejects oversized request with MIG_BAD_ARGUMENTS");
    check(call_port_destroy(mig::Kobj::kHost, 0, -1, 0, 0x1503, 4, &rsize, &rid, &ret) &&
              ret == 16 && ipc::port_destroy_calls == before,
          "mach_port_destroy rejects non-task kobject with KERN_INVALID_TASK");
    check(call_port_destroy(mig::Kobj::kTaskName, 3, 4242, 0, 0x1503, 4, &rsize, &rid, &ret) &&
              ret == kKernInvalidArgument && ipc::port_destroy_calls == before,
          "mach_port_destroy rejects task_name port via MIG kobject filter");
    check(call_port_destroy(mig::Kobj::kTaskInfo, 3, 4242, 0, 0x1503, 4, &rsize, &rid, &ret) &&
              ret == -303 && ipc::port_destroy_calls == before,
          "mach_port_destroy rejects task_info port via MIG kobject filter");
  }

  // 4c. mach_port_extract_right (MIG 3215): another task's goes to ipc with the pid captured
  // with its task port (rq.kobj_pid), which ipc checks the slot against under its lock.
  {
    struct Extracted { int32_t ret; uint32_t name, disp; bool complex; };
    auto call_extract = [](mig::Kobj kind, uint64_t kdata, int32_t kpid, uint32_t name, uint32_t disp,
                           Extracted* out) {
      uint8_t body[16] = {0, 0, 0, 0, 1, 0, 0, 0};
      memcpy(body + 8, &name, 4);
      memcpy(body + 12, &disp, 4);
      mig::Request rq{};
      rq.size = 24 + sizeof body;
      rq.remote = 0x103;
      rq.local = 0x2003;
      rq.id = 3215;  // MIG_mach_port_extract_right
      rq.body = body;
      rq.kobj_data = kdata;
      rq.kobj_pid = kpid;
      if (!mig::parse(rq)) return false;
      trap::Ctx ctx{};
      uint8_t reply[128] = {};
      uint32_t rsize = 0, bits = 0;
      uint64_t notifier = 0;
      mig::serve(ctx, kind, rq, reply, sizeof reply, &rsize, &notifier);
      if (rsize < 36) return false;
      memcpy(&bits, reply, 4);
      out->complex = (bits & 0x80000000u) != 0;
      if (out->complex) {  // header, descriptor count, port descriptor
        uint32_t dbits = 0;
        out->ret = 0;
        memcpy(&out->name, reply + 28, 4);
        memcpy(&dbits, reply + 36, 4);
        out->disp = (dbits >> 16) & 0xFF;
      } else {
        memcpy(&out->ret, reply + 32, 4);
      }
      return true;
    };

    Extracted x{};
    ipc::extract_calls = 0;
    ipc::extract_rc = 0;
    check(call_extract(mig::Kobj::kTask, 3, 4242, 0x1503, 16, &x) && x.complex && x.name == 0x7703 &&
              x.disp == 16 && ipc::extract_calls == 1 && ipc::extract_task == 3 &&
              ipc::extract_pid == 4242 && ipc::extract_name == 0x1503 && ipc::extract_disp == 16,
          "mach_port_extract_right forwards another task's slot, pid, name and disposition");

    ipc::extract_rc = 16;  // KERN_INVALID_TASK: the slot is another task's by now
    check(call_extract(mig::Kobj::kTask, 3, 4242, 0x1503, 16, &x) && !x.complex && x.ret == 16 &&
              ipc::extract_calls == 2,
          "mach_port_extract_right propagates KERN_INVALID_TASK");
    ipc::extract_rc = 0;

    check(call_extract(mig::Kobj::kTask, 0 /* current_task() */, 4242, 0x1503, 20, &x) && x.complex &&
              x.name == 0x1503 && x.disp == 20 && ipc::extract_calls == 3 && ipc::extract_task == 0,
          "mach_port_extract_right on this task's port is checked, then hands the right back by its own name");
    ipc::extract_rc = 18;  // KERN_INVALID_VALUE: no right's disposition
    check(call_extract(mig::Kobj::kTask, 0, 4242, 0x1503, 5, &x) && !x.complex && x.ret == 18 &&
              ipc::extract_calls == 4,
          "mach_port_extract_right on this task's port propagates the check's error");
    ipc::extract_rc = 0;
    check(call_extract(mig::Kobj::kThread, 0, 4242, 0x1503, 20, &x) && !x.complex && x.ret == 16 &&
              ipc::extract_calls == 4,
          "mach_port_extract_right on a thread port is KERN_INVALID_TASK");
  }

  // 5. Error paths: short buffers, unknown flavor, invalid kobject, unknown port, short request.
  ReplyView err{};
  check(call_thread_info(kSelfPort, mig::Kobj::kThread, 3, 9, 8, &err) && err.ret == kKernInvalidArgument,
        "basic short count rejected");
  check(call_thread_info(kSelfPort, mig::Kobj::kThread, 4, 5, 8, &err) && err.ret == kKernInvalidArgument,
        "identifier short count rejected");
  check(call_thread_info(kSelfPort, mig::Kobj::kThread, 5, 27, 8, &err) && err.ret == kKernInvalidArgument,
        "extended short count rejected");
  check(call_thread_info(kSelfPort, mig::Kobj::kThread, 99, 32, 8, &err) && err.ret == kKernInvalidArgument,
        "unknown flavor rejected");
  check(call_thread_info(kSelfPort, mig::Kobj::kTask, 3, 10, 8, &err) && err.ret == kKernInvalidArgument,
        "non-thread kobject rejected");
  check(call_thread_info(0x9999, mig::Kobj::kThread, 3, 10, 8, &err) && err.ret == kKernInvalidArgument,
        "unknown port rejected");
  check(call_thread_info(kSelfPort, mig::Kobj::kThread, 3, 10, 4, &err) && err.ret == kKernInvalidArgument,
        "truncated request rejected");

  // 6. THREAD_IDENTIFIER_INFO reports tsd + dispatchqueue_offset once bsdthread_register sets it,
  // guest_signals_on_exec resets it, and POLICY_RR_INFO (11) / POLICY_FIFO_INFO (12) return
  // KERN_INVALID_POLICY (28) on timeshare threads after validating buffer count.
  {
    const uint64_t saved_tsd = self->tsd;
    self->tsd = 0x16fe00000ull;
    set_dispatchqueue_offset(0xa0ull);
    ReplyView rdq{};
    check(call_thread_info(kSelfPort, mig::Kobj::kThread, 4, 6, 8, &rdq) && rdq.ret == kKernSuccess,
          "THREAD_IDENTIFIER_INFO with dispatchqueue_offset succeeds");
    uint64_t id_words[3] = {};
    memcpy(id_words, rdq.words, sizeof id_words);
    check(id_words[1] == 0x16fe00000ull && id_words[2] == 0x16fe000a0ull,
          "THREAD_IDENTIFIER_INFO populates dispatch_qaddr = tsd + dispatchqueue_offset");
    guest_signals_on_exec(nullptr);
    ReplyView rdq0{};
    check(call_thread_info(kSelfPort, mig::Kobj::kThread, 4, 6, 8, &rdq0) && rdq0.ret == kKernSuccess,
          "THREAD_IDENTIFIER_INFO after guest_signals_on_exec succeeds");
    memcpy(id_words, rdq0.words, sizeof id_words);
    check(id_words[2] == 0, "guest_signals_on_exec resets dispatchqueue_offset to 0");
    self->tsd = saved_tsd;

    ReplyView rrr_short{}, rrr{}, rfifo_short{}, rfifo{};
    check(call_thread_info(kSelfPort, mig::Kobj::kThread, 11, 4, 8, &rrr_short) &&
              rrr_short.ret == kKernInvalidArgument,
          "POLICY_RR_INFO short buffer returns KERN_INVALID_ARGUMENT");
    check(call_thread_info(kSelfPort, mig::Kobj::kThread, 11, 5, 8, &rrr) && rrr.ret == 28,
          "POLICY_RR_INFO on timeshare thread returns KERN_INVALID_POLICY");
    check(call_thread_info(kSelfPort, mig::Kobj::kThread, 12, 3, 8, &rfifo_short) &&
              rfifo_short.ret == kKernInvalidArgument,
          "POLICY_FIFO_INFO short buffer returns KERN_INVALID_ARGUMENT");
    check(call_thread_info(kSelfPort, mig::Kobj::kThread, 12, 4, 8, &rfifo) && rfifo.ret == 28,
          "POLICY_FIFO_INFO on timeshare thread returns KERN_INVALID_POLICY");

    uint32_t exc[4] = {1, 2, 3, 4}, exc_cnt = 4;
    check(thread_get_state_port(kSelfPort, 7, exc, &exc_cnt) == 0 && exc_cnt == 4 &&
              exc[0] == 0 && exc[1] == 0 && exc[2] == 0 && exc[3] == 0,
          "ARM_EXCEPTION_STATE64 answers 4 zero words");
  }

  // 7. task_info (MIG 3405) exact and short capacities for flavors 7, 14, 19, 24, 28.
  {
    auto call_task_info = [](int32_t fl, uint32_t cnt, int32_t* ret_out, uint32_t* cnt_out, uint32_t* first_word) {
      uint8_t body[16] = {0, 0, 0, 0, 1, 0, 0, 0};
      memcpy(body + 8, &fl, 4);
      memcpy(body + 12, &cnt, 4);
      mig::Request rq{};
      rq.size = 40;
      rq.remote = 0x103;
      rq.local = 0x2003;
      rq.id = 3405;  // MIG_task_info_from_user
      rq.kobj_pid = getpid();
      rq.body = body;
      if (!mig::parse(rq)) return false;
      trap::Ctx ctx{};
      uint8_t reply[512] = {};
      uint32_t rsize = 0;
      uint64_t notifier = 0;
      mig::serve(ctx, mig::Kobj::kTask, rq, reply, sizeof reply, &rsize, &notifier);
      memcpy(ret_out, reply + 32, 4);
      if (*ret_out == 0) {
        memcpy(cnt_out, reply + 36, 4);
        if (first_word) memcpy(first_word, reply + 40, 4);
      }
      return true;
    };
    int32_t tret = -1;
    uint32_t tcnt = 0, tw0 = 0;
    check(call_task_info(7, 7, &tret, &tcnt, nullptr) && tret == kKernInvalidArgument,
          "TASK_KERNELMEMORY_INFO (7) rejects short 7-word buffer");
    check(call_task_info(7, 8, &tret, &tcnt, nullptr) && tret == kKernSuccess && tcnt == 8,
          "TASK_KERNELMEMORY_INFO (7) returns 8 words");
    check(call_task_info(14, 16, &tret, &tcnt, nullptr) && tret == kKernInvalidArgument,
          "obsolete TASK_SCHED_INFO (14) returns KERN_INVALID_ARGUMENT");
    check(call_task_info(19, 15, &tret, &tcnt, nullptr) && tret == kKernInvalidArgument,
          "TASK_EXTMOD_INFO (19) rejects short 15-word buffer");
    check(call_task_info(19, 16, &tret, &tcnt, nullptr) && tret == kKernSuccess && tcnt == 16,
          "TASK_EXTMOD_INFO (19) returns 16 words");
    check(call_task_info(24, 16, &tret, &tcnt, nullptr) && tret == 46 /*KERN_NOT_SUPPORTED*/,
          "obsolete TASK_TRACE_MEMORY_INFO (24) returns KERN_NOT_SUPPORTED");
    check(call_task_info(28, 1, &tret, &tcnt, &tw0) && tret == kKernSuccess && tcnt == 1 && tw0 == 0x3u,
          "TASK_FLAGS_INFO (28) returns TF_LP64 | TF_64B_DATA");
  }

  // 8. Staged mach_vm_read_overwrite (4808) / vm_read_overwrite (3809) and verified x18 TSD fault recovery.
  {
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif
    uint64_t gbase = 0;
    for (int step = 0; step < 256; ++step) {
      uint64_t cand = vm::kGuestLo + static_cast<uint64_t>(step) * 0x8000ull;
      void* mp = mmap(reinterpret_cast<void*>(cand), 0x8000, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
      if (mp == reinterpret_cast<void*>(cand)) {
        // Leave the second 16 KiB page unmapped to test cross-page partial reads deterministically.
        munmap(reinterpret_cast<void*>(cand + 0x4000), 0x4000);
        gbase = cand;
        break;
      }
      if (mp != MAP_FAILED) munmap(mp, 0x8000);
    }
    check(gbase != 0, "reserve guest page pair for mach_vm_read_overwrite and TSD tests");
    if (gbase != 0) {
      auto run_read_overwrite = [](uint32_t mig_id, uint64_t src_addr, uint64_t sz, uint64_t dst_addr,
                                   int32_t* ret_out, uint64_t* outsize_out) {
        uint8_t body[32] = {0, 0, 0, 0, 1, 0, 0, 0};
        memcpy(body + 8, &src_addr, 8);
        memcpy(body + 16, &sz, 8);
        memcpy(body + 24, &dst_addr, 8);
        mig::Request rq{};
        rq.size = 24 + sizeof body;
        rq.remote = 0x103;
        rq.local = 0x2003;
        rq.id = mig_id;
        rq.body = body;
        if (!mig::parse(rq)) return false;
        trap::Ctx ctx{};
        uint8_t reply[128] = {};
        uint32_t rsize = 0;
        uint64_t notifier = 0;
        mig::serve(ctx, mig::Kobj::kTask, rq, reply, sizeof reply, &rsize, &notifier);
        memcpy(ret_out, reply + 32, 4);
        if (*ret_out == 0 && outsize_out) memcpy(outsize_out, reply + 36, 8);
        return true;
      };

      const char kSrcText[16] = "vm_read_ok_1234";
      int32_t ret = -1;
      uint64_t outsize = 0;
      check(run_read_overwrite(4808, reinterpret_cast<uint64_t>(kSrcText), sizeof kSrcText, gbase + 256, &ret, &outsize) &&
                ret == kKernSuccess && outsize == sizeof kSrcText &&
                memcmp(reinterpret_cast<void*>(gbase + 256), kSrcText, sizeof kSrcText) == 0,
            "mach_vm_read_overwrite copies bytes into guest buffer");

      // Overlapping same-task range: dst = src + 4 must copy the original pre-write bytes cleanly.
      memcpy(reinterpret_cast<void*>(gbase + 512), "0123456789abcdef", 16);
      check(run_read_overwrite(3809, gbase + 512, 16, gbase + 516, &ret, &outsize) &&
                ret == kKernSuccess && outsize == 16 &&
                memcmp(reinterpret_cast<void*>(gbase + 516), "0123456789abcdef", 16) == 0,
            "vm_read_overwrite stages overlapping same-task range without aliasing");

      // Source spanning [mapped tail, unmapped next page) must fail without modifying sentinel dst.
      memcpy(reinterpret_cast<void*>(gbase + 0x4000 - 8), "TAILBYTE", 8);
      memset(reinterpret_cast<void*>(gbase + 1024), 0xa5, 32);
      check(run_read_overwrite(4808, gbase + 0x4000 - 8, 16, gbase + 1024, &ret, nullptr) &&
                ret == 1 /*KERN_INVALID_ADDRESS*/,
            "mach_vm_read_overwrite across unmapped boundary returns KERN_INVALID_ADDRESS");
      bool untouched = true;
      for (int i = 0; i < 32; ++i)
        if (reinterpret_cast<const uint8_t*>(gbase + 1024)[i] != 0xa5) untouched = false;
      check(untouched, "failed partial mach_vm_read_overwrite leaves destination sentinel untouched");

      // Verified TSD fault recovery vs unrelated null store with x18 == 0.
      auto* code = reinterpret_cast<uint32_t*>(gbase + 2048);
      code[0] = 0xAA1203E8u;  // mov x8, x18 (rewritten mrs x8, tpidrro_el0)
      code[1] = 0x927DF108u;  // and x8, x8, #-8
      code[2] = 0xF9401D00u;  // ldr x0, [x8, #0x38]
      ucontext_t uc{};
      uc.uc_mcontext.pc = gbase + 2048 + 8;
      uc.uc_mcontext.regs[18] = 0;
      uc.uc_mcontext.regs[8] = 0;
      check(try_heal_zero_x18_tsd_fault(&uc, 0x38, 0x16fe00003ull) &&
                uc.uc_mcontext.regs[18] == 0x16fe00003ull &&
                uc.uc_mcontext.regs[8] == 0x16fe00000ull,
            "try_heal_zero_x18_tsd_fault heals verified rewritten TPIDRRO_EL0 sequence");

      code[4] = 0xD2800000u;  // movz x0, #0
      code[5] = 0xF9000001u;  // str x1, [x0]
      ucontext_t uc_null{};
      uc_null.uc_mcontext.pc = gbase + 2048 + 20;
      uc_null.uc_mcontext.regs[18] = 0;
      uc_null.uc_mcontext.regs[0] = 0;
      check(!try_heal_zero_x18_tsd_fault(&uc_null, 0, 0x16fe00003ull) &&
                uc_null.uc_mcontext.regs[18] == 0 && uc_null.uc_mcontext.regs[0] == 0,
            "try_heal_zero_x18_tsd_fault rejects unrelated null store when x18 is cleared");

      munmap(reinterpret_cast<void*>(gbase), 0x4000);
    }
  }

  printf(failures ? "FAILED\n" : "done\n");
  return failures != 0;
}
