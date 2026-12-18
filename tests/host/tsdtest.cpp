// SPDX-License-Identifier: GPL-3.0-or-later

// Exercise the loader on a synthetic cache and run the resulting code on arm64.
#include <sys/mman.h>
#include <cstdlib>

namespace idroid::loader {
static bool deny_exec;
static int mprotect(void* addr, size_t len, int prot) {
  if (deny_exec && (prot & PROT_EXEC)) return -1;
  return ::mprotect(addr, len, prot);
}
}
#include "../../kernel/loader.cpp"

using namespace idroid;

#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s\n", #cond); std::abort(); } } while (0)

// Reserve the branch span ourselves. Offer a single guest page beyond the
// fast-SVC reach, on a host page boundary even on 64 KiB Linux.
constexpr uint64_t base = vm::kSharedRegionBase;
constexpr uint64_t span = 1ull << 27;
const uint64_t stub = base + span - std::max<uint64_t>(vm::kPage, getpagesize());
static bool room, used;

namespace idroid {
uint32_t g_log_mask;
void logf(const char*, ...) {}
void fatal(const char*, ...) { std::abort(); }
extern "C" void idroid_fast_svc_entry() { std::abort(); }
namespace vm {
bool is_free(uint64_t addr, uint64_t len) {
  return room && !used && addr == stub && len == kPage;
}
void mark(uint64_t addr, uint64_t len, bool in_use) {
  CHECK(is_free(addr, len) && in_use);
  used = true;
}
void release(uint64_t addr, uint64_t len) {
  CHECK(addr == stub && len == kPage && !used);
  CHECK(mprotect(reinterpret_cast<void*>(addr), len, PROT_NONE) == 0);
}
bool write_code(uint64_t addr, const void* data, size_t len, bool) {
  CHECK(used && addr == base && len == kPage);
  auto* p = reinterpret_cast<char*>(addr);
  if (mprotect(p, len, PROT_READ | PROT_WRITE)) return false;
  memcpy(p, data, len);
  __builtin___clear_cache(p, p + len);
  return mprotect(p, len, PROT_READ | PROT_EXEC) == 0;
}
}  // namespace vm
}  // namespace idroid

// Execute a single read into x8 with the guest's TLS convention. Return the
// value and x18, checking that the branch through the stub preserved NZCV.
struct Result { uint64_t value, x18; };
extern "C" Result read_tsd(const void* site, ThreadHost* th, uint64_t scratch);
asm(R"(
.text
.balign 4
read_tsd:
    stp x18, x30, [sp, #-16]!
    mrs x9, tpidr_el0
    msr tpidr_el0, x1
    mov x18, x2
    cmp x2, #0
    mrs x10, nzcv
    blr x0
    mrs x11, nzcv
    cmp x10, x11
    csel x0, x8, xzr, eq
    mov x1, x18
    msr tpidr_el0, x9
    ldp x18, x30, [sp], #16
    ret
)");

static void check_cache() {
  using namespace idroid::loader;
  auto* cache = static_cast<uint8_t*>(mmap(reinterpret_cast<void*>(base), span, PROT_NONE,
                                          MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0));
  CHECK(cache == reinterpret_cast<void*>(base));
  CHECK(::mprotect(cache, vm::kPage, PROT_READ | PROT_WRITE) == 0);
  // One image, one segment, one section. The word after the section is
  // another mov from x18 that must never become a branch.
  g_cache.base = base;
  g_nexec_maps = 1;
  g_exec_maps[0] = {base, base + vm::kPage};
  auto put32 = [](uint8_t* p, uint32_t v) { memcpy(p, &v, 4); };
  auto put64 = [](uint8_t* p, uint64_t v) { memcpy(p, &v, 8); };
  put32(cache + 0x1c0, 0x200);
  put32(cache + 0x1c4, 1);
  put64(cache + 0x200, base + 0x400);
  put32(cache + 0x218, 0x300);
  auto* name = reinterpret_cast<char*>(cache + 0x300);
  auto* mh = cache + 0x400;
  put32(mh, macho::kMagic64);
  put32(mh + 16, 1);
  put32(mh + 20, 72 + 80);
  auto* seg = mh + 32;
  put32(seg, 0x19);
  put32(seg + 4, 72 + 80);
  memcpy(seg + 8, "__TEXT", 7);
  put64(seg + 24, base + 0x400);
  put64(seg + 32, 0x800);
  put32(seg + 60, 5);
  put32(seg + 64, 1);
  auto* sec = seg + 72;
  memcpy(sec, "__text", 7);
  memcpy(sec + 16, "__TEXT", 7);
  constexpr uint64_t pc = base + 0x800;
  put64(sec + 32, pc);
  put64(sec + 40, 8);
  put32(sec + 64, 0x80000400u);
  auto* code = reinterpret_cast<uint32_t*>(pc);
  code[0] = code[2] = 0xaa1203e8u;  // mov x8, x18
  code[1] = 0xd65f03c0u;           // ret
  auto selected = [&] {
    std::vector<vm::Range> text;
    patch_shared_cache_fast_svc(text);
    if (text.empty()) return false;
    CHECK(text.size() == 1 && text[0].lo == pc && text[0].hi == pc + 8);
    return true;
  };
  for (const char* path : {"/usr/lib/system/libcorecrypto.dylib", "/usr/lib/libother.dylib",
                           "/usr/lib/system/plugins/libother.dylib", "/app/libsystem_malloc.dylib"}) {
    strcpy(name, path);
    CHECK(!selected());
  }
  for (const char* path : {"/usr/lib/system/libsystem_pthread.dylib", "/usr/lib/system/libsystem_platform.dylib",
                           "/usr/lib/system/libdispatch.dylib", "/usr/lib/system/libsystem_malloc.dylib"}) {
    strcpy(name, path);
    CHECK(selected());
  }
  put32(sec + 64, 0x400);
  CHECK(!selected());  // mixed instructions and data
  put32(sec + 64, 0x80000400u);
  memcpy(sec, "__const", 8);
  CHECK(!selected());
  memcpy(sec, "__text", 7);
  put64(seg + 32, 0x404);
  CHECK(!selected());  // extends beyond its segment
  put64(seg + 32, 0x800);
  g_exec_maps[0].hi = pc + 4;
  CHECK(!selected());  // extends beyond the executable mapping
  g_exec_maps[0].hi = base + vm::kPage;
  CHECK(selected());
  uint32_t branch;
  CHECK(!encode_b(pc, pc + span, &branch));
  CHECK(!encode_b(pc, pc - span - 4, &branch));
  CHECK(::mprotect(cache, vm::kPage, PROT_READ | PROT_EXEC) == 0);
  patch_tsd_reads({pc, pc + 8});
  CHECK(!used && !g_nro_ranges && code[0] == 0xaa1203e8u);
  room = deny_exec = true;
  patch_tsd_reads({pc, pc + 8});
  CHECK(!used && !g_nro_ranges && code[0] == 0xaa1203e8u);
  deny_exec = false;
  patch_tsd_reads({pc, pc + 8});
  CHECK(used && g_nro_ranges == 1 && g_ro_ranges[0].lo == stub && g_ro_ranges[0].hi == stub + vm::kPage);
  CHECK(code[2] == 0xaa1203e8u);
  ThreadHost threads[2]{};
  const uint64_t values[] = {0, 0x40, 0x90, 0x494, pc};
  for (auto& th : threads) {
    th.tsd = reinterpret_cast<uint64_t>(&th.tsd);
    for (uint64_t scratch : values) {
      Result r = read_tsd(code, &th, scratch);
      CHECK(r.value == th.tsd && r.x18 == scratch);
    }
  }
  munmap(cache, span);
}

int main() {
  if (!loader::is_tsd_read(0xaa1203e8u) ||  // mov x8, x18
      loader::is_tsd_read(0xaa1203f2u) ||   // mov x18, x18
      loader::is_tsd_read(0xaa1203ffu) ||   // mov xzr, x18
      loader::is_tsd_read(0x2a1203e8u) ||   // mov w8, w18
      loader::is_tsd_read(0xaa1103e8u)) {   // mov x8, x17
    puts("FAIL TSD instruction matching");
    return 1;
  }
  check_cache();
  puts("ok TSD reads follow ThreadHost and preserve x18");
  return 0;
}
