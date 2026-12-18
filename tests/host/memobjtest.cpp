// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of memobj remote mappings (kernel/memobj.cpp):
//  1. Partial deallocation (prefix, suffix, interior hole, and table-full fallback) of a
//     pending remote mapping preserves surviving pages and their backing offsets.
//  2. Concurrent first access after a peer thread finishes realization and frees the pending
//     slot retries once cleanly, while genuine protection faults still return false.
//  3. Unmapping a realized mapping invalidates completed-retry state immediately.
//   scripts/test-host.sh
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <ucontext.h>
#include <unistd.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

#include "../../kernel/ipc.h"
#include "../../kernel/isa_compat.h"
#include "../../kernel/log.h"
#include "../../kernel/maps_reader.h"
#include "../../kernel/memobj.h"
#include "../../kernel/path.h"
#include "../../kernel/proc.h"
#include "../../kernel/shm.h"
#include "../../kernel/vm.h"

namespace idroid {

uint32_t g_log_mask = 0;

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

namespace isa_compat {  // (memobj tells it what happens to the images' memory)
static std::atomic<uint64_t> forgotten{0};
void forget(uint64_t addr, uint64_t) { forgotten.store(addr, std::memory_order_relaxed); }
void forget_all() {}
void reset_after_fork() {}
}  // namespace isa_compat
namespace path {
static char g_shm_dir[256];
const char* shm_dir() { return g_shm_dir; }
}  // namespace path

namespace proc {
static int (*g_host_pids_hook)(int32_t* out, int cap) = nullptr;
int host_pids(int32_t* out, int cap) {
  if (g_host_pids_hook) return g_host_pids_hook(out, cap);
  if (cap <= 0) return 0;
  out[0] = static_cast<int32_t>(getpid());
  return 1;
}
}  // namespace proc

namespace ipc {
static std::atomic<int> g_self_task{1};
// The collector fixture can allocate 2500 names in addition to earlier snapshots.
constexpr uint32_t kTestPorts = 4096;
static uint64_t g_port_entry[kTestPorts];
static std::atomic<uint32_t> g_next_port{1};

int current_task() { return g_self_task.load(std::memory_order_relaxed); }
int32_t pid_of_task(int task) { return task > 0 ? static_cast<int32_t>(getpid()) : -1; }

uint32_t kobject_port(mig::Kobj kind, uint64_t data) {
  (void)kind;
  uint32_t p = g_next_port.fetch_add(1, std::memory_order_relaxed);
  if (p >= kTestPorts) fatal("test port table exhausted at %u", p);
  g_port_entry[p] = data;
  return p;
}

mig::Kobj kobject_of(uint32_t name, uint64_t* data) {
  if (name == 0 || name >= kTestPorts || g_port_entry[name] == 0) return mig::Kobj::kNone;
  if (data) *data = g_port_entry[name];
  return mig::Kobj::kMemEntry;
}

int port_deallocate(uint32_t name) {
  if (name > 0 && name < kTestPorts && g_port_entry[name]) {
    uint64_t idx = g_port_entry[name];
    g_port_entry[name] = 0;
    memobj::port_gone(idx);
  }
  return 0;
}
}  // namespace ipc

namespace vm {
bool is_free(uint64_t, uint64_t) { return true; }
bool make_shareable(uint64_t, uint64_t, int) { return false; }
int map_anon(uint64_t* addr, uint64_t len, uint64_t, uint32_t flags, int prot) {
  if (!addr || !*addr || (flags & 1)) return 3;
  void* r = mmap(reinterpret_cast<void*>(*addr), round_up(len), prot,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  if (r == MAP_FAILED) return 3;
  memobj::bump_maps_gen(*addr, *addr + round_up(len));
  return 0;
}
void mark(uint64_t, uint64_t, bool) {}
void note_ro_cache_write(uint64_t, uint64_t) {}
void release(uint64_t addr, uint64_t len) {
  len = round_up(len);
  memobj::on_unmap(addr, len);
  mmap(reinterpret_cast<void*>(addr), len, PROT_NONE,
       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
  memobj::bump_maps_gen(addr, addr + len);
}
bool share_at(uint64_t, uint64_t, uint64_t) { return false; }
bool write_held(uint64_t) { return false; }
}  // namespace vm

}  // namespace idroid

using namespace idroid;

static int g_pass = 0;
static int g_fail = 0;

static void check(bool ok, const char* msg) {
  if (ok) {
    ++g_pass;
    printf("ok %s\n", msg);
  } else {
    ++g_fail;
    fprintf(stderr, "FAIL %s\n", msg);
  }
}

// Check the real VMA's backing identity and relative file offset, not just bytes.
static bool maps_snapshot(uint64_t addr, uint64_t id, uint64_t offset) {
  char path[512];
  snprintf(path, sizeof path, "%s/mem-%llu", path::shm_dir(), static_cast<unsigned long long>(id));
  struct stat st{};
  if (stat(path, &st)) return false;
  FILE* maps = fopen("/proc/self/maps", "r");
  if (!maps) return false;
  char line[1024], prot[5];
  unsigned long long lo, hi, off, inode;
  unsigned device_major, device_minor;
  bool match = false;
  while (fgets(line, sizeof line, maps)) {
    if (sscanf(line, "%llx-%llx %4s %llx %x:%x %llu", &lo, &hi, prot, &off,
               &device_major, &device_minor, &inode) != 7 || addr < lo || addr >= hi) continue;
    match = inode == st.st_ino && device_major == major(st.st_dev) && device_minor == minor(st.st_dev) &&
        off + (addr - lo) == offset;
    break;
  }
  fclose(maps);
  return match;
}

static uint32_t make_4page_entry(uint8_t base_tag, uint64_t* entry_id_out) {
  const uint64_t len = 4 * vm::kPage;
  void* src = mmap(reinterpret_cast<void*>(0x400000000ull), len, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  if (src == MAP_FAILED) fatal("mmap src failed");
  uint8_t* p = static_cast<uint8_t*>(src);
  for (int pg = 0; pg < 4; ++pg) {
    uint8_t tag = static_cast<uint8_t>(base_tag + pg);
    memset(p + pg * vm::kPage, tag, vm::kPage);
  }
  uint64_t sz = len;
  uint32_t port = 0;
  int kr = memobj::make_entry(&sz, reinterpret_cast<uint64_t>(src),
                              PROT_READ | PROT_WRITE | 0x200000u /*VM_COPY*/, 0, &port);
  vm::release(reinterpret_cast<uint64_t>(src), len);
  if (kr != 0) fatal("make_entry failed: %d", kr);
  uint64_t eid = 0;
  if (ipc::kobject_of(port, &eid) != mig::Kobj::kMemEntry) fatal("bad entry port");
  *entry_id_out = eid;
  return port;
}

static uint64_t map_remote_4page(int task, uint64_t eid, int prot) {
  uint64_t addr = 0;
  int kr = memobj::map_entry_remote(task, eid, &addr, 4 * vm::kPage, 0, 0, 0, true, prot);
  if (kr != 0) fatal("map_entry_remote failed: %d", kr);
  return addr;
}

static void unmap_backing(uint64_t addr, uint64_t len) {
  vm::release(addr, len);
}

static thread_local sigjmp_buf g_jmp;
static thread_local volatile sig_atomic_t g_jmp_armed = 0;
static std::atomic<int> g_cow_write_faults{0};

static void segv_handler(int sig, siginfo_t* si, void* ctx) {
  uint64_t fault = reinterpret_cast<uint64_t>(si->si_addr);
  if (memobj::on_remote_fault(fault)) return;
  uint64_t pc = static_cast<ucontext_t*>(ctx)->uc_mcontext.pc;
  if (memobj::handle_write_fault(sig, si->si_code, pc, fault)) {
    g_cow_write_faults.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  if (g_jmp_armed) {
    g_jmp_armed = 0;
    siglongjmp(g_jmp, 1);
  }
  _exit(99);
}

struct CowPeerArgs {
  std::atomic<bool>* ready;
  std::atomic<bool>* stop;
};

static void* cow_peer_thread(void* arg) {
  auto* a = static_cast<CowPeerArgs*>(arg);
  a->ready->store(true, std::memory_order_release);
  while (!a->stop->load(std::memory_order_acquire)) usleep(1000);
  return nullptr;
}

struct PeerRetryArgs {
  uint64_t addr;
  bool first_retry;
  bool second_retry;
};

static void* peer_retry_thread(void* arg) {
  auto* a = static_cast<PeerRetryArgs*>(arg);
  a->first_retry = memobj::on_remote_fault(a->addr);
  a->second_retry = memobj::on_remote_fault(a->addr);
  return nullptr;
}

struct RaceArgs {
  uint64_t addr;
  uint8_t expect;
  std::atomic<int>* ready;
  std::atomic<bool>* go;
  bool ok;
};

static void* race_reader_thread(void* arg) {
  auto* a = static_cast<RaceArgs*>(arg);
  a->ready->fetch_add(1, std::memory_order_release);
  while (!a->go->load(std::memory_order_acquire)) {}
  uint8_t v = *reinterpret_cast<const volatile uint8_t*>(a->addr);
  a->ok = (v == a->expect);
  return nullptr;
}

static void cleanup_dir(const char* dir) {
  DIR* d = opendir(dir);
  if (!d) fatal("opendir %s failed", dir);
  struct dirent* de;
  while ((de = readdir(d)) != nullptr) {
    if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
    char p[512];
    snprintf(p, sizeof p, "%s/%s", dir, de->d_name);
    unlink(p);
  }
  closedir(d);
  if (rmdir(dir) != 0) fatal("rmdir %s failed", dir);
}

int main() {
  const char* base = getenv("TMPDIR");
  if (!base || !*base) base = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  char root[sizeof path::g_shm_dir - sizeof "/shm"];
  snprintf(root, sizeof root, "%s/memobjtest.XXXXXX", base);
  if (!mkdtemp(root)) fatal("mkdtemp failed");
  snprintf(path::g_shm_dir, sizeof path::g_shm_dir, "%s/shm", root);

  // Reserve a portion of the remote VA window as PROT_NONE so MAP_FIXED is safe on any host.
  void* res = mmap(reinterpret_cast<void*>(0x410000000ull), 64ull << 20, PROT_NONE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
  if (res == MAP_FAILED) fatal("reserve remote window failed");

  shm::init();
  memobj::init();

  // The backing directory may be absent at first use or disappear between allocations.
  for (int i = 0; i < 2; ++i) {
    uint64_t len = vm::kPage;
    uint32_t port = 0;
    check(memobj::make_entry(&len, 0, 0x020000 /*NAMED_CREATE*/, 0, &port) == 0 && port,
          i ? "recreate removed backing directory" : "create missing backing directory");
    ipc::port_deallocate(port);
    if (!i) cleanup_dir(path::g_shm_dir);
  }

  const uint64_t page = 0x410000000ull;
  memobj::on_protect(page, vm::kPage, PROT_READ | PROT_EXEC);
  check(!isa_compat::forgotten.load(), "RX keeps instruction tracking");
  memobj::on_protect(page, vm::kPage, PROT_READ | PROT_WRITE | PROT_EXEC);
  check(isa_compat::forgotten.load() == page, "writable code drops instruction tracking without CoW");

  struct sigaction sa {};
  sa.sa_sigaction = segv_handler;
  sa.sa_flags = SA_SIGINFO;
  sigaction(SIGSEGV, &sa, nullptr);

  // 0. What mach_vm_region answers of memory ikernel made for a message, as it is shared in part,
  // copied on write, protected and unmapped: the host's map at each step, met once.
  {
    const uint64_t at = 0x400000000ull, len = 4 * vm::kPage;
    void* m = mmap(reinterpret_cast<void*>(at), 2 * len, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (m == MAP_FAILED) fatal("mmap noted memory failed");
    // The regions met from `at` on: each begins at or after the end of the one before.
    const auto regions = [&](std::initializer_list<memobj::Region> want) {
      uint64_t next = at;
      for (const memobj::Region& w : want) {
        memobj::Region r{};
        if (!memobj::region(next, &r) || r.lo != w.lo || r.hi != w.hi || r.prot != w.prot || r.shared != w.shared) {
          printf("at %#llx: %#llx-%#llx prot %d shared %d\n", (unsigned long long)next, (unsigned long long)r.lo,
                 (unsigned long long)r.hi, r.prot, r.shared);
          return false;
        }
        next = r.hi;
      }
      return true;
    };
    const uint64_t page = vm::kPage;
    constexpr int kRw = PROT_READ | PROT_WRITE;
    memobj::note_region(at, len);
    check(regions({{at, at + len, 0, kRw, false}, {at + len, at + 2 * len, 0, kRw, false}}),
          "a noted block, then the rest of the host's mapping");
    memobj::on_protect(at, 2 * len, PROT_READ);  // (which the host then refuses)
    check(regions({{at, at + 2 * len, 0, kRw, false}}), "a refused protection is not answered");
    memobj::note_region(at, len);
    check(mprotect(reinterpret_cast<void*>(at), page, PROT_READ) == 0, "protect the first page");
    memobj::on_protect(at, page, PROT_READ);
    check(regions({{at, at + page, 0, PROT_READ, false}, {at + page, at + 2 * len, 0, kRw, false}}),
          "protected in part: the host's map answers");
    mprotect(reinterpret_cast<void*>(at), page, kRw);
    memobj::note_region(at, len);
    uint64_t size = page;
    uint32_t port = 0;
    check(memobj::make_entry(&size, at + page, kRw | 0x400000u /*VM_SHARE*/, 0, &port) == 0, "share its second page");
    check(regions({{at, at + page, 0, kRw, false},
                   {at + page, at + 2 * page, 0, kRw, true},
                   {at + 2 * page, at + 2 * len, 0, kRw, false}}),
          "shared in part: three regions, the middle one shared");
    ipc::port_deallocate(port);
    vm::release(at, 2 * len);
    memobj::Region r{};
    check(!memobj::region(at, &r) || r.lo >= at + 2 * len, "nothing is there once it is unmapped");
  }

  // 0b. Changes that say where they are: a thread's copy of the host's map keeps answering for
  // the rest, and the map is read again where a change since met the answer or touched it.
  {
    // The host's own per-address lookup would answer these without the copy.
    const bool saved_query = memobj::procmap_query_enabled().load(std::memory_order_relaxed);
    memobj::procmap_query_enabled().store(false, std::memory_order_relaxed);
    const uint64_t a = 0x420000000ull, len = 4 * vm::kPage, far = a + (64ull << 20);
    constexpr int kRw = PROT_READ | PROT_WRITE;
    const auto map_at = [](uint64_t at, uint64_t n, int prot, bool ranged) {
      if (mmap(reinterpret_cast<void*>(at), n, prot, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED)
        fatal("mmap %#llx failed", (unsigned long long)at);
      if (ranged)
        memobj::bump_maps_gen(at, at + n);
      else
        memobj::bump_maps_gen();
    };
    memobj::Region r{};
    map_at(a, len, kRw, true);
    check(memobj::region(a, &r) && r.lo == a && r.hi == a + len && r.prot == kRw, "a new mapping");
    map_at(far, len, PROT_READ, true);
    check(memobj::region(a, &r) && r.lo == a && r.hi == a + len && r.prot == kRw,
          "a change elsewhere leaves the answer");
    check(memobj::region(far, &r) && r.lo == far && r.hi == far + len && r.prot == PROT_READ,
          "where it changed, the map is read again");
    map_at(a + len, len, kRw, true);  // which the host joins with the first
    check(memobj::region(a, &r) && r.lo == a && r.hi == a + 2 * len, "a change touching the answer is met");
    vm::release(a + len, len);
    check(memobj::region(a, &r) && r.lo == a && r.hi == a + len, "an unmapping is met");
    map_at(far, len, kRw, false);
    check(memobj::region(far, &r) && r.lo == far && r.prot == kRw, "a change with no range reads the map again");
    check(memobj::region(a, &r) && r.lo == a && r.hi == a + len, "and answers the rest from it");
    // More changes since the read than are kept apart, then more than are kept at all.
    for (uint64_t i = 0; i < 40; ++i) map_at(far + 2 * len + 2 * i * vm::kPage, vm::kPage, PROT_READ, true);
    check(memobj::region(a, &r) && r.lo == a && r.hi == a + len, "many changes elsewhere");
    check(memobj::region(far + 2 * len + 2 * 7 * vm::kPage, &r) && r.lo == far + 2 * len + 2 * 7 * vm::kPage &&
              r.hi == r.lo + vm::kPage && r.prot == PROT_READ,
          "one of many changes, read again");
    for (uint64_t i = 0; i < memobj::kMapsChanges + 3; ++i) memobj::bump_maps_gen(far, far + vm::kPage);
    map_at(a + 2 * len, len, PROT_READ, true);
    check(memobj::region(a + len, &r) && r.lo == a + 2 * len && r.prot == PROT_READ,
          "more changes than are kept: the map is read again");
    // A writer paused while its slot comes round again: the later change there goes unrecorded
    // and is still met, even once the paused one records its own.
    {
      const uint64_t g = memobj::g_maps_gen.fetch_add(1, std::memory_order_acq_rel) + 1;
      memobj::MapsChange* held = memobj::claim_maps_change(g);
      check(held != nullptr, "a writer holds its slot");
      for (uint64_t i = 0; i + 1 < memobj::kMapsChanges; ++i) memobj::bump_maps_gen(far, far + vm::kPage);
      check(memobj::region(a, &r) && r.lo == a && r.prot == kRw, "read while the slot is held");
      if (mprotect(reinterpret_cast<void*>(a), len, PROT_READ) != 0) fatal("mprotect failed");
      memobj::bump_maps_gen(a, a + len);  // the same slot as the paused writer's
      if (held) memobj::publish_maps_change(held, g, far, far + vm::kPage);
      check(memobj::region(a, &r) && r.lo == a && r.prot == PROT_READ, "the change behind a held slot is met");
    }
    vm::release(a, 3 * len);
    vm::release(far, 2 * len + 80 * vm::kPage);
    check(!memobj::region(a, &r) || r.lo >= a + 3 * len, "all of it unmapped");
    memobj::procmap_query_enabled().store(saved_query, std::memory_order_relaxed);
  }

  // 1. Prefix partial deallocation: unmap page 0 of [0..4), keep pages [1..4).
  {
    uint64_t eid = 0;
    uint32_t port = make_4page_entry(0x10, &eid);
    uint64_t va = map_remote_4page(1, eid, PROT_READ);
    unmap_backing(va, vm::kPage);
    check(!memobj::on_remote_fault(va), "prefix unmap: page 0 is unmapped");
    check(memobj::on_remote_fault(va + vm::kPage), "prefix unmap: page 1 faults in");
    const auto* p = reinterpret_cast<const uint8_t*>(va);
    check(p[vm::kPage] == 0x11 && p[2 * vm::kPage] == 0x12 && p[3 * vm::kPage] == 0x13,
          "prefix unmap: surviving pages preserve exact backing offsets");
    unmap_backing(va + vm::kPage, 3 * vm::kPage);
    ipc::port_deallocate(port);
  }

  // 2. Suffix partial deallocation: unmap page 3 of [0..4), keep pages [0..3).
  {
    uint64_t eid = 0;
    uint32_t port = make_4page_entry(0x20, &eid);
    uint64_t va = map_remote_4page(1, eid, PROT_READ);
    unmap_backing(va + 3 * vm::kPage, vm::kPage);
    check(!memobj::on_remote_fault(va + 3 * vm::kPage), "suffix unmap: page 3 is unmapped");
    check(memobj::on_remote_fault(va), "suffix unmap: page 0 faults in");
    const auto* p = reinterpret_cast<const uint8_t*>(va);
    check(p[0] == 0x20 && p[vm::kPage] == 0x21 && p[2 * vm::kPage] == 0x22,
          "suffix unmap: surviving pages preserve exact backing offsets");
    unmap_backing(va, 3 * vm::kPage);
    ipc::port_deallocate(port);
  }

  // 3. Interior hole deallocation: unmap page 1 of [0..4), split into [0..1) and [2..4).
  {
    uint64_t eid = 0;
    uint32_t port = make_4page_entry(0x30, &eid);
    uint64_t va = map_remote_4page(1, eid, PROT_READ);
    unmap_backing(va + vm::kPage, vm::kPage);
    check(!memobj::on_remote_fault(va + vm::kPage), "hole unmap: hole page 1 is unmapped");
    check(memobj::on_remote_fault(va), "hole unmap: left page 0 faults in");
    check(memobj::on_remote_fault(va + 2 * vm::kPage), "hole unmap: right pages 2..3 fault in");
    const auto* p = reinterpret_cast<const uint8_t*>(va);
    check(p[0] == 0x30 && p[2 * vm::kPage] == 0x32 && p[3 * vm::kPage] == 0x33,
          "hole unmap: both split halves preserve exact backing offsets");
    unmap_backing(va, vm::kPage);
    unmap_backing(va + 2 * vm::kPage, 2 * vm::kPage);
    ipc::port_deallocate(port);
  }

  // 4. Interior hole when all 512 pending slots are full: realizes mapping before unmap.
  {
    uint64_t eid = 0;
    uint32_t port = make_4page_entry(0x40, &eid);
    uint64_t va = map_remote_4page(1, eid, PROT_READ);
    int filled = 0;
    for (;;) {
      uint64_t dummy_va = 0;
      int kr = memobj::map_entry_remote(2, eid, &dummy_va, vm::kPage, 0, 0, 0, true, PROT_READ);
      if (kr != 0) break;
      ++filled;
    }
    check(filled == 511, "table-full setup fills remaining 511 pending slots");
    unmap_backing(va + vm::kPage, vm::kPage);
    const auto* p = reinterpret_cast<const uint8_t*>(va);
    check(p[0] == 0x40 && p[2 * vm::kPage] == 0x42 && p[3 * vm::kPage] == 0x43,
          "table-full hole fallback: surviving halves mapped at exact offsets");
    check(!memobj::on_remote_fault(va + vm::kPage),
          "table-full hole fallback: hole page 1 is unmapped and invalidated");
    unmap_backing(va, vm::kPage);
    unmap_backing(va + 2 * vm::kPage, 2 * vm::kPage);
    memobj::task_gone(2);
    ipc::port_deallocate(port);
  }

  // 5. Completed-mapping single retry for late peer fault, followed by genuine fault rejection.
  {
    uint64_t eid = 0;
    uint32_t port = make_4page_entry(0x50, &eid);
    uint64_t va = map_remote_4page(1, eid, PROT_READ);
    check(memobj::on_remote_fault(va), "first thread realizes PROT_READ mapping");
    memobj::on_protect(va, 4 * vm::kPage, PROT_READ);
    PeerRetryArgs pa{va, false, true};
    pthread_t th;
    pthread_create(&th, nullptr, peer_retry_thread, &pa);
    pthread_join(th, nullptr);
    check(pa.first_retry, "late remote reader gets one retry across PROT_READ");
    check(!pa.second_retry, "second fault on same page+generation rejected (genuine fault)");

    // Real SIGSEGV write to PROT_READ realized mapping must deliver a fault (not loop).
    g_jmp_armed = 1;
    bool caught_prot_fault = false;
    if (sigsetjmp(g_jmp, 1) == 0) {
      *reinterpret_cast<volatile uint8_t*>(va) = 0xFF;
    } else {
      caught_prot_fault = true;
    }
    g_jmp_armed = 0;
    check(caught_prot_fault, "write to PROT_READ realized remote mapping delivers SIGSEGV");

    // 6. After unmap, a fresh thread gets no retry on the unmapped address.
    unmap_backing(va, 4 * vm::kPage);
    PeerRetryArgs pa2{va, true, true};
    pthread_create(&th, nullptr, peer_retry_thread, &pa2);
    pthread_join(th, nullptr);
    check(!pa2.first_retry, "unmap invalidates completed-retry state");
    ipc::port_deallocate(port);
  }

  // 7. Real multi-threaded SIGSEGV first-access race across 32 iterations.
  {
    bool all_ok = true;
    for (int iter = 0; iter < 32; ++iter) {
      uint64_t eid = 0;
      uint8_t tag = static_cast<uint8_t>(0x60 + (iter & 0x3f));
      uint32_t port = make_4page_entry(tag, &eid);
      uint64_t va = map_remote_4page(1, eid, PROT_READ);
      std::atomic<int> ready{0};
      std::atomic<bool> go{false};
      RaceArgs a1{va, tag, &ready, &go, false};
      RaceArgs a2{va + 2 * vm::kPage, static_cast<uint8_t>(tag + 2), &ready, &go, false};
      pthread_t t1, t2;
      pthread_create(&t1, nullptr, race_reader_thread, &a1);
      pthread_create(&t2, nullptr, race_reader_thread, &a2);
      while (ready.load(std::memory_order_acquire) < 2) {}
      go.store(true, std::memory_order_release);
      pthread_join(t1, nullptr);
      pthread_join(t2, nullptr);
      if (!a1.ok || !a2.ok) all_ok = false;
      unmap_backing(va, 4 * vm::kPage);
      ipc::port_deallocate(port);
    }
    check(all_ok, "32x concurrent two-thread SIGSEGV first-access race succeeded");
  }

  // 8. Concurrent first accesses to distinct remote mappings (4 threads x 32 iterations):
  //    unrelated busy slots earlier in the table must not block or abort a later matching slot.
  {
    bool all_ok = true;
    for (int iter = 0; iter < 32; ++iter) {
      constexpr int kN = 4;
      uint32_t ports[kN];
      uint64_t vas[kN];
      uint8_t tags[kN];
      for (int k = 0; k < kN; ++k) {
        uint64_t eid = 0;
        tags[k] = static_cast<uint8_t>(0x80 + ((iter * kN + k) & 0x7f));
        ports[k] = make_4page_entry(tags[k], &eid);
        vas[k] = map_remote_4page(1, eid, PROT_READ);
      }
      std::atomic<int> ready{0};
      std::atomic<bool> go{false};
      RaceArgs args[kN];
      pthread_t ths[kN];
      for (int k = 0; k < kN; ++k) {
        args[k] = {vas[k] + static_cast<uint64_t>(k) * vm::kPage,
                   static_cast<uint8_t>(tags[k] + k), &ready, &go, false};
        pthread_create(&ths[k], nullptr, race_reader_thread, &args[k]);
      }
      while (ready.load(std::memory_order_acquire) < kN) {}
      go.store(true, std::memory_order_release);
      for (int k = 0; k < kN; ++k) {
        pthread_join(ths[k], nullptr);
        if (!args[k].ok) all_ok = false;
        unmap_backing(vas[k], 4 * vm::kPage);
        ipc::port_deallocate(ports[k]);
      }
    }
    check(all_ok, "32x concurrent 4-thread SIGSEGV first access on distinct remote mappings");
  }

  // 9. CoW snapshot write-fault eligibility and multi-threaded SIGSEGV recovery (exercises
  //    Linux 4.19 CONFIG_SPECULATIVE_PAGE_FAULT, which reports multi-threaded write-protection
  //    SIGSEGV with si_code == SEGV_MAPERR).
  {
    const uint64_t cow_len = 8 * vm::kPage;  // 128 KiB >= kCowMinSize
    const uint64_t src_va = 0x400000000ull;
    const uint64_t dst_va = 0x400100000ull;
    const uint64_t unmapped_va = 0x400200000ull;
    void* src = mmap(reinterpret_cast<void*>(src_va), cow_len, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    void* dst = mmap(reinterpret_cast<void*>(dst_va), cow_len, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (src == MAP_FAILED || dst == MAP_FAILED) fatal("mmap cow test failed");
    if (mmap(reinterpret_cast<void*>(unmapped_va), vm::kPage, PROT_NONE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) == MAP_FAILED)
      fatal("mmap unmapped probe failed");
    memset(src, 0x5A, cow_len);
    memset(dst, 0x11, cow_len);

    // 9a. Exercise production handle_write_fault() explicitly for both SEGV_MAPERR and
    //     SEGV_ACCERR, plus non-data / unmapped rejections.
    check(memobj::vm_copy(src_va, cow_len, dst_va) == 0, "CoW vm_copy eligibility setup");
    check(!memobj::handle_write_fault(SIGSEGV, SI_USER, 0x100000000ull, dst_va + 12),
          "handle_write_fault rejects user-sent SIGSEGV");
    check(!memobj::handle_write_fault(SIGSEGV, SEGV_MAPERR, dst_va + 12, dst_va + 12),
          "handle_write_fault rejects instruction-fetch fault (pc == addr)");
    check(!memobj::handle_write_fault(SIGBUS, SEGV_ACCERR, 0x100000000ull, dst_va + 12),
          "handle_write_fault rejects non-SIGSEGV");
    check(memobj::handle_write_fault(SIGSEGV, SEGV_MAPERR, 0x100000000ull, dst_va + 12),
          "handle_write_fault accepts SEGV_MAPERR on tracked CoW dst");
    check(memobj::handle_write_fault(SIGSEGV, SEGV_ACCERR, 0x100000000ull, src_va + 12),
          "handle_write_fault accepts SEGV_ACCERR on tracked CoW src");
    check(!memobj::handle_write_fault(SIGSEGV, SEGV_MAPERR, 0x100000000ull, unmapped_va),
          "handle_write_fault rejects unmapped address");

    // Both writers faulted before the first one restored the entire range.
    // The second one may be on a different page, after the last guard is gone.
    auto delayed = [](void* ptr) -> void* {
      uintptr_t addr = reinterpret_cast<uintptr_t>(ptr);
      bool once = memobj::handle_write_fault(SIGSEGV, SEGV_ACCERR, 0x100000000ull, addr);
      bool twice = memobj::handle_write_fault(SIGSEGV, SEGV_ACCERR, 0x100000000ull, addr);
      return once && !twice ? ptr : nullptr;
    };
    pthread_t writer;
    void* page = reinterpret_cast<void*>(src_va + vm::kPage);
    if (pthread_create(&writer, nullptr, delayed, page)) fatal("cannot start delayed writer");
    void* result = nullptr;
    pthread_join(writer, &result);
    check(result == page, "late CoW writer retries exactly once");
    memobj::on_protect(src_va, cow_len, PROT_READ);
    check(!memobj::handle_write_fault(SIGSEGV, SEGV_ACCERR, 0x100000000ull, src_va),
          "a new read-only protection cancels the CoW retry");

    // 9b. Real multi-threaded SIGSEGV write fault through shared handle_write_fault().
    memset(src, 0x5A, cow_len);
    memset(dst, 0x11, cow_len);
    std::atomic<bool> peer_ready{false};
    std::atomic<bool> stop_peer{false};
    CowPeerArgs peer_args{&peer_ready, &stop_peer};
    pthread_t peer;
    if (pthread_create(&peer, nullptr, cow_peer_thread, &peer_args) != 0)
      fatal("cannot start CoW peer");
    while (!peer_ready.load(std::memory_order_acquire)) usleep(100);

    int kr = memobj::vm_copy(src_va, cow_len, dst_va);
    check(kr == 0, "multi-threaded CoW vm_copy succeeded");
    g_cow_write_faults.store(0, std::memory_order_relaxed);
    volatile uint8_t* dp = reinterpret_cast<volatile uint8_t*>(dst_va);
    const volatile uint8_t* sp = reinterpret_cast<const volatile uint8_t*>(src_va);
    uint8_t before = dp[16];
    dp[12] = 0xA5;  // triggers write fault on write-protected CoW mapping while peer thread is live
    check(g_cow_write_faults.load(std::memory_order_relaxed) == 1,
          "multi-threaded CoW dst write actually entered handle_write_fault");
    check(before == 0x5A && dp[12] == 0xA5 && sp[12] == 0x5A,
          "multi-threaded CoW write fault unprotects dst and preserves src");

    // Genuine unmapped (PROT_NONE) write while peer thread is live must still deliver SIGSEGV.
    g_jmp_armed = 1;
    bool caught_unmapped = false;
    if (sigsetjmp(g_jmp, 1) == 0) {
      *reinterpret_cast<volatile uint8_t*>(unmapped_va) = 0x42;
    } else {
      caught_unmapped = true;
    }
    g_jmp_armed = 0;
    check(caught_unmapped && g_cow_write_faults.load(std::memory_order_relaxed) == 1,
          "multi-threaded write to unmapped page still delivers SIGSEGV");

    stop_peer.store(true, std::memory_order_release);
    pthread_join(peer, nullptr);
    vm::release(src_va, cow_len);
    vm::release(dst_va, cow_len);
    vm::release(unmapped_va, vm::kPage);
  }

  // 10. Sub-range shared memory entries (CoreAudio ring-buffer pattern): making a shared
  //     entry from an interior slice of an already-shared mapping must return a view into the
  //     same backing file at the slice's offset without overwriting/severing the original
  //     mapping; parent-based sub-range entries and remote mappings must honor the base offset.
  {
    const uint64_t full_len = 4 * vm::kPage;
    const uint64_t src_va = 0x400300000ull;
    const uint64_t peer_va = 0x400340000ull;
    const uint64_t ring1_va = 0x400380000ull;
    const uint64_t ring2_va = 0x400390000ull;
    const uint64_t child_va = 0x4003a0000ull;

    void* src = mmap(reinterpret_cast<void*>(src_va), full_len, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (src == MAP_FAILED) fatal("mmap sub-range test failed");
    memset(src, 0x11, full_len);

    uint64_t sz = full_len;
    uint32_t full_port = 0;
    check(memobj::make_entry(&sz, src_va, PROT_READ | PROT_WRITE, 0, &full_port) == 0 && full_port != 0,
          "sub-range: make full shared entry");

    uint64_t full_eid = 0;
    ipc::kobject_of(full_port, &full_eid);
    uint64_t mapped_peer = peer_va;
    check(memobj::map_entry(full_eid, &mapped_peer, full_len, 0, 0, 0, false, PROT_READ | PROT_WRITE) == 0,
          "sub-range: map full entry in peer");

    // Extract interior page [src_va + 2*kPage, src_va + 3*kPage) as a shared entry.
    uint64_t sub_sz = vm::kPage;
    uint32_t sub_port = 0;
    check(memobj::make_entry(&sub_sz, src_va + 2 * vm::kPage, PROT_READ | PROT_WRITE, 0, &sub_port) == 0 &&
              sub_port != 0,
          "sub-range: make interior shared view");

    uint64_t sub_eid = 0;
    ipc::kobject_of(sub_port, &sub_eid);
    uint64_t r1 = ring1_va, r2 = ring2_va;
    check(memobj::map_entry(sub_eid, &r1, vm::kPage, 0, 0, 0, false, PROT_READ | PROT_WRITE) == 0 &&
              memobj::map_entry(sub_eid, &r2, vm::kPage, 0, 0, 0, false, PROT_READ | PROT_WRITE) == 0,
          "sub-range: double-map interior view");

    auto* p_src = reinterpret_cast<volatile uint8_t*>(src_va + 2 * vm::kPage);
    auto* p_peer = reinterpret_cast<volatile uint8_t*>(peer_va + 2 * vm::kPage);
    auto* p_r1 = reinterpret_cast<volatile uint8_t*>(ring1_va);
    auto* p_r2 = reinterpret_cast<volatile uint8_t*>(ring2_va);

    p_peer[64] = 0xCA;
    check(p_src[64] == 0xCA && p_r1[64] == 0xCA && p_r2[64] == 0xCA,
          "sub-range: peer write visible in original mapping and both ring views");

    p_r2[128] = 0x55;
    check(p_peer[128] == 0x55 && p_src[128] == 0x55 && p_r1[128] == 0x55,
          "sub-range: ring view write visible in peer and original mapping");

    // Parent-based sub-range entry at non-zero offset (page 3).
    uint64_t child_sz = vm::kPage;
    uint32_t child_port = 0;
    check(memobj::make_entry(&child_sz, 3 * vm::kPage, PROT_READ | PROT_WRITE, full_port, &child_port) == 0 &&
              child_port != 0,
          "sub-range: make parent-based child entry with offset");
    uint64_t child_eid = 0;
    ipc::kobject_of(child_port, &child_eid);
    uint64_t cva = child_va;
    check(memobj::map_entry(child_eid, &cva, vm::kPage, 0, 0, 0, false, PROT_READ | PROT_WRITE) == 0,
          "sub-range: map parent-based child entry");
    auto* p_child = reinterpret_cast<volatile uint8_t*>(child_va);
    auto* p_peer3 = reinterpret_cast<volatile uint8_t*>(peer_va + 3 * vm::kPage);
    p_child[32] = 0x7E;
    check(p_peer3[32] == 0x7E, "sub-range: parent-based child view shares page 3 with parent");

    // Remote map of sub-range view must resolve backing + base offset.
    uint64_t rem_va = 0;
    check(memobj::map_entry_remote(1, sub_eid, &rem_va, vm::kPage, 0, 0, 0, false, PROT_READ | PROT_WRITE) == 0,
          "sub-range: remote map interior view");
    auto* p_rem = reinterpret_cast<volatile uint8_t*>(rem_va);
    check(p_rem[64] == 0xCA && p_rem[128] == 0x55, "sub-range: remote map reads live shared bytes at offset");
    p_rem[192] = 0x9B;
    check(p_peer[192] == 0x9B, "sub-range: remote map write visible in peer");

    // Bounds enforcement on sub-range views: oversized mappings, out-of-range offsets,
    // overflow offsets, and oversized child views must be rejected so neighboring pages
    // (such as page 3 beyond the 1-page view at page 2) cannot be mapped or modified.
    const uint64_t oob_va = 0x4003b0000ull;
    uint64_t bad_va = oob_va;
    check(memobj::map_entry(sub_eid, &bad_va, 2 * vm::kPage, 0, 0, 0, false, PROT_READ | PROT_WRITE) != 0,
          "sub-range: reject oversized local map past view end");
    bad_va = oob_va;
    check(memobj::map_entry(sub_eid, &bad_va, vm::kPage, 0, 0, vm::kPage, false, PROT_READ | PROT_WRITE) != 0,
          "sub-range: reject local map at offset >= view size");
    bad_va = oob_va;
    check(memobj::map_entry(sub_eid, &bad_va, 0, 0, 0, vm::kPage, false, PROT_READ | PROT_WRITE) != 0,
          "sub-range: reject size=0 local map at offset >= view size");
    bad_va = oob_va;
    check(memobj::map_entry(sub_eid, &bad_va, vm::kPage, 0, 0, UINT64_MAX - vm::kPage + 1, false,
                            PROT_READ | PROT_WRITE) != 0,
          "sub-range: reject local map with overflowing offset");
    uint64_t bad_rem = 0;
    check(memobj::map_entry_remote(1, sub_eid, &bad_rem, 2 * vm::kPage, 0, 0, 0, false, PROT_READ | PROT_WRITE) != 0,
          "sub-range: reject oversized remote map past view end");
    check(memobj::map_entry_remote(1, sub_eid, &bad_rem, vm::kPage, 0, 0, vm::kPage, false, PROT_READ | PROT_WRITE) !=
              0,
          "sub-range: reject remote map at offset >= view size");
    uint64_t bad_child_sz = 2 * vm::kPage;
    uint32_t bad_child_port = 0;
    check(memobj::make_entry(&bad_child_sz, 0, PROT_READ | PROT_WRITE, sub_port, &bad_child_port) != 0 &&
              bad_child_port == 0,
          "sub-range: reject child view larger than parent view");
    bad_child_sz = vm::kPage;
    check(memobj::make_entry(&bad_child_sz, vm::kPage, PROT_READ | PROT_WRITE, sub_port, &bad_child_port) != 0 &&
              bad_child_port == 0,
          "sub-range: reject child view at offset >= parent view size");
    bad_child_sz = vm::kPage;
    check(memobj::make_entry(&bad_child_sz, UINT64_MAX - vm::kPage + 1, PROT_READ | PROT_WRITE, sub_port,
                             &bad_child_port) != 0 &&
              bad_child_port == 0,
          "sub-range: reject child view with overflowing offset");
    check(p_peer3[32] == 0x7E, "sub-range: neighboring page 3 unchanged after rejected view ops");

    unmap_backing(rem_va, vm::kPage);
    vm::release(child_va, vm::kPage);
    vm::release(ring2_va, vm::kPage);
    vm::release(ring1_va, vm::kPage);
    vm::release(peer_va, full_len);
    vm::release(src_va, full_len);
    ipc::port_deallocate(child_port);
    ipc::port_deallocate(sub_port);
    ipc::port_deallocate(full_port);
  }

  // 11. Mutable (copy=false) and snapshot (copy=true) PROT_EXEC memory entries:
  //     - make_entry preserves PROT_EXEC on the live source code page while connecting it to
  //       the shared backing when permitted by the host;
  //     - writes through a writable alias after local and remote copy=false PROT_EXEC aliases
  //       are already realized propagate to both executable aliases and the source mapping;
  //     - copy=true PROT_EXEC mappings remain isolated from subsequent writes.
  {
    const uint64_t code_src = 0x400500000ull;
    const uint64_t code_rx  = 0x400510000ull;
    const uint64_t code_rw  = 0x400520000ull;
    const uint64_t code_cp  = 0x400530000ull;
    uint64_t va = code_src;
    check(vm::map_anon(&va, vm::kPage, 0, 0, PROT_READ | PROT_WRITE) == 0,
          "exec entry: allocate source code page");
    // ARM64: mov w0, #21 (0x528002a0); ret (0xd65f03c0)
    auto* src_insn = reinterpret_cast<uint32_t*>(code_src);
    src_insn[0] = 0x528002a0u;
    src_insn[1] = 0xd65f03c0u;
    __builtin___clear_cache(reinterpret_cast<char*>(code_src), reinterpret_cast<char*>(code_src + 8));
    check(mprotect(reinterpret_cast<void*>(code_src), vm::kPage, PROT_READ | PROT_EXEC) == 0,
          "exec entry: mark source page RX");

    using Fn = int (*)();
    uint64_t esz = vm::kPage;
    uint32_t eport = 0;
    int mkr = memobj::make_entry(&esz, code_src, PROT_READ | PROT_WRITE | PROT_EXEC, 0, &eport);
    check((mkr == 0 && eport != 0) || mkr == 2,
          "exec entry: make_entry from RX code page succeeds or reports protection refusal");
    check(reinterpret_cast<Fn>(code_src)() == 21,
          "exec entry: source code page remains executable after make_entry");

    if (mkr == 0) {
      uint64_t eid = 0;
      ipc::kobject_of(eport, &eid);

      uint64_t rx_va = code_rx, rw_va = code_rw, cp_va = code_cp;
      int kr_rx = memobj::map_entry(eid, &rx_va, vm::kPage, 0, 0, 0, /*copy=*/false, PROT_READ | PROT_EXEC);
      int kr_rw = memobj::map_entry(eid, &rw_va, vm::kPage, 0, 0, 0, /*copy=*/false, PROT_READ | PROT_WRITE);
      int kr_cp = memobj::map_entry(eid, &cp_va, vm::kPage, 0, 0, 0, /*copy=*/true, PROT_READ | PROT_EXEC);
      check(kr_rw == 0 && kr_cp == 0 && reinterpret_cast<Fn>(code_cp)() == 21,
            "exec entry: writable shared alias and copy=true PROT_EXEC snapshot map and execute");

      uint64_t rva = 0;
      int kr_rem = memobj::map_entry_remote(1, eid, &rva, vm::kPage, 0, 0, 0, /*copy=*/false, PROT_READ | PROT_EXEC);
      bool rem_realized = (kr_rem == 0 && rva != 0) && memobj::on_remote_fault(rva);

      uint64_t rcp_va = 0;
      int kr_rcp = memobj::map_entry_remote(1, eid, &rcp_va, vm::kPage, 0, 0, 0, /*copy=*/true, PROT_READ | PROT_EXEC);
      bool rcp_realized = (kr_rcp == 0 && rcp_va != 0) && memobj::on_remote_fault(rcp_va);
      check(rcp_realized && reinterpret_cast<Fn>(rcp_va)() == 21,
            "exec entry: remote copy=true PROT_EXEC snapshot realizes and executes initial code");

      if (kr_rx == 0 && rem_realized) {
        check(reinterpret_cast<Fn>(code_rx)() == 21 && reinterpret_cast<Fn>(rva)() == 21,
              "exec entry: local and remote copy=false PROT_EXEC aliases execute initial code");

        // Mutate through writable alias AFTER local/remote copy=false and copy=true aliases are realized:
        // mov w0, #79 (0x528009e0)
        auto* rw_insn = reinterpret_cast<uint32_t*>(code_rw);
        rw_insn[0] = 0x528009e0u;
        __builtin___clear_cache(reinterpret_cast<char*>(code_src), reinterpret_cast<char*>(code_src + 8));
        __builtin___clear_cache(reinterpret_cast<char*>(code_rx), reinterpret_cast<char*>(code_rx + 8));
        __builtin___clear_cache(reinterpret_cast<char*>(rva), reinterpret_cast<char*>(rva + 8));
        __builtin___clear_cache(reinterpret_cast<char*>(rcp_va), reinterpret_cast<char*>(rcp_va + 8));

        check(reinterpret_cast<Fn>(code_src)() == 79 && reinterpret_cast<Fn>(code_rx)() == 79,
              "exec entry: local copy=false PROT_EXEC alias and source observe post-map write");
        check(reinterpret_cast<Fn>(rva)() == 79,
              "exec entry: remote copy=false PROT_EXEC alias observes post-realization write");
        check(reinterpret_cast<Fn>(code_cp)() == 21,
              "exec entry: local copy=true PROT_EXEC snapshot stays isolated from mutable alias write");
        check(reinterpret_cast<Fn>(rcp_va)() == 21,
              "exec entry: remote copy=true PROT_EXEC snapshot stays isolated from mutable alias write");
      } else {
        check(kr_rx == 2 && kr_rem == 2,
              "exec entry: host refusing shared PROT_EXEC reports KERN_PROTECTION_FAILURE locally and remotely");
      }

      if (rcp_va) unmap_backing(rcp_va, vm::kPage);
      if (rva) unmap_backing(rva, vm::kPage);
      if (kr_cp == 0) vm::release(code_cp, vm::kPage);
      if (kr_rw == 0) vm::release(code_rw, vm::kPage);
      if (kr_rx == 0) vm::release(code_rx, vm::kPage);
      ipc::port_deallocate(eport);
    }
    vm::release(code_src, vm::kPage);

    // 11b. Mutable entry created from a non-executable RW source: always succeeds even under
    //      Android SELinux; mapping it with PROT_EXEC must either succeed (and stay isolated on
    //      copy=true, both locally and remotely) or fail up front with KERN_PROTECTION_FAILURE (2)
    //      on copy=false without publishing an unrealizable remote slot.
    const uint64_t rw_src = 0x400540000ull;
    const uint64_t rw_loc_rx = 0x400550000ull;
    const uint64_t rw_loc_cp = 0x400560000ull;
    va = rw_src;
    check(vm::map_anon(&va, vm::kPage, 0, 0, PROT_READ | PROT_WRITE) == 0,
          "exec entry from RW: allocate RW source page");
    auto* rw_src_insn = reinterpret_cast<uint32_t*>(rw_src);
    rw_src_insn[0] = 0x528002a0u;  // mov w0, #21
    rw_src_insn[1] = 0xd65f03c0u;  // ret
    uint64_t rw_esz = vm::kPage;
    uint32_t rw_eport = 0;
    check(memobj::make_entry(&rw_esz, rw_src, PROT_READ | PROT_WRITE, 0, &rw_eport) == 0 && rw_eport != 0,
          "exec entry from RW: make_entry succeeds");
    uint64_t rw_eid = 0;
    ipc::kobject_of(rw_eport, &rw_eid);

    uint64_t loc_cp = rw_loc_cp;
    check(memobj::map_entry(rw_eid, &loc_cp, vm::kPage, 0, 0, 0, /*copy=*/true, PROT_READ | PROT_EXEC) == 0 &&
              reinterpret_cast<Fn>(loc_cp)() == 21,
          "exec entry from RW: local copy=true PROT_EXEC snapshot executes");
    uint64_t rem_cp = 0;
    check(memobj::map_entry_remote(1, rw_eid, &rem_cp, vm::kPage, 0, 0, 0, /*copy=*/true, PROT_READ | PROT_EXEC) == 0 &&
              rem_cp != 0 && memobj::on_remote_fault(rem_cp) && reinterpret_cast<Fn>(rem_cp)() == 21,
          "exec entry from RW: remote copy=true PROT_EXEC snapshot realizes and executes");

    uint64_t loc_rx = rw_loc_rx;
    int kr_loc_rx = memobj::map_entry(rw_eid, &loc_rx, vm::kPage, 0, 0, 0, /*copy=*/false, PROT_READ | PROT_EXEC);
    uint64_t rem_rx = 0;
    int kr_rem_rx =
        memobj::map_entry_remote(1, rw_eid, &rem_rx, vm::kPage, 0, 0, 0, /*copy=*/false, PROT_READ | PROT_EXEC);
    check(kr_loc_rx == kr_rem_rx && (kr_loc_rx == 0 || kr_loc_rx == 2),
          "exec entry from RW: local and remote copy=false PROT_EXEC agree on support or KERN_PROTECTION_FAILURE");
    if (kr_rem_rx == 2) {
      check(rem_rx == 0, "exec entry from RW: refused remote copy=false PROT_EXEC publishes no pending address");
    } else if (kr_rem_rx == 0) {
      check(rem_rx != 0 && memobj::on_remote_fault(rem_rx) && reinterpret_cast<Fn>(rem_rx)() == 21,
            "exec entry from RW: accepted remote copy=false PROT_EXEC realizes and executes");
    }

    const uint64_t rw_loc_rwx = 0x400570000ull;
    uint64_t loc_rwx = rw_loc_rwx;
    int kr_loc_rwx =
        memobj::map_entry(rw_eid, &loc_rwx, vm::kPage, 0, 0, 0, /*copy=*/false, PROT_READ | PROT_WRITE | PROT_EXEC);
    uint64_t rem_rwx = 0;
    int kr_rem_rwx = memobj::map_entry_remote(1, rw_eid, &rem_rwx, vm::kPage, 0, 0, 0, /*copy=*/false,
                                              PROT_READ | PROT_WRITE | PROT_EXEC);
    check(kr_loc_rwx == kr_rem_rwx && (kr_loc_rwx == 0 || kr_loc_rwx == 2),
          "exec entry from RW: local and remote copy=false RWX agree on support or KERN_PROTECTION_FAILURE");
    if (kr_rem_rwx == 2) {
      check(rem_rwx == 0, "exec entry from RW: refused remote copy=false RWX publishes no pending address");
    } else if (kr_rem_rwx == 0) {
      check(rem_rwx != 0 && memobj::on_remote_fault(rem_rwx) && reinterpret_cast<Fn>(rem_rwx)() == 21,
            "exec entry from RW: accepted remote copy=false RWX realizes and executes");
    }
    if (rem_rwx) unmap_backing(rem_rwx, vm::kPage);
    if (kr_loc_rwx == 0) vm::release(rw_loc_rwx, vm::kPage);

    // Concurrent first-access race on a 4-page mutable copy=true PROT_EXEC remote mapping:
    // verifies target pages stay inaccessible until atomic mremap finishes populating all pages.
    {
      bool exec_race_ok = true;
      for (int iter = 0; iter < 32; ++iter) {
        const uint64_t msrc = 0x4005c0000ull;
        uint64_t mva = msrc;
        if (vm::map_anon(&mva, 4 * vm::kPage, 0, 0, PROT_READ | PROT_WRITE) != 0)
          fatal("map_anon 4page exec race failed");
        const uint8_t tag = static_cast<uint8_t>(0x90 + (iter & 0x3f));
        for (int p = 0; p < 4; ++p)
          memset(reinterpret_cast<void*>(msrc + p * vm::kPage), tag + p, vm::kPage);
        uint64_t msz = 4 * vm::kPage;
        uint32_t mport = 0;
        if (memobj::make_entry(&msz, msrc, PROT_READ | PROT_WRITE, 0, &mport) != 0)
          fatal("make_entry 4page mutable exec race failed");
        uint64_t meid = 0;
        ipc::kobject_of(mport, &meid);
        uint64_t rcp4 = 0;
        if (memobj::map_entry_remote(1, meid, &rcp4, 4 * vm::kPage, 0, 0, 0, /*copy=*/true,
                                     PROT_READ | PROT_EXEC) != 0 ||
            rcp4 == 0)
          fatal("map_entry_remote 4page copy=true PROT_EXEC failed");
        std::atomic<int> ready{0};
        std::atomic<bool> go{false};
        RaceArgs a1{rcp4, tag, &ready, &go, false};
        RaceArgs a2{rcp4 + 3 * vm::kPage, static_cast<uint8_t>(tag + 3), &ready, &go, false};
        pthread_t t1, t2;
        pthread_create(&t1, nullptr, race_reader_thread, &a1);
        pthread_create(&t2, nullptr, race_reader_thread, &a2);
        while (ready.load(std::memory_order_acquire) < 2) {}
        go.store(true, std::memory_order_release);
        pthread_join(t1, nullptr);
        pthread_join(t2, nullptr);
        if (!a1.ok || !a2.ok) exec_race_ok = false;
        unmap_backing(rcp4, 4 * vm::kPage);
        ipc::port_deallocate(mport);
        vm::release(msrc, 4 * vm::kPage);
      }
      check(exec_race_ok, "32x concurrent two-thread first-access race on mutable copy=true PROT_EXEC remote map");
    }

    // Mutate RW source after snapshots are realized and verify both local and remote copy=true stay at 21.
    rw_src_insn[0] = 0x528009e0u;  // mov w0, #79
    __builtin___clear_cache(reinterpret_cast<char*>(loc_cp), reinterpret_cast<char*>(loc_cp + 8));
    __builtin___clear_cache(reinterpret_cast<char*>(rem_cp), reinterpret_cast<char*>(rem_cp + 8));
    check(reinterpret_cast<Fn>(loc_cp)() == 21 && reinterpret_cast<Fn>(rem_cp)() == 21,
          "exec entry from RW: local and remote copy=true PROT_EXEC snapshots remain isolated after RW write");
    if (kr_loc_rx == 0 && kr_rem_rx == 0) {
      __builtin___clear_cache(reinterpret_cast<char*>(loc_rx), reinterpret_cast<char*>(loc_rx + 8));
      __builtin___clear_cache(reinterpret_cast<char*>(rem_rx), reinterpret_cast<char*>(rem_rx + 8));
      check(reinterpret_cast<Fn>(loc_rx)() == 79 && reinterpret_cast<Fn>(rem_rx)() == 79,
            "exec entry from RW: local and remote copy=false PROT_EXEC aliases observe RW write");
    }

    if (rem_rx) unmap_backing(rem_rx, vm::kPage);
    if (kr_loc_rx == 0) vm::release(rw_loc_rx, vm::kPage);
    if (rem_cp) unmap_backing(rem_cp, vm::kPage);
    vm::release(rw_loc_cp, vm::kPage);
    ipc::port_deallocate(rw_eport);
    vm::release(rw_src, vm::kPage);

    // 11c. Multi-VMA make_entry ([page 0: RX, page 1: RW] and [page 0: RX, page 1: unmapped]):
    //      - spanning RX + RW preserves PROT_EXEC on page 0 and PROT_WRITE on page 1 (or fails
    //        cleanly with KERN_PROTECTION_FAILURE under SELinux without mutating either page);
    //      - spanning RX + unmapped fails with KERN_INVALID_ADDRESS without mutating page 0.
    const uint64_t mix_base = 0x400580000ull;
    const uint64_t mix_peer = 0x4005a0000ull;
    va = mix_base;
    check(vm::map_anon(&va, 2 * vm::kPage, 0, 0, PROT_READ | PROT_WRITE) == 0,
          "multi-VMA make_entry: allocate two-page region");
    auto* mix_code = reinterpret_cast<uint32_t*>(mix_base);
    auto* mix_data = reinterpret_cast<volatile uint32_t*>(mix_base + vm::kPage);
    mix_code[0] = 0x528002a0u;  // mov w0, #21
    mix_code[1] = 0xd65f03c0u;  // ret
    mix_data[0] = 0x12345678u;
    __builtin___clear_cache(reinterpret_cast<char*>(mix_base), reinterpret_cast<char*>(mix_base + 8));
    check(mprotect(reinterpret_cast<void*>(mix_base), vm::kPage, PROT_READ | PROT_EXEC) == 0,
          "multi-VMA make_entry: mark page 0 RX while page 1 stays RW");

    uint64_t mix_sz = 2 * vm::kPage;
    uint32_t mix_port = 0;
    int mix_kr = memobj::make_entry(&mix_sz, mix_base, PROT_READ | PROT_WRITE | PROT_EXEC, 0, &mix_port);
    check((mix_kr == 0 && mix_port != 0) || (mix_kr == 2 && mix_port == 0),
          "multi-VMA make_entry: succeeds or refuses cleanly under SELinux");
    mix_data[0] = 0x55aa55aau;
    check(reinterpret_cast<Fn>(mix_base)() == 21 && mix_data[0] == 0x55aa55aau,
          "multi-VMA make_entry: page 0 stays executable and page 1 stays writable");
    if (mix_kr == 0) {
      uint64_t mix_eid = 0;
      ipc::kobject_of(mix_port, &mix_eid);
      uint64_t mp = mix_peer;
      check(memobj::map_entry(mix_eid, &mp, 2 * vm::kPage, 0, 0, 0, /*copy=*/false, PROT_READ | PROT_WRITE) == 0,
            "multi-VMA make_entry: map two-page entry RW in peer");
      auto* peer_code = reinterpret_cast<uint32_t*>(mp);
      auto* peer_data = reinterpret_cast<volatile uint32_t*>(mp + vm::kPage);
      check(peer_data[0] == 0x55aa55aau, "multi-VMA make_entry: peer observes owner's write on page 1");
      peer_code[0] = 0x528009e0u;  // mov w0, #79
      peer_data[1] = 0xdeadbeefu;
      __builtin___clear_cache(reinterpret_cast<char*>(mix_base), reinterpret_cast<char*>(mix_base + 8));
      check(reinterpret_cast<Fn>(mix_base)() == 79 && mix_data[1] == 0xdeadbeefu,
            "multi-VMA make_entry: owner observes peer's writes on both RX page 0 and RW page 1");
      vm::release(mp, 2 * vm::kPage);
      ipc::port_deallocate(mix_port);
    }

    // Release page 1 so [mix_base, mix_base + 2*kPage) spans [RX, free/unmapped].
    vm::release(mix_base + vm::kPage, vm::kPage);
    uint64_t hole_sz = 2 * vm::kPage;
    uint32_t hole_port = 0;
    int hole_kr = memobj::make_entry(&hole_sz, mix_base, PROT_READ | PROT_WRITE, 0, &hole_port);
    check(hole_kr == 1 && hole_port == 0,
          "multi-VMA make_entry: spanning unmapped second page returns KERN_INVALID_ADDRESS");
    check(reinterpret_cast<Fn>(mix_base)() == (mix_kr == 0 ? 79 : 21),
          "multi-VMA make_entry: failed multi-VMA call leaves page 0 intact and executable");
    vm::release(mix_base, vm::kPage);
  }

  // 12. Cached host_region snapshot walks & immediate invalidation on protect / unmap / CoW fault.
  {
    constexpr int kBlocks = 128;
    const uint64_t base = 0x400600000ull;
    const uint64_t stride = 2 * vm::kPage;  // leave a 1-page PROT_NONE gap between blocks
    for (int i = 0; i < kBlocks; ++i) {
      uint64_t va = base + static_cast<uint64_t>(i) * stride;
      int prot = (i & 1) ? (PROT_READ | PROT_WRITE) : PROT_READ;
      vm::map_anon(&va, vm::kPage, 0, 0, prot);
    }

    int walked = 0;
    bool walk_ok = true;
    uint64_t cur = base;
    while (cur < base + static_cast<uint64_t>(kBlocks) * stride) {
      memobj::Region reg{};
      if (!memobj::region(cur, &reg) || reg.lo >= base + static_cast<uint64_t>(kBlocks) * stride) break;
      int idx = static_cast<int>((reg.lo - base) / stride);
      int want_prot = (idx & 1) ? (PROT_READ | PROT_WRITE) : PROT_READ;
      if (idx != walked || reg.lo != base + static_cast<uint64_t>(idx) * stride ||
          reg.hi != reg.lo + vm::kPage || reg.prot != want_prot) {
        walk_ok = false;
        break;
      }
      ++walked;
      cur = reg.hi;
    }
    check(walk_ok && walked == kBlocks, "region snapshot: full walk across 128 separated VMAs");

    // Mutate protection on an interior block and verify immediate cache invalidation.
    const uint64_t mid = base + 37 * stride;
    memobj::on_protect(mid, vm::kPage, PROT_READ);
    mprotect(reinterpret_cast<void*>(mid), vm::kPage, PROT_READ);
    memobj::bump_maps_gen();
    memobj::Region r_mid{};
    check(memobj::region(mid, &r_mid) && r_mid.lo == mid && r_mid.prot == PROT_READ,
          "region snapshot: mprotect invalidates cached VMA permissions immediately");

    // Release an interior block and verify region(mid) advances to the next block (38).
    vm::release(mid, vm::kPage);
    check(memobj::region(mid, &r_mid) && r_mid.lo == base + 38 * stride,
          "region snapshot: release invalidates cached VMA immediately");

    for (int i = 0; i < kBlocks; ++i) {
      if (i != 37) vm::release(base + static_cast<uint64_t>(i) * stride, vm::kPage);
    }

    // Two-thread copied remap invalidation: a reader refreshing its snapshot across remap(copy=true)
    // must observe the final destination mapping and protection once remap returns.
    const uint64_t rsrc = 0x400700000ull, rdst = 0x400710000ull;
    uint64_t sva = rsrc;
    vm::map_anon(&sva, vm::kPage, 0, 0, PROT_READ | PROT_WRITE);
    *reinterpret_cast<volatile uint32_t*>(rsrc) = 0x12345678u;
    mprotect(reinterpret_cast<void*>(rsrc), vm::kPage, PROT_READ);
    memobj::on_protect(rsrc, vm::kPage, PROT_READ);

    struct RemapSync {
      pthread_barrier_t bar;
      uint64_t dst;
      bool ok;
    } rs{};
    pthread_barrier_init(&rs.bar, nullptr, 2);
    rs.dst = rdst;
    rs.ok = false;

    pthread_t reader_th;
    pthread_create(
        &reader_th, nullptr,
        +[](void* arg) -> void* {
          auto* s = static_cast<RemapSync*>(arg);
          memobj::Region warm{};
          (void)memobj::region(s->dst, &warm);
          pthread_barrier_wait(&s->bar);
          // Spin-query while remap runs; once barrier 2 finishes, final query must match PROT_READ.
          for (int k = 0; k < 200; ++k) {
            memobj::Region tmp{};
            (void)memobj::region(s->dst, &tmp);
          }
          pthread_barrier_wait(&s->bar);
          memobj::Region fin{};
          s->ok = memobj::region(s->dst, &fin) && fin.lo == s->dst && fin.prot == PROT_READ;
          return nullptr;
        },
        &rs);

    pthread_barrier_wait(&rs.bar);
    uint64_t out_dst = rdst;
    int cur_p = 0, max_p = 0;
    int rkr = memobj::remap(&out_dst, vm::kPage, 0, 0, rsrc, /*copy=*/true, &cur_p, &max_p);
    pthread_barrier_wait(&rs.bar);
    pthread_join(reader_th, nullptr);
    pthread_barrier_destroy(&rs.bar);

    check(rkr == 0 && out_dst == rdst && cur_p == PROT_READ && rs.ok,
          "region snapshot: concurrent reader sees final protection after copied remap");
    vm::release(rdst, vm::kPage);
    vm::release(rsrc, vm::kPage);
  }

  // Unaligned copies stage the bytes even when the range is large enough for a snapshot.
  {
    constexpr uint64_t base = 0x401000000ull;
    constexpr size_t span = 1 << 20;
    if (mmap(reinterpret_cast<void*>(base), 4 * span, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED)
      fatal("mmap copy buffers failed");
    pthread_barrier_t start;
    pthread_barrier_init(&start, nullptr, 2);
    struct Copy {
      uint64_t src;
      pthread_barrier_t* start;
      bool ok = true;
    } copies[] = {{base + 1, &start}, {base + 2 * span + 1, &start}};
    auto run = +[](void* arg) -> void* {
      auto& c = *static_cast<Copy*>(arg);
      const uint64_t dst = c.src + span;
      for (int i = 0; i < 32; ++i) {
        size_t len = (i % 4 == 3 ? 640 : 288) << 10;
        memset(reinterpret_cast<void*>(c.src), (c.src - base) / span + 4 * i, len);
        pthread_barrier_wait(c.start);
        if (memobj::vm_copy(c.src, len, dst) ||
            memcmp(reinterpret_cast<void*>(c.src), reinterpret_cast<void*>(dst), len)) c.ok = false;
      }
      return nullptr;
    };
    pthread_t peer;
    if (pthread_create(&peer, nullptr, run, &copies[1])) fatal("copy thread failed");
    run(&copies[0]);
    pthread_join(peer, nullptr);
    pthread_barrier_destroy(&start);
    check(copies[0].ok && copies[1].ok, "concurrent vm_copy calls keep staged bytes independent");
    vm::release(base, 4 * span);
  }

  // Protection splits keep the same immutable bytes: reuse them without changing either
  // source protection, and keep subsequent source writes isolated from both destinations.
  {
    constexpr uint64_t src = 0x402000000ull;
    constexpr uint64_t dst1 = 0x402100000ull;
    constexpr uint64_t dst2 = 0x402200000ull;
    constexpr size_t len = 128 * 1024;
    if (mmap(reinterpret_cast<void*>(src), len, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED ||
        mmap(reinterpret_cast<void*>(dst1), len, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED ||
        mmap(reinterpret_cast<void*>(dst2), len, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED)
      fatal("mmap cow_ro vm_copy buffers failed");
    memset(reinterpret_cast<void*>(src), 0x42, len);
    check(memobj::vm_copy(src, len, dst1) == 0, "first CoW vm_copy succeeds");
    uint64_t entry_size = len, first_id = 0;
    uint32_t first_port = 0;
    if (memobj::make_entry(&entry_size, dst1, PROT_READ | 0x200000u, 0, &first_port) ||
        ipc::kobject_of(first_port, &first_id) != mig::Kobj::kMemEntry)
      fatal("name first split snapshot failed");
    // Split src's logical protection so the second copy misses find_local_covering while src stays
    // host PROT_READ across the full range.
    memobj::on_protect(src + len / 2, len / 2, PROT_READ);
    check(memobj::vm_copy(src, len, dst2) == 0, "second CoW vm_copy across mixed protection succeeds");
    entry_size = len;
    uint64_t second_id = 0;
    uint32_t second_port = 0;
    if (memobj::make_entry(&entry_size, dst2, PROT_READ | 0x200000u, 0, &second_port) ||
        ipc::kobject_of(second_port, &second_id) != mig::Kobj::kMemEntry)
      fatal("name second split snapshot failed");
    check(second_id == first_id, "split CoW vm_copy reuses the immutable backing");
    ipc::port_deallocate(first_port);
    ipc::port_deallocate(second_port);
    auto* psrc_rw = reinterpret_cast<volatile uint8_t*>(src);
    auto* psrc_ro = reinterpret_cast<volatile uint8_t*>(src + len / 2);
    auto* pdst1 = reinterpret_cast<volatile uint8_t*>(dst1);
    auto* pdst2 = reinterpret_cast<volatile uint8_t*>(dst2);
    *psrc_rw = 0x99;
    check(*psrc_rw == 0x99 && *pdst1 == 0x42 && *pdst2 == 0x42,
          "writable half remains writable and snapshots remain isolated");
    g_jmp_armed = 1;
    bool ro_faulted = false;
    if (sigsetjmp(g_jmp, 1) == 0) {
      *psrc_ro = 0x77;
    } else {
      ro_faulted = true;
    }
    g_jmp_armed = 0;
    check(ro_faulted && *psrc_ro == 0x42,
          "explicitly read-only half still rejects writes after second CoW vm_copy");
    vm::release(src, len);
    vm::release(dst1, len);
    vm::release(dst2, len);
  }

  // Naming a copy of the same immutable object after a protection split must not
  // recopy it or replace the source's distinct logical protections with host READ.
  {
    constexpr uint64_t src = 0x402000000ull, len = 128 * 1024;
    if (mmap(reinterpret_cast<void*>(src), len, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED)
      fatal("mmap split entry source failed");
    memset(reinterpret_cast<void*>(src), 0x53, len);
    uint64_t size = len, first_id = 0, second_id = 0;
    uint32_t first = 0, second = 0;
    if (memobj::make_entry(&size, src, PROT_READ | PROT_WRITE | 0x200000u, 0, &first) ||
        ipc::kobject_of(first, &first_id) != mig::Kobj::kMemEntry)
      fatal("create split entry source failed");
    memobj::on_protect(src + len / 2, len / 2, PROT_READ);
    size = len;
    if (memobj::make_entry(&size, src, PROT_READ | 0x200000u, 0, &second) ||
        ipc::kobject_of(second, &second_id) != mig::Kobj::kMemEntry)
      fatal("repeat split entry failed");
    check(first_id == second_id, "split VM_COPY entry reuses the immutable backing");
    check((memobj::logical_prot(src, PROT_READ) & PROT_WRITE) &&
              memobj::logical_prot(src + len / 2, PROT_READ) == PROT_READ,
          "split VM_COPY entry retains both source protections");
    vm::release(src, len);
    ipc::port_deallocate(first);
    ipc::port_deallocate(second);
  }

  // A sub-range can start inside a later table slot after repeated protection splits.
  // Preserve its nonzero file offset for both copying and naming a memory entry.
  {
    constexpr uint64_t src = 0x402000000ull, dst = 0x402100000ull, peer = 0x402200000ull;
    constexpr uint64_t len = 128 * 1024, off = 2 * vm::kPage, span = 4 * vm::kPage;
    if (mmap(reinterpret_cast<void*>(src), len, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED ||
        mmap(reinterpret_cast<void*>(dst), span, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED)
      fatal("map snapshot sub-range failed");
    for (uint64_t at = 0; at < len; at += vm::kPage)
      memset(reinterpret_cast<void*>(src + at), 0x30 + at / vm::kPage, vm::kPage);
    uint64_t size = len, id = 0;
    uint32_t first = 0, sub = 0;
    if (memobj::make_entry(&size, src, PROT_READ | 0x200000u, 0, &first) ||
        ipc::kobject_of(first, &id) != mig::Kobj::kMemEntry)
      fatal("name snapshot sub-range root failed");
    // Splitting the earlier range second exercises swap-on-erase table ordering.
    memobj::on_protect(src + 5 * vm::kPage, vm::kPage, PROT_READ);
    memobj::on_protect(src + 3 * vm::kPage, vm::kPage, PROT_READ);
    check(memobj::vm_copy(src + off, span, dst) == 0 && maps_snapshot(dst, id, off) &&
              memcmp(reinterpret_cast<void*>(src + off), reinterpret_cast<void*>(dst), span) == 0,
          "split snapshot sub-range vm_copy keeps its file offset");
    size = span;
    uint64_t sub_id = 0, mapped = peer;
    if (memobj::make_entry(&size, src + off, PROT_READ | 0x200000u, 0, &sub) ||
        ipc::kobject_of(sub, &sub_id) != mig::Kobj::kMemEntry)
      fatal("name snapshot sub-range failed");
    check(memobj::map_entry(sub_id, &mapped, span, 0, 0, 0, true, PROT_READ) == 0 && maps_snapshot(peer, id, off) &&
              memcmp(reinterpret_cast<void*>(src + off), reinterpret_cast<void*>(peer), span) == 0,
          "split snapshot sub-range entry keeps its file offset");
    vm::release(src, len);
    vm::release(dst, span);
    vm::release(peer, span);
    ipc::port_deallocate(first);
    ipc::port_deallocate(sub);
  }

  // Reject partial coverage, another object, discontinuous offsets, dirty bytes and
  // mutable aliases. Exercise the public copy and entry paths, not an artificial table.
  for (bool entry : {false, true}) {
    for (int variant = 0; variant < 5; ++variant) {
      constexpr uint64_t src = 0x402000000ull, aux = 0x402100000ull, dst = 0x402200000ull;
      constexpr uint64_t len = 128 * 1024, half = len / 2;
      for (uint64_t addr : {src, aux, dst})
        if (mmap(reinterpret_cast<void*>(addr), len, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED)
          fatal("map snapshot rejection fixture failed");
      for (uint64_t at = 0; at < len; at += vm::kPage)
        memset(reinterpret_cast<void*>(src + at), 0x40 + at / vm::kPage, vm::kPage);
      uint64_t size = len, root_id = 0, aux_id = 0;
      uint32_t root = 0, other = 0, result = 0;
      if (memobj::make_entry(&size, src, PROT_READ | 0x200000u, 0, &root) ||
          ipc::kobject_of(root, &root_id) != mig::Kobj::kMemEntry)
        fatal("name snapshot rejection root failed");
      if (variant == 0) {
        vm::release(src + half, vm::kPage);
        if (mmap(reinterpret_cast<void*>(src + half), vm::kPage, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED)
          fatal("replace snapshot tracking gap failed");
        memset(reinterpret_cast<void*>(src + half), 0x8a, vm::kPage);
      } else if (variant == 1 || variant == 4) {
        memset(reinterpret_cast<void*>(aux), 0x27, len);
        size = len;
        const uint32_t permission = PROT_READ | (variant == 1 ? 0x200000u : 0);
        if (memobj::make_entry(&size, aux, permission, 0, &other) ||
            ipc::kobject_of(other, &aux_id) != mig::Kobj::kMemEntry)
          fatal("name alternate snapshot object failed");
        uint64_t at = src + half;
        if (memobj::map_entry(aux_id, &at, half, 0, 0, 0, variant == 1,
                              PROT_READ | PROT_WRITE))
          fatal("map alternate snapshot object failed");
      } else if (variant == 2) {
        uint64_t at = src + half;
        if (memobj::map_entry(root_id, &at, half, 0, 0, 0, true, PROT_READ | PROT_WRITE))
          fatal("map discontinuous snapshot offset failed");
      } else {
        memobj::on_protect(src + half, half, PROT_READ);
        *reinterpret_cast<volatile uint8_t*>(src) = 0x99;
      }
      size = len;
      if (!entry && memobj::vm_copy(src, len, dst)) fatal("copy rejected snapshot span failed");
      uint64_t result_id = 0;
      if (memobj::make_entry(&size, entry ? src : dst, PROT_READ | 0x200000u, 0, &result) ||
          ipc::kobject_of(result, &result_id) != mig::Kobj::kMemEntry)
        fatal("name copied snapshot span failed");
      if (entry) {
        uint64_t at = dst;
        if (memobj::map_entry(result_id, &at, len, 0, 0, 0, true, PROT_READ))
          fatal("map copied snapshot span failed");
      }
      const char* cases[] = {"tracking gap", "different backing", "discontinuous offset", "dirty half", "mutable half"};
      char label[128];
      snprintf(label, sizeof label, "split %s rejects %s and copies current bytes",
               entry ? "entry" : "vm_copy", cases[variant]);
      check(result_id != root_id && result_id != aux_id &&
                memcmp(reinterpret_cast<void*>(src), reinterpret_cast<void*>(dst), len) == 0, label);
      for (uint64_t addr : {src, aux, dst}) vm::release(addr, len);
      ipc::port_deallocate(root);
      ipc::port_deallocate(other);
      ipc::port_deallocate(result);
    }
  }

  // Mapping-handoff coordinated with collection: if collect_unlocked() snapshots a zero-port
  // backing, then misses both owner and peer mappings during its unlocked /proc scan while a
  // concurrent handoff reacquires and maps the backing, generation invalidation + FilePin must
  // keep the backing registered and reopenable.
  {
    constexpr size_t len = 2 * vm::kPage;
    uint64_t owner_va = 0x402300000ull;
    uint32_t entry_port = 0;
    uint64_t made_size = len;
    if (mmap(reinterpret_cast<void*>(owner_va), len, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED)
      fatal("mmap handoff buffer failed");
    memset(reinterpret_cast<void*>(owner_va), 0x5a, len);
    check(memobj::make_entry(&made_size, owner_va, PROT_READ | PROT_WRITE, 0, &entry_port) == 0 &&
              entry_port != 0,
          "handoff: make_entry succeeds");
    uint64_t eid = 0;
    ipc::kobject_of(entry_port, &eid);
    char backing_path[path::kMax + 64];
    snprintf(backing_path, sizeof backing_path, "%s/mem-%llu", path::shm_dir(),
             static_cast<unsigned long long>(eid));
    struct stat st_before {};
    check(stat(backing_path, &st_before) == 0, "handoff: original backing file exists");
    // Drop the entry port so eid is a zero-port collection candidate while owner_va stays mapped.
    memobj::port_gone(eid);

    static pthread_mutex_t hook_mu = PTHREAD_MUTEX_INITIALIZER;
    static pthread_cond_t hook_cv = PTHREAD_COND_INITIALIZER;
    static bool hook_entered = false;
    static bool hook_release = false;
    static bool worker_done = false;
    static std::atomic<int> hook_calls{0};
    pthread_mutex_lock(&hook_mu);
    hook_entered = false;
    hook_release = false;
    worker_done = false;
    pthread_mutex_unlock(&hook_mu);
    hook_calls.store(0, std::memory_order_relaxed);
    proc::g_host_pids_hook = [](int32_t*, int) -> int {
      if (hook_calls.fetch_add(1, std::memory_order_acq_rel) == 0) {
        pthread_mutex_lock(&hook_mu);
        hook_entered = true;
        pthread_cond_broadcast(&hook_cv);
        while (!hook_release) pthread_cond_wait(&hook_cv, &hook_mu);
        pthread_mutex_unlock(&hook_mu);
      }
      // Return 0 pids so the collector misses both owner_va and peer_va mappings.
      return 0;
    };

    // Launch a collector thread that allocates until it hits the collection threshold and pauses
    // inside scan_mapped_entries().
    pthread_t col_th;
    auto col_fn = +[](void*) -> void* {
      std::vector<uint64_t> tmp_eids;
      for (int i = 0; i < 2500 && hook_calls.load(std::memory_order_acquire) == 0; ++i) {
        uint64_t tsz = vm::kPage;
        uint32_t tport = 0;
        uint64_t tva = 0x402600000ull;
        if (mmap(reinterpret_cast<void*>(tva), tsz, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != MAP_FAILED) {
          if (memobj::make_entry(&tsz, tva, PROT_READ | PROT_WRITE, 0, &tport) == 0 && tport != 0) {
            uint64_t teid = 0;
            ipc::kobject_of(tport, &teid);
            tmp_eids.push_back(teid);
          }
          vm::release(tva, tsz);
        }
      }
      for (uint64_t teid : tmp_eids) memobj::port_gone(teid);
      pthread_mutex_lock(&hook_mu);
      worker_done = true;
      pthread_cond_broadcast(&hook_cv);
      pthread_mutex_unlock(&hook_mu);
      return nullptr;
    };
    check(pthread_create(&col_th, nullptr, col_fn, nullptr) == 0,
          "handoff: collector thread created");
    pthread_mutex_lock(&hook_mu);
    while (!hook_entered && !worker_done) pthread_cond_wait(&hook_cv, &hook_mu);
    const bool reached_hook = hook_entered;
    pthread_mutex_unlock(&hook_mu);
    check(reached_hook, "handoff: collector reached scan_mapped_entries hook");

    uint64_t peer_va = 0x402400000ull;
    if (reached_hook) {
      // Collector has now snapshotted eid as a zero-port candidate. Perform the handoff now.
      uint32_t re_port = 0;
      made_size = len;
      check(memobj::make_entry(&made_size, owner_va, PROT_READ | PROT_WRITE, 0, &re_port) == 0 &&
                re_port != 0,
            "handoff: reacquire backing via make_entry during collection succeeds");
      uint64_t re_eid = 0;
      ipc::kobject_of(re_port, &re_eid);
      check(re_eid == eid, "handoff: make_entry(owner_va) reacquired original eid");
      check(memobj::map_entry(re_eid, &peer_va, len, 0, 0, 0, false, PROT_READ | PROT_WRITE) == 0,
            "handoff: map_entry succeeds on reacquired backing");
      memobj::port_gone(re_eid);
      vm::release(owner_va, len);

      // Let the collector finish its scan (with 0 mapped pids) and attempt reclamation.
      pthread_mutex_lock(&hook_mu);
      hook_release = true;
      pthread_cond_broadcast(&hook_cv);
      pthread_mutex_unlock(&hook_mu);
    } else {
      vm::release(owner_va, len);
    }
    pthread_join(col_th, nullptr);
    proc::g_host_pids_hook = nullptr;

    struct stat st_after {};
    check(stat(backing_path, &st_after) == 0 && st_after.st_dev == st_before.st_dev &&
              st_after.st_ino == st_before.st_ino,
          "handoff: original backing file inode survived missed-map collection");

    // Verify eid stayed registered and its backing file can still be reopened via peer_va.
    uint32_t reopen_port = 0;
    uint64_t reopen_size = len;
    check(memobj::make_entry(&reopen_size, peer_va, PROT_READ | PROT_WRITE, 0, &reopen_port) == 0 &&
              reopen_port != 0,
          "handoff: backing remains registered and reopenable after missed-map collection");
    uint64_t reopen_eid = 0;
    ipc::kobject_of(reopen_port, &reopen_eid);
    check(reopen_eid == eid, "handoff: reopen via peer_va returned original eid");
    uint64_t peer2_va = 0x402700000ull;
    check(memobj::map_entry(reopen_eid, &peer2_va, len, 0, 0, 0, false, PROT_READ | PROT_WRITE) == 0,
          "handoff: reopened backing maps cleanly after collection");
    check(*reinterpret_cast<volatile uint8_t*>(peer2_va) == 0x5a,
          "handoff: reopened mapping preserves original backing data");
    memobj::port_gone(reopen_eid);
    vm::release(peer_va, len);
    vm::release(peer2_va, len);
  }

  // Sub-page private file tail coalescing preserves 16 KiB guest page boundaries in VM queries.
  {
    const uint64_t base = 0x32d678000ull;
    // Case 1: 8 KiB file mapped 32 KiB -> split into [0,8K) + [8K,16K) anon + [16K,32K) same file.
    std::vector<memobj::Region> split3 = {
        {base, base + 0x2000, 0, PROT_READ, false, 1, 100},
        {base + 0x2000, base + 0x4000, 0, PROT_READ, false, 0, 0},
        {base + 0x4000, base + 0x8000, 0x4000, PROT_READ, false, 1, 100},
    };
    memobj::coalesce_subpage_tails(split3);
    check(split3.size() == 1 && split3[0].lo == base && split3[0].hi == base + 0x8000 &&
              split3[0].offset == 0 && split3[0].prot == PROT_READ && !split3[0].shared,
          "coalesce_subpage_tails: 3-VMA split rejoins into one 32 KiB region with offset 0");

    // Case 2: adjacent distinct files A (8 KiB mapped 16 KiB) and B (24 KiB mapped at offset 16 KiB)
    // with matching protection and contiguous offset must NOT merge across different inodes.
    std::vector<memobj::Region> distinct_files = {
        {base, base + 0x2000, 0, PROT_READ, false, 1, 100},
        {base + 0x2000, base + 0x4000, 0, PROT_READ, false, 0, 0},
        {base + 0x4000, base + 0x6000, 0x4000, PROT_READ, false, 1, 200},
        {base + 0x6000, base + 0x8000, 0, PROT_READ, false, 0, 0},
    };
    memobj::coalesce_subpage_tails(distinct_files);
    check(distinct_files.size() == 2 && distinct_files[0].lo == base &&
              distinct_files[0].hi == base + 0x4000 && distinct_files[0].inode == 100 &&
              distinct_files[1].lo == base + 0x4000 && distinct_files[1].hi == base + 0x8000 &&
              distinct_files[1].offset == 0x4000 && distinct_files[1].inode == 200,
          "coalesce_subpage_tails: distinct adjacent files stay separate guest-aligned regions");

    // Case 2b: two adjacent partial mappings of the SAME file (e.g. 8 KiB mapped 16 KiB, grown
    // to 24 KiB, then mapped +16 KiB..+32 KiB) must coalesce each partial page with its own tail
    // rather than absorbing the second 8 KiB prefix and leaving its tail orphaned at +24 KiB.
    std::vector<memobj::Region> same_inode_two_partials = {
        {base, base + 0x2000, 0, PROT_READ, false, 1, 100},
        {base + 0x2000, base + 0x4000, 0, PROT_READ, false, 0, 0},
        {base + 0x4000, base + 0x6000, 0x4000, PROT_READ, false, 1, 100},
        {base + 0x6000, base + 0x8000, 0, PROT_READ, false, 0, 0},
    };
    memobj::coalesce_subpage_tails(same_inode_two_partials);
    check(same_inode_two_partials.size() == 2 && same_inode_two_partials[0].lo == base &&
              same_inode_two_partials[0].hi == base + 0x4000 &&
              same_inode_two_partials[1].lo == base + 0x4000 &&
              same_inode_two_partials[1].hi == base + 0x8000 &&
              same_inode_two_partials[1].offset == 0x4000,
          "coalesce_subpage_tails: same-inode adjacent partial mappings keep 16 KiB boundaries");

    // Case 3: 8 KiB file with a separate anonymous guard page at +16 KiB that Linux merged with
    // the [8K,16K) anonymous tail into [8K,32K).
    std::vector<memobj::Region> merged_guard = {
        {base, base + 0x2000, 0x8000, PROT_READ, false, 1, 100},
        {base + 0x2000, base + 0x8000, 0, PROT_READ, false, 0, 0},
    };
    memobj::coalesce_subpage_tails(merged_guard);
    check(merged_guard.size() == 2 && merged_guard[0].lo == base &&
              merged_guard[0].hi == base + 0x4000 && merged_guard[0].offset == 0x8000 &&
              merged_guard[1].lo == base + 0x4000 && merged_guard[1].hi == base + 0x8000 &&
              merged_guard[1].offset == 0,
          "coalesce_subpage_tails: preserves 16 KiB boundary when tail merges with guard page");

    // Case 4: live 4 KiB host mapping queried via memobj::region() and cross-task region_from_maps_fd()
    // returns identical guest-aligned regions regardless of query order (+16 KiB first vs base first).
    const long hpage_raw = sysconf(_SC_PAGESIZE);
    const uint64_t host_page = hpage_raw > 0 ? static_cast<uint64_t>(hpage_raw) : 4096ull;
    if (host_page < vm::kPage) {
      char path[] = "/data/local/tmp/idroid-memobj-tail.XXXXXX";
      int fd = mkstemp(path);
      if (fd < 0) {
        char fallback[] = "/tmp/idroid-memobj-tail.XXXXXX";
        fd = mkstemp(fallback);
        if (fd >= 0) unlink(fallback);
      } else {
        unlink(path);
      }
      check(fd >= 0, "region tail: created temporary 8 KiB file");
      if (fd >= 0) {
        uint8_t zeros[8192] = {};
        check(write(fd, zeros, sizeof zeros) == static_cast<ssize_t>(sizeof zeros),
              "region tail: wrote 8 KiB file");
        const uint64_t va = 0x402800000ull;
        const size_t map_len = 3 * vm::kPage;  // 48 KiB: 8K file + 8K anon tail + 32K remainder
        void* m = mmap(reinterpret_cast<void*>(va), map_len, PROT_READ,
                       MAP_PRIVATE | MAP_FIXED, fd, 0);
        check(m == reinterpret_cast<void*>(va), "region tail: mapped 48 KiB file");
        const vm::Range tail = vm::private_file_tail(sizeof zeros, map_len, host_page);
        void* ov = mmap(reinterpret_cast<void*>(va + tail.lo),
                        static_cast<size_t>(tail.hi - tail.lo), PROT_READ,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        check(ov == reinterpret_cast<void*>(va + tail.lo), "region tail: installed zero tail");

        // Query +32 KiB FIRST (deep inside the file remainder) after bumping maps_gen.
        memobj::bump_maps_gen();
        memobj::Region r_hi_first{};
        check(memobj::region(va + 2 * vm::kPage, &r_hi_first) && r_hi_first.lo == va &&
                  r_hi_first.hi == va + map_len && r_hi_first.offset == 0,
              "region tail: querying +32 KiB first returns full 48 KiB region with offset 0");

        // Query base and mid-tail next.
        memobj::Region r0{}, r1{};
        check(memobj::region(va, &r0) && r0.lo == va && r0.hi == va + map_len && r0.offset == 0,
              "region tail: query at base reports contiguous 48 KiB guest region");
        check(memobj::region(va + 0x2000, &r1) && r1.lo == va && r1.hi == va + map_len &&
                  r1.offset == 0,
              "region tail: query inside sub-page tail reports parent 48 KiB guest region");

        // Cross-task helper region_from_maps_fd() reports identical guest-aligned boundaries,
        // both with PROCMAP_QUERY enabled and on the bounded streaming text fallback path,
        // including deep inside the remainder at +32 KiB.
        const bool saved_pq = memobj::procmap_query_enabled().load(std::memory_order_relaxed);
        for (bool use_pq : {saved_pq, false}) {
          memobj::procmap_query_enabled().store(use_pq, std::memory_order_relaxed);
          int mfd0 = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
          int mfd1 = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
          memobj::Region x0{}, x1{};
          check(mfd0 >= 0 && memobj::region_from_maps_fd(mfd0, va, &x0) && x0.lo == va &&
                    x0.hi == va + map_len && x0.offset == 0,
                use_pq ? "region tail: cross-task query at base reports 48 KiB guest region"
                       : "region tail: cross-task text fallback at base reports 48 KiB region");
          check(mfd1 >= 0 && memobj::region_from_maps_fd(mfd1, va + 2 * vm::kPage, &x1) &&
                    x1.lo == va && x1.hi == va + map_len && x1.offset == 0,
                use_pq ? "region tail: cross-task query at +32 KiB reports 48 KiB guest region"
                       : "region tail: cross-task text fallback at +32 KiB reports 48 KiB region");
          if (mfd0 >= 0) close(mfd0);
          if (mfd1 >= 0) close(mfd1);
        }
        memobj::procmap_query_enabled().store(saved_pq, std::memory_order_relaxed);

        vm::release(va, map_len);
        memobj::bump_maps_gen();
        close(fd);
      }
    }
  }

  // Fork preserves the parent's CoW guards; exec must forget them even when the
  // new image starts tracking a shorter list at the same virtual addresses.
  {
    constexpr uint64_t src = 0x401000000ull, len = 8 * vm::kPage;
    constexpr uint64_t dst = src + len, old = dst + len;
    auto map = [&] {
      if (mmap(reinterpret_cast<void*>(src), 3 * len, PROT_READ | PROT_WRITE,
               MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED)
        fatal("mmap exec fixture failed");
      memobj::bump_maps_gen();
    };
    memobj::reset_local();
    map();
    if (memobj::vm_copy(src, len, dst) || memobj::vm_copy(src, len, old)) fatal("setup CoW before exec");
    memobj::reset_lock_after_fork();
    check(memobj::logical_prot(old, PROT_READ) & PROT_WRITE, "fork keeps inherited CoW guard");
    memobj::reset_local();
    map();
    check(!memobj::on_write_fault(old), "exec drops inherited CoW guard");
    check(memobj::vm_copy(src, len, dst) == 0 && (memobj::logical_prot(dst, PROT_READ) & PROT_WRITE) &&
              memobj::logical_prot(old, PROT_READ) == PROT_READ && !memobj::on_write_fault(old),
          "new CoW guards do not revive the old tail");
    if (!memobj::on_write_fault(dst)) fatal("finish old-image CoW write");
    memobj::reset_local();
    if (mprotect(reinterpret_cast<void*>(dst), len, PROT_READ)) fatal("protect replacement");
    check(!memobj::on_write_fault(dst), "exec drops completed write retries at reused addresses");
    vm::release(src, 3 * len);
  }

  cleanup_dir(path::g_shm_dir);
  if (rmdir(root) != 0) fatal("rmdir %s failed", root);
  printf("memobjtest: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
