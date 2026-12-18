// SPDX-License-Identifier: GPL-3.0-or-later

#include "loader.h"
#include "identity.h"
#include "isa_compat.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#include <algorithm>
#include <alloca.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string_view>
#include <utility>
#include <vector>

#include "codesign_parse.h"
#include "commpage.h"
#include "darwin.h"
#include "gpu.h"
#include "isa_compat.h"
#include "log.h"
#include "memobj.h"
#include "macho.h"
#include "pacga.h"
#include "path.h"
#include "signals.h"
#include "trap.h"
#include "vm.h"

namespace idroid::loader {

SharedCache g_cache;
uint32_t g_platform = 2;  // PLATFORM_IOS by default; updated from LC_BUILD_VERSION

namespace {

struct CacheMapping { uint64_t addr, size, file_off; uint32_t max_prot, init_prot; };

// Pre-parsed shared cache layout captured during the first full map_shared_cache() and
// inherited across fork(). Read-only/RX subcache segments + the read-only dynamic region
// stay mapped across exec_image(); only the writable segments (3 .dylddata files on iOS
// 27) are remapped fresh per process.
constexpr int kMaxWrFiles = 64;
constexpr int kMaxWrMaps = 256;
constexpr int kMaxRoRanges = 256;

struct WrMap {
  uint64_t addr, size, file_off;
  uint32_t init_prot;
  int file_idx;
};

char g_cache_dir[256];

// The cache's executable mappings, and the regions next to them that hold PACGA stubs
// (reserve_pacga_regions). Inherited across fork and kept across exec with the cache.
constexpr int kMaxExecMaps = 192;
constexpr int kMaxPacgaRegions = 64;
vm::Range g_exec_maps[kMaxExecMaps];
int g_nexec_maps;
pacga::Region g_pacga_regions[kMaxPacgaRegions];
int g_npacga_regions;
vm::Range g_pacga_keep;  // code that checks its own bytes: never rewritten
uint64_t g_pacga_sites;
std::atomic_flag g_pacga_lock = ATOMIC_FLAG_INIT;

// The cache's main file as the guest names it: in g_cache_dir, wherever that is.
const char* cache_guest_path() {
  static char p[320];
  snprintf(p, sizeof p, "%s/dyld_shared_cache_arm64e", g_cache_dir);
  return p;
}
char g_wr_files[kMaxWrFiles][path::kMax];
int g_nwr_files = 0;
WrMap g_wr_maps[kMaxWrMaps];
int g_nwr_maps = 0;
vm::Range g_ro_ranges[kMaxRoRanges];
int g_nro_ranges = 0;
bool g_cache_ready = false;
// An exec can cross a --gpu-only or --gpu-not boundary. The inherited
// read-only mappings then have the wrong CAMetalContextCreate implementation.
bool g_cache_metal = false;
bool needs_metal() {
  if (!gpu::present()) return false;
  // In an apps-only iOS boot, backboardd keeps the software renderer while
  // applications and wallpaper extensions still need CAMetalContextCreate.
  if (gpu::restricted() || (identity::ios() && gpu::kept_from("backboardd")))
    return !gpu::kept_from_here();
  return true;
}
// A process excluded with --gpu-not has no accelerator even when the
// window server uses Metal. Its private app patches must not cross exec.
bool g_cache_cpu_apps = false;
bool needs_cpu_apps() {
  return identity::phone() && (!gpu::present() || gpu::kept_from_here());
}
bool g_cache_overflow = false;

template <typename T>
T rd(const uint8_t* p) {
  T v;
  memcpy(&v, p, sizeof v);
  return v;
}

uint32_t be32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]; }
uint64_t be64(const uint8_t* p) { return (uint64_t(be32(p)) << 32) | be32(p + 4); }

bool is_cache_file(const char* name) {
  static const char kPrefix[] = "dyld_shared_cache_arm64e";
  if (strncmp(name, kPrefix, sizeof kPrefix - 1) != 0) return false;
  const char* dot = strrchr(name, '.');
  if (!dot) return true;
  return strcmp(dot, ".atlas") != 0 && strcmp(dot, ".symbols") != 0 &&
         strcmp(dot, ".map") != 0 && strcmp(dot, ".json") != 0;
}

int to_host_prot(uint32_t p) {
  int r = 0;
  if (p & 1) r |= PROT_READ;
  if (p & 2) r |= PROT_WRITE;
  if (p & 4) r |= PROT_EXEC;
  return r;
}

void map_cache_file(const char* host_path, bool first) {
  int fd = open(host_path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) fatal("open %s: %s", host_path, strerror(errno));
  uint8_t hdr[0x200];
  if (pread(fd, hdr, sizeof hdr, 0) != sizeof hdr || memcmp(hdr, "dyld_v1", 7) != 0) {
    close(fd);
    return;
  }
  int wr_file_idx = -1;
  uint32_t moff = rd<uint32_t>(hdr + 0x10), mcount = rd<uint32_t>(hdr + 0x14);
  for (uint32_t i = 0; i < mcount; ++i) {
    uint8_t m[32];
    if (pread(fd, m, sizeof m, moff + i * 32) != sizeof m) fatal("short read %s", host_path);
    CacheMapping cm{rd<uint64_t>(m), rd<uint64_t>(m + 8), rd<uint64_t>(m + 16),
                    rd<uint32_t>(m + 24), rd<uint32_t>(m + 28)};
    if (!vm::range_in_guest(cm.addr, cm.size)) fatal("cache mapping %#llx outside the guest", (unsigned long long)cm.addr);
    // __TPRO_CONST and __DATA_CONST start read-only; dyld makes them writable with
    // mprotect when it must. TPRO hardware is not there: dyld is told so (no
    // dyld_hw_tpro in apple[]).
    void* r = mmap(reinterpret_cast<void*>(cm.addr), cm.size, to_host_prot(cm.init_prot),
                   MAP_PRIVATE | MAP_FIXED, fd, static_cast<off_t>(cm.file_off));
    if (r == MAP_FAILED) fatal("map %s @%#llx: %s", host_path, (unsigned long long)cm.addr, strerror(errno));
    vm::mark(cm.addr, cm.size, true);
    memobj::bump_maps_gen();
    if ((cm.init_prot & 4) && g_nexec_maps < kMaxExecMaps)
      g_exec_maps[g_nexec_maps++] = {cm.addr, cm.addr + cm.size};
    if (first && (!g_cache.base || cm.addr < g_cache.base)) g_cache.base = cm.addr;
    if ((cm.addr & (vm::kPage - 1)) || (cm.size & (vm::kPage - 1))) {
      g_cache_overflow = true;
    } else if ((cm.max_prot & 2) || (cm.init_prot & 2)) {
      if (wr_file_idx < 0) {
        if (g_nwr_files < kMaxWrFiles) {
          wr_file_idx = g_nwr_files++;
          snprintf(g_wr_files[wr_file_idx], sizeof g_wr_files[0], "%s", host_path);
        } else {
          g_cache_overflow = true;
        }
      }
      if (wr_file_idx >= 0 && g_nwr_maps < kMaxWrMaps) {
        g_wr_maps[g_nwr_maps++] = {cm.addr, cm.size, cm.file_off, cm.init_prot, wr_file_idx};
      } else {
        g_cache_overflow = true;
      }
    } else {
      if (g_nro_ranges < kMaxRoRanges) {
        g_ro_ranges[g_nro_ranges++] = {cm.addr, cm.addr + vm::round_up(cm.size)};
      } else {
        g_cache_overflow = true;
      }
    }
    ILOG(kLoad, "cache %s: %#llx+%#llx prot %u", strrchr(host_path, '/') + 1,
         (unsigned long long)cm.addr, (unsigned long long)cm.size, cm.init_prot);
  }
  if (first) {
    memcpy(g_cache.uuid, hdr + 0x58, 16);
    // dyldInCacheMH / dyldInCacheEntry (dyld_cache_header offsets 0x78/0x80, dyld-1378)
    g_cache.dyld_mh = rd<uint64_t>(hdr + 0x78);
    g_cache.dyld_entry = rd<uint64_t>(hdr + 0x80);
    g_cache.size = rd<uint64_t>(hdr + 0xE8);  // sharedRegionSize
    g_cache.dynamic_offset = rd<uint64_t>(hdr + 0x1F0);
    g_cache.dynamic_size = rd<uint64_t>(hdr + 0x1F8);
    struct stat st;
    fstat(fd, &st);
    // As the guest's stat reports it: dyld compares the two.
    g_cache.dev = static_cast<uint32_t>(trap::volume_dev(host_path));
    g_cache.ino = st.st_ino;
  }
  close(fd);
}

// The cache's dynamic region: on iOS launchd's dyld builds it and the kernel copies it
// next to the cache. Layout (dyld-1378 DynamicRegion, v3): magic[16], FileIdTuple
// {fsid_t, fsobj_id_t}, u32 osCryptexPathOffset, u32 cachePathOffset, u64 pad,
// u128 systemWideFunctionVariantFlags, u128 processorFunctionVariantFlags; strings after.
void make_dynamic_region(const char* guest_dir) {
  if (!g_cache.dynamic_offset || !g_cache.dynamic_size) return;
  uint64_t addr = g_cache.base + g_cache.dynamic_offset;
  uint64_t len = vm::round_up(g_cache.dynamic_size);
  if (mmap(reinterpret_cast<void*>(addr), len, PROT_READ | PROT_WRITE,
           MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED)
    fatal("dynamic region: %s", strerror(errno));
  vm::mark(addr, len, true);
  auto* p = reinterpret_cast<uint8_t*>(addr);
  memcpy(p, "dyld_data    v3", 16);
  uint32_t fsid[2] = {static_cast<uint32_t>(g_cache.dev), 0};
  uint32_t objid[2] = {static_cast<uint32_t>(g_cache.ino), static_cast<uint32_t>(g_cache.ino >> 32)};
  memcpy(p + 16, fsid, 8);
  memcpy(p + 24, objid, 8);
  // The OS cryptex's path is empty where the cache is on the System volume (watchOS).
  static const char kCryptex[] = "/System/Cryptexes/OS";
  bool cryptex = strncmp(guest_dir, kCryptex, sizeof kCryptex - 1) == 0;
  uint32_t cryptex_off = 80;
  memcpy(p + 32, &cryptex_off, 4);
  strcpy(reinterpret_cast<char*>(p + cryptex_off), cryptex ? kCryptex : "");
  uint32_t cache_off = 256;
  memcpy(p + 36, &cache_off, 4);
  strcpy(reinterpret_cast<char*>(p + cache_off), cache_guest_path());
  mprotect(p, len, PROT_READ);
  register_file(g_cache.dev, g_cache.ino, cache_guest_path());
}

// Where there is a GPU, the window server composites with Metal as it does on a phone:
// the two functions of QuartzCore that fwprep turned to the CPU renderer in the cache's
// file (codePatches in tools/fwprep/cache.go) get their first instructions back, in this
// process's copy of the pages. A word that is neither the patch's nor the original's is
// another cache: left alone.
void restore_metal_compositor() {
  struct Word { uint64_t addr; uint32_t patched, original; };
  static const Word kWords[] = {
      {0x184301BB4, 0x140DBE09, 0xD503237F},  // AccelServer::renderer: b sw_renderer / pacibsp
      {0x1846BA540, 0xD2800000, 0xD503237F},  // CAMetalContextCreate: mov x0, #0 / pacibsp
      {0x1846BA544, 0xD65F03C0, 0xA9BE4FF4},  //   ret / stp x20, x19, [sp, #-0x20]!
  };
  for (const Word& w : kWords) {
    auto* p = reinterpret_cast<uint32_t*>(w.addr);
    if (!vm::range_in_guest(w.addr, 4) || (*p != w.patched && *p != w.original)) {
      logf("ikernel: the cache's QuartzCore is not the one known: the window server stays on the CPU");
      return;
    }
  }
  for (const Word& w : kWords)
    if (*reinterpret_cast<uint32_t*>(w.addr) != w.original && !vm::write_code(w.addr, &w.original, 4))
      fatal("cache code at %#llx: %s", (unsigned long long)w.addr, strerror(errno));
}

// The same for a cache whose patches fwprep keeps a list of its own for (a watch's: the
// window server's two, and the face gallery left empty): fwprep wrote what its patches
// replaced into a file beside the cache when it prepared this firmware (restoreFile in
// tools/fwprep/cache.go: "uuid HEX", then "ADDRESS WORD" a line), and those words go back, in
// this process's copy of the pages. Nothing of the firmware is in ikernel for it. The file
// must be this cache's, by the UUID in the cache's header; a root without one (prepared
// before fwprep kept it) stays as it is, drawn on the CPU. Where the window server is kept
// from the GPU (--gpu-not backboardd: a GPU that draws for the apps alone), the words are
// those of fwprep's second file, which has all but the window server's (appsRestoreFile).
// With software compositing, idroid-cpu supplies this cache's fallbacks;
// for a phone process without Metal, idroid-cpu-apps supplies app fallbacks. idroid-always is
// for what a system needs with a GPU too (HEVC has no encoder: a wallpaper is saved as PNG).
// Their terminators keep a short read from installing a partial overlay.
void apply_cache_words(const char* host_dir, const char* file) {
  char p[path::kMax];
  snprintf(p, sizeof p, "%s/%s", host_dir, file);
  int fd = open(p, O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    if (errno != ENOENT) logf("ikernel: cannot open %s", p);
    return;
  }
  char text[4096];
  ssize_t n = read(fd, text, sizeof text - 1);
  close(fd);
  if (n < 38 || n == sizeof(text) - 1 || memchr(text, 0, n)) return;
  if (strcmp(file, "idroid-cpu") == 0 || strcmp(file, "idroid-cpu-apps") == 0 ||
      strcmp(file, "idroid-always") == 0) {
    if (memcmp(text + n - 4, "end\n", 4) != 0) return;
    n -= 4;
  }
  text[n] = 0;
  static const char kHex[] = "0123456789abcdef";
  char uuid[40] = "uuid ";
  for (int i = 0; i < 16; i++) {
    uuid[5 + 2 * i] = kHex[g_cache.uuid[i] >> 4];
    uuid[6 + 2 * i] = kHex[g_cache.uuid[i] & 15];
  }
  uuid[37] = '\n';
  uuid[38] = 0;
  if (strncmp(text, uuid, 38) != 0) {
    logf("ikernel: %s is another cache's: ignored", p);
    return;
  }
  struct Word { uint64_t addr; uint32_t word; };
  Word words[64];
  int count = 0;
  for (char* line = text + 38; *line;) {
    if (count == 64) return;
    char* end;
    uint64_t addr = strtoull(line, &end, 16);
    if (end == line || *end != ' ') return;
    char* word = end + 1;
    uint64_t w = strtoull(word, &end, 16);
    if (end == word || (*end != '\n' && *end != 0) || w > 0xFFFFFFFFull) return;
    if (!vm::range_in_guest(addr, 4) || (addr & 3)) {
      logf("ikernel: %s names %#llx, which is not the cache's code: nothing restored", p,
           (unsigned long long)addr);
      return;
    }
    words[count++] = {addr, static_cast<uint32_t>(w)};
    line = *end ? end + 1 : end;
  }
  for (int i = 0; i < count; i++)
    if (*reinterpret_cast<uint32_t*>(words[i].addr) != words[i].word &&
        !vm::write_code(words[i].addr, &words[i].word, 4))
      fatal("cache code at %#llx: %s", (unsigned long long)words[i].addr, strerror(errno));
  logf("ikernel: %d cache words applied (%s)", count, p);
}

// Every iPhone's counter runs at 24 MHz, and the firmware's audio libraries were built
// knowing it: they turn mach_absolute_time() into seconds with a constant, 1/24000000, where
// other code asks mach_timebase_info. Where the guest's clock has another rate (the host's
// counter: 13, 19.2, 24, 38.4 or 1000 MHz) the two disagree. The haptic synthesizer takes its own
// time from the constant and an event's from the timebase: at 13 MHz every event is in its
// future, and none ever plays. The constants, literals each library keeps one of, get the
// clock's rate, in this process's copy of the pages (its children inherit it). The addresses
// are the known cache's, the literals of these values that the code next to them converts a
// time with; where one holds another value the cache is another, and none is touched. Not a
// patch of fwprep's (codePatches): the value is the device's that runs the system, and a
// cache may be prepared on another machine.
void set_counter_rate() {
  constexpr double kPhoneRate = 24000000.0;
  const double rate = static_cast<double>(commpage::frequency());
  if (rate == kPhoneRate) return;
  static const uint64_t kSecondsPerTick[] = {
      0x19F1C62F0,  // AudioToolboxCore
      0x1B2551B70,  // AudioToolbox (the haptic server and its synthesizer)
      0x1C1260F88,  // AVFAudio
      0x206EEF170,  // libAudioDSP
      0x20DB734B0,  // PHASE
      0x2265294A8,  // libEmbeddedSystemAUs
      0x22BEA84B8,  // CoreAudio
      0x22C2318F8,  // VoiceProcessor
      0x22C306EC0,  // CoreHaptics
      0x24BC61C90,  // CoreMIDI
      0x2833A3D10,  // GameControllerServer
      0x2C69B7320,  // libAudioDSPCore
  };
  static const uint64_t kTicksPerSecond[] = {
      0x19F1C5EF0,  // AudioToolboxCore
      0x1B2551A20,  // AudioToolbox
      0x1C1260F90,  // AVFAudio
      0x206EEFDD0,  // libAudioDSP
      0x2070822E8,  // AudioDSPGraph
      0x20DB73500,  // PHASE
      0x226528FE8,  // libEmbeddedSystemAUs
      0x22BEA82F8,  // CoreAudio
      0x22C231B98,  // VoiceProcessor
      0x2C0DB7CD8,  // caulk
  };
  auto holds = [](uint64_t addr, double v) {
    return vm::range_in_guest(addr, sizeof v) && !vm::is_free(addr, sizeof v) &&
           memcmp(reinterpret_cast<void*>(addr), &v, sizeof v) == 0;
  };
  bool known = true;
  for (uint64_t a : kSecondsPerTick) known = known && holds(a, 1 / kPhoneRate);
  for (uint64_t a : kTicksPerSecond) known = known && holds(a, kPhoneRate);
  if (!known) {
    logf("ikernel: the cache's audio libraries are not the ones known: their clock stays at 24 MHz");
    return;
  }
  auto put = [](uint64_t addr, double v) {
    if (!vm::write_code(addr, &v, sizeof v))
      fatal("cache constant at %#llx: %s", (unsigned long long)addr, strerror(errno));
  };
  for (uint64_t a : kSecondsPerTick) put(a, 1 / rate);
  for (uint64_t a : kTicksPerSecond) put(a, rate);
}

constexpr uint32_t kSvcInsn = 0xD4001001u;           // svc #0x80
constexpr uint32_t kMrsTpidrMask = 0xFFFFFFE0u;
constexpr uint32_t kMrsTpidrEl0 = 0xD53BD040u;       // mrs xN, tpidr_el0
constexpr uint32_t kMovFromXzr = 0xAA1F03E0u;        // mov xN, xzr
constexpr char kCoreCrypto[] = "/usr/lib/system/libcorecrypto.dylib";

bool encode_b(uint64_t from, uint64_t to, uint32_t* out) {
  int64_t delta = static_cast<int64_t>(to - from);
  if ((delta & 3) != 0) return false;
  int64_t rel = delta >> 2;
  if (rel < -(1LL << 25) || rel >= (1LL << 25)) return false;
  *out = 0x14000000u | (static_cast<uint32_t>(rel) & 0x03FFFFFFu);
  return true;
}

bool is_safe_svc_next(uint32_t next) {
  return next == 0xD65F03C0u ||                      // ret
         next == 0xD65F0FFFu ||                      // retab
         next == 0xD65F0BFFu ||                      // retaa
         (next & 0xFF00001Fu) == 0x54000003u ||      // b.lo
         (next & 0xFF00001Fu) == 0x54000002u;        // b.hs
}

// Finds a free guest range of `len` bytes in the shared region within ARM64 `b` range
// of every address in [lo, hi). Fast SVC leaves 8 MiB of headroom by default.
uint64_t alloc_trampoline_near(uint64_t lo, uint64_t hi, uint64_t len, uint64_t span = 120ull << 20) {
  uint64_t up_start = vm::round_up(hi);
  uint64_t up_end = lo + span;
  if (up_start < vm::kSharedRegionBase) up_start = vm::kSharedRegionBase;
  for (uint64_t a = up_start; a + len <= up_end && a + len <= vm::kNestingStart; a += vm::kPage) {
    if (vm::is_free(a, len)) return a;
  }
  uint64_t dn_end = hi > span ? hi - span : vm::kSharedRegionBase;
  if (dn_end < vm::kSharedRegionBase) dn_end = vm::kSharedRegionBase;
  uint64_t dn_start = vm::round_down(lo);
  if (dn_start >= len + dn_end) {
    for (uint64_t a = dn_start - len; a >= dn_end; a -= vm::kPage) {
      if (vm::is_free(a, len)) return a;
      if (a < dn_end + vm::kPage) break;
    }
  }
  return 0;
}

// Builds a userspace fast-svc trampoline page at `tramp` (size `tramp_len`) for `sites`.
// Layout:
//   +0x00..+0x17: shared 6-insn dispatcher (saves x15, loads pc_table[i] into fast_uc.pc, br host)
//   +0x18..+0x1F: .quad &idroid_fast_svc_entry
//   +0x20..      : N * 16-byte per-site thunks (mrs x17,tpidr_el0; str x16,[x17,#72]; movz x16,#i; b +0)
//   +pc_table_off: N * 8-byte return PCs (sites[i] + 4)
bool emit_svc_trampoline(uint64_t tramp, uint64_t tramp_len, const std::vector<uint64_t>& sites) {
  if (sites.empty() || sites.size() > 65535) return false;
  uint64_t pc_table_off = 0x20 + sites.size() * 16;
  uint64_t need = pc_table_off + sites.size() * 8;
  if (need > tramp_len || pc_table_off - 4 >= (1ull << 20)) return false;

  void* mem = mmap(reinterpret_cast<void*>(tramp), tramp_len, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  if (mem == MAP_FAILED) return false;

  auto* w = reinterpret_cast<uint32_t*>(tramp);
  constexpr uint32_t kOffTmp15 = static_cast<uint32_t>(__builtin_offsetof(ThreadHost, tmp_x15));
  constexpr uint32_t kOffTmp16 = static_cast<uint32_t>(__builtin_offsetof(ThreadHost, tmp_x16));
  constexpr uint32_t kOffFastPc = static_cast<uint32_t>(__builtin_offsetof(ThreadHost, fast_uc) +
                                                        __builtin_offsetof(ucontext_t, uc_mcontext) +
                                                        __builtin_offsetof(mcontext_t, pc));
  uint32_t imm_adr = static_cast<uint32_t>(pc_table_off - 4);
  w[0] = 0xF9000000u | ((kOffTmp15 / 8) << 10) | (17u << 5) | 15u;  // str x15, [x17, #TH_TMP15]
  w[1] = 0x10000000u | ((imm_adr & 3u) << 29) | (((imm_adr >> 2) & 0x7FFFFu) << 5) | 15u;  // adr x15, pc_table
  w[2] = 0xF87079F0u;  // ldr x16, [x15, x16, lsl #3]
  w[3] = 0xF9000000u | ((kOffFastPc / 8) << 10) | (17u << 5) | 16u;  // str x16, [x17, #TH_FAST_PC]
  w[4] = 0x58000000u | (2u << 5) | 16u;  // ldr x16, [pc, #8] (+0x18)
  w[5] = 0xD61F0200u;  // br x16
  uint64_t host_entry = reinterpret_cast<uint64_t>(&idroid_fast_svc_entry);
  memcpy(reinterpret_cast<void*>(tramp + 0x18), &host_entry, 8);

  for (size_t i = 0; i < sites.size(); ++i) {
    uint64_t t_addr = tramp + 0x20 + i * 16;
    uint32_t* tw = reinterpret_cast<uint32_t*>(t_addr);
    tw[0] = kMrsTpidrEl0 | 17u;  // mrs x17, tpidr_el0
    tw[1] = 0xF9000000u | ((kOffTmp16 / 8) << 10) | (17u << 5) | 16u;  // str x16, [x17, #TH_TMP16]
    tw[2] = 0xD2800000u | (static_cast<uint32_t>(i) << 5) | 16u;  // movz x16, #i
    if (!encode_b(t_addr + 12, tramp, &tw[3])) {
      munmap(mem, tramp_len);
      return false;
    }
    uint64_t ret_pc = sites[i] + 4;
    memcpy(reinterpret_cast<void*>(tramp + pc_table_off + i * 8), &ret_pc, 8);
  }

  __builtin___clear_cache(reinterpret_cast<char*>(tramp), reinterpret_cast<char*>(tramp + tramp_len));
  if (mprotect(mem, tramp_len, PROT_READ | PROT_EXEC) != 0) {
    munmap(mem, tramp_len);
    return false;
  }
  vm::mark(tramp, tramp_len, true);
  return true;
}

void patch_pages_words(std::vector<std::pair<uint64_t, uint32_t>>& patches) {
  if (patches.empty()) return;
  std::sort(patches.begin(), patches.end());
  uint8_t page_buf[vm::kPage];
  for (size_t i = 0; i < patches.size();) {
    uint64_t page = vm::round_down(patches[i].first);
    memcpy(page_buf, reinterpret_cast<const void*>(page), vm::kPage);
    size_t j = i;
    while (j < patches.size() && vm::round_down(patches[j].first) == page) {
      uint64_t off = patches[j].first - page;
      memcpy(page_buf + off, &patches[j].second, 4);
      ++j;
    }
    if (!vm::write_code(page, page_buf, vm::kPage))
      fatal("shared cache patch page %#llx: %s", (unsigned long long)page, strerror(errno));
    i = j;
  }
}

// fwprep rewrites TPIDRRO_EL0 reads to mov xN, x18. Some callers use x18 as a
// scratch register across calls into libsystem. Read the current thread's TSD
// without disturbing the caller's x18, even when it holds a valid address.
//
// The prepared instruction is indistinguishable from an ordinary mov. Rely
// on the platform register convention only in libSystem's component dylibs,
// in pure __TEXT,__text. Keep corecrypto's self-checked code intact (as in
// fwprep's codeKeep). Never infer a TSD read from a mov in application code.
bool is_tsd_library(std::string_view name) {
  constexpr std::string_view dir = "/usr/lib/system/";
  if (!name.starts_with(dir) || name == kCoreCrypto) return false;
  name.remove_prefix(dir.size());
  return name.starts_with("lib") && name.ends_with(".dylib") && name.find('/') == name.npos;
}

bool is_tsd_read(uint32_t insn) {
  const uint32_t rd = insn & 31;
  return (insn & 0xFFFFFFE0u) == 0xAA1203E0u && rd != 18 && rd != 31;
}

// B to the stub and back, changing only the original destination register.
bool emit_tsd_read(uint32_t* stub, uint64_t site, uint32_t rd, uint32_t* branch) {
  constexpr uint32_t off = __builtin_offsetof(ThreadHost, tsd);
  static_assert(off % 8 == 0 && off / 8 < 4096);
  const uint64_t at = reinterpret_cast<uint64_t>(stub);
  if (!encode_b(site, at, branch) || !encode_b(at + 8, site + 4, &stub[2])) return false;
  stub[0] = kMrsTpidrEl0 | rd;                                 // mrs xN, tpidr_el0
  stub[1] = 0xF9400000u | ((off / 8) << 10) | (rd << 5) | rd;  // ldr xN, [xN, #tsd]
  return true;
}

void patch_tsd_reads(vm::Range text) {
  std::vector<std::pair<uint64_t, uint32_t>> patches;
  for (uint64_t pc = text.lo; pc + 4 <= text.hi; pc += 4) {
    const uint32_t insn = *reinterpret_cast<const uint32_t*>(pc);
    if (is_tsd_read(insn)) patches.emplace_back(pc, insn & 31);
  }
  if (patches.empty()) return;

  // The first gap after a subcache can be over 120 MiB away. Check both
  // branches before publishing any of this image's sites.
  const uint64_t len = vm::round_up(patches.size() * 12);
  const uint64_t addr = alloc_trampoline_near(patches.front().first, patches.back().first + 4,
                                              len, 1ull << 27);
  if (!addr || g_nro_ranges >= kMaxRoRanges) {
    ILOG(kLoad, "no room for TSD stubs near %#llx", (unsigned long long)text.lo);
    return;
  }
  void* mem = mmap(reinterpret_cast<void*>(addr), len, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  if (mem == MAP_FAILED) return;
  auto* stub = static_cast<uint32_t*>(mem);
  for (auto& [pc, word] : patches) {
    const uint32_t rd = word;
    if (!emit_tsd_read(stub, pc, rd, &word)) {
      vm::release(addr, len);
      return;
    }
    stub += 3;
  }
  __builtin___clear_cache(static_cast<char*>(mem), reinterpret_cast<char*>(stub));
  if (mprotect(mem, len, PROT_READ | PROT_EXEC) != 0) {
    vm::release(addr, len);
    return;
  }
  vm::mark(addr, len, true);
  g_ro_ranges[g_nro_ranges++] = {addr, addr + len};
  patch_pages_words(patches);
  ILOG(kLoad, "patched %zu TSD reads in shared cache at %#llx", patches.size(), (unsigned long long)text.lo);
}

// Rewrites `mrs xN, tpidr_el0` -> `mov xN, xzr` (so TPIDR_EL0 can hold ThreadHost* in
// guest mode) and redirects `svc #0x80` in libsystem_kernel.dylib and in-cache dyld to
// userspace trampolines, bypassing seccomp/SIGSYS on >99% of guest traps.
void patch_shared_cache_fast_svc(std::vector<vm::Range>& tsd_text) {
  const uint64_t base = g_cache.base;
  if (!base) return;
  uint32_t images[2];  // imagesOffset, imagesCount
  memcpy(images, reinterpret_cast<const void*>(base + 0x1c0), sizeof images);
  if (images[1] > 20000) return;

  std::vector<std::pair<uint64_t, uint32_t>> word_patches;
  size_t total_svc = 0, total_tpidr = 0;

  for (uint32_t idx = 0; idx < images[1]; ++idx) {
    struct { uint64_t address, mod_time, inode; uint32_t path_offset, pad; } info;
    memcpy(&info, reinterpret_cast<const void*>(base + images[0] + idx * sizeof info), sizeof info);
    const char* name = reinterpret_cast<const char*>(base + info.path_offset);
    bool do_svc = (strcmp(name, "/usr/lib/system/libsystem_kernel.dylib") == 0 ||
                   strcmp(name, "/usr/lib/dyld") == 0 ||
                   strcmp(name, "/System/Library/Frameworks/IOKit.framework/Versions/A/IOKit") == 0 ||
                   strcmp(name, "/System/Library/Frameworks/IOKit.framework/IOKit") == 0);
    const bool is_pthread = strcmp(name, "/usr/lib/system/libsystem_pthread.dylib") == 0;
    const bool do_tsd = is_tsd_library(name);
    bool do_tpidr = do_svc || is_pthread ||
                    strcmp(name, "/usr/lib/system/libsystem_malloc.dylib") == 0 ||
                    strcmp(name, "/usr/lib/system/libdispatch.dylib") == 0;
    if (!do_tpidr && !do_tsd) continue;

    uint32_t mh[8];
    memcpy(mh, reinterpret_cast<const void*>(info.address), sizeof mh);
    if (mh[0] != 0xFEEDFACF || mh[5] > (1u << 20)) continue;
    const uint8_t* cmds = reinterpret_cast<const uint8_t*>(info.address + 32);

    std::vector<uint64_t> svc_sites;
    for (uint32_t at = 0, k = 0; k < mh[4] && at + 8 <= mh[5]; ++k) {
      uint32_t cmd = rd<uint32_t>(cmds + at), len = rd<uint32_t>(cmds + at + 4);
      if (len < 8 || len > mh[5] - at) break;
      if (cmd == 0x19 && len >= 72) {  // LC_SEGMENT_64
        uint32_t initprot = rd<uint32_t>(cmds + at + 60);
        uint32_t nsects = rd<uint32_t>(cmds + at + 64);
        if (initprot & 4) {
          for (uint32_t s = 0; s < nsects && 72 + (s + 1) * 80ull <= len; ++s) {
            const uint8_t* sect = cmds + at + 72 + s * 80;
            uint64_t saddr = rd<uint64_t>(sect + 32);
            uint64_t ssize = rd<uint64_t>(sect + 40);
            uint32_t sflags = rd<uint32_t>(sect + 64);
            if (!(sflags & 0x80000400u) || ssize < 4) continue;
            if (do_tsd) {
              auto contains = [=](vm::Range r) {
                return saddr >= r.lo && saddr < r.hi && ssize <= r.hi - saddr;
              };
              if ((saddr & 3) || !std::any_of(g_exec_maps, g_exec_maps + g_nexec_maps, contains)) continue;
              const uint64_t seg = rd<uint64_t>(cmds + at + 24);
              const uint64_t size = rd<uint64_t>(cmds + at + 32);
              if (saddr >= seg && saddr - seg < size && ssize <= size - (saddr - seg) &&
                  (sflags & 0x80000000u) &&
                  !strncmp(reinterpret_cast<const char*>(cmds + at + 8), "__TEXT", 16) &&
                  !strncmp(reinterpret_cast<const char*>(sect), "__text", 16) &&
                  !strncmp(reinterpret_cast<const char*>(sect + 16), "__TEXT", 16))
                tsd_text.push_back({saddr, saddr + ssize});
            }
            if (!do_tpidr) continue;
            const auto* w = reinterpret_cast<const uint32_t*>(saddr);
            uint64_t nw = ssize / 4;
            for (uint64_t i = 0; i < nw; ++i) {
              uint32_t insn = w[i];
              if (do_tpidr && (insn & kMrsTpidrMask) == kMrsTpidrEl0) {
                word_patches.emplace_back(saddr + i * 4, kMovFromXzr | (insn & 31u));
                ++total_tpidr;
              } else if (do_svc && insn == kSvcInsn && i + 1 < nw && is_safe_svc_next(w[i + 1])) {
                // Keep sigreturn (184) and indirect syscall (0) on the SIGSYS path so Linux's
                // rt_sigreturn restores all 31 GPRs (including live x17), FPCR/FPSR, and uc_sigmask.
                uint32_t prev = i > 0 ? w[i - 1] : 0;
                bool skip_fast = (prev == 0xD2801710u || prev == 0x52801710u ||  // movz x16/w16, #184
                                  prev == 0xD2800010u || prev == 0x52800010u);   // movz x16/w16, #0
                if (!skip_fast) svc_sites.push_back(saddr + i * 4);
              }
            }
          }
        }
      }
      at += len;
    }

    if (!svc_sites.empty()) {
      uint64_t tramp_len = vm::round_up(0x20 + svc_sites.size() * 24);
      uint64_t tramp = alloc_trampoline_near(svc_sites.front(), svc_sites.back() + 4, tramp_len);
      if (tramp && emit_svc_trampoline(tramp, tramp_len, svc_sites)) {
        if (g_nro_ranges < kMaxRoRanges) {
          g_ro_ranges[g_nro_ranges++] = {tramp, tramp + tramp_len};
        } else {
          g_cache_overflow = true;
        }
        for (size_t i = 0; i < svc_sites.size(); ++i) {
          uint32_t b_insn = 0;
          if (encode_b(svc_sites[i], tramp + 0x20 + i * 16, &b_insn)) {
            word_patches.emplace_back(svc_sites[i], b_insn);
            ++total_svc;
          }
        }
      }
    }
  }

  patch_pages_words(word_patches);
  ILOG(kLoad, "fast-svc: patched %zu svc + %zu tpidr_el0 sites in shared cache", total_svc, total_tpidr);
}


// The [lo, hi) of the __TEXT of the cache's image `name`, or {0, 0}.
vm::Range image_text(const char* name) {
  const uint64_t base = g_cache.base;
  uint32_t images[2];  // imagesOffset, imagesCount
  memcpy(images, reinterpret_cast<const void*>(base + 0x1c0), sizeof images);
  if (images[1] > 20000) return {};
  for (uint32_t idx = 0; idx < images[1]; ++idx) {
    struct { uint64_t address, mod_time, inode; uint32_t path_offset, pad; } info;
    memcpy(&info, reinterpret_cast<const void*>(base + images[0] + idx * sizeof info), sizeof info);
    if (strcmp(reinterpret_cast<const char*>(base + info.path_offset), name) != 0) continue;
    uint32_t mh[8];
    memcpy(mh, reinterpret_cast<const void*>(info.address), sizeof mh);
    if (mh[0] != 0xFEEDFACF || mh[5] > (1u << 20)) return {};
    const uint8_t* cmds = reinterpret_cast<const uint8_t*>(info.address + 32);
    for (uint32_t at = 0, k = 0; k < mh[4] && at + 8 <= mh[5]; ++k) {
      uint32_t cmd = rd<uint32_t>(cmds + at), len = rd<uint32_t>(cmds + at + 4);
      if (len < 8 || len > mh[5] - at) break;
      if (cmd == 0x19 && len >= 72 && !strncmp(reinterpret_cast<const char*>(cmds + at + 8), "__TEXT", 16)) {
        uint64_t vmaddr = rd<uint64_t>(cmds + at + 24), vmsize = rd<uint64_t>(cmds + at + 32);
        return {vmaddr, vmaddr + vmsize};
      }
      at += len;
    }
    return {};
  }
  return {};
}

// Where a core has no PAuth, each PACGA traps and ikernel computes its code in the SIGILL
// handler (kernel/isa_compat.cpp). The cache's hot ones (CoreFoundation's checks of an
// object's signed fields, libobjc's hash of a buffer: one PACGA each 8 bytes) then cost
// more in signals than all the rest of the work; patch_pacga rewrites each that traps to a
// B into a stub (kernel/pacga.h). A B reaches ±128 MiB. The cache's code comes in subcaches
// of under 128 MiB, each followed by its stubs and a gap of some MiB to the next: a region
// at the start of each gap reaches the whole subcache before it. The regions are reserved
// here, executable and read-only like the cache, and kept with it across exec, as are the
// sites rewritten to branch into them.
constexpr uint64_t kPacgaRegionBytes = 0x80000;  // 512 KiB: some 7,700 stubs
void reserve_pacga_regions() {
  g_npacga_regions = 0;
  g_pacga_sites = 0;
  g_pacga_keep = {};
  if (!isa_compat::pacga_stubs()) return;
  // corecrypto's FIPS self-test hashes its own __TEXT (tools/fwprep/cache.go: codeKeep).
  g_pacga_keep = image_text(kCoreCrypto);
  for (int i = 0; i < g_nexec_maps && g_npacga_regions < kMaxPacgaRegions; ++i) {
    const uint64_t lo = vm::round_up(g_exec_maps[i].hi);
    if (lo < vm::kSharedRegionBase || lo + kPacgaRegionBytes > vm::kNestingStart) continue;
    if (!vm::is_free(lo, kPacgaRegionBytes) || g_nro_ranges >= kMaxRoRanges) continue;
    void* mem = mmap(reinterpret_cast<void*>(lo), kPacgaRegionBytes, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (mem == MAP_FAILED) continue;
    const size_t used = pacga::emit_routine(static_cast<uint8_t*>(mem), isa_compat::generic_key());
    __builtin___clear_cache(static_cast<char*>(mem), static_cast<char*>(mem) + used);
    if (mprotect(mem, kPacgaRegionBytes, PROT_READ | PROT_EXEC) != 0) {
      munmap(mem, kPacgaRegionBytes);
      continue;
    }
    vm::mark(lo, kPacgaRegionBytes, true);
    g_ro_ranges[g_nro_ranges++] = {lo, lo + kPacgaRegionBytes};
    pacga::Region& r = g_pacga_regions[g_npacga_regions++];
    r.lo = lo;
    r.hi = lo + kPacgaRegionBytes;
    r.used.store(pacga::kRoutineBytes, std::memory_order_release);
  }
  ILOG(kLoad, "pacga: %d stub regions beside %d code mappings", g_npacga_regions, g_nexec_maps);
}

}  // namespace

namespace {
struct KnownFile { uint64_t dev, ino; char path[path::kMax]; };

// Main stack reservation shared between map_macho (to exclude it from PIE ASLR slides)
// and build_stack.
constexpr uint64_t kMainStackSize = 8 << 20;
constexpr uint64_t kMainStackTop = 0x170000000ull;
constexpr uint64_t kMainStackGuard = kMainStackTop - kMainStackSize - vm::kPage;
KnownFile g_known[16];
int g_nknown;
}  // namespace

void register_file(uint64_t dev, uint64_t ino, const char* guest_path) {
  if (g_nknown < 16) {
    // Exec restarts at slot zero. Keep identical inherited records shared
    // and write only the new C string when a path changes.
    KnownFile& file = g_known[g_nknown];
    if (file.dev != dev || file.ino != ino || strcmp(file.path, guest_path) != 0) {
      file.dev = dev;
      file.ino = ino;
      snprintf(file.path, sizeof file.path, "%s", guest_path);
    }
    ++g_nknown;
  }
}

const char* known_path(uint64_t dev, uint64_t ino) {
  for (int i = 0; i < g_nknown; ++i)
    if (static_cast<uint32_t>(g_known[i].dev) == static_cast<uint32_t>(dev) && g_known[i].ino == ino)
      return g_known[i].path;
  return nullptr;
}

const char* shared_cache_dir() {
  // iOS keeps the cache in the OS cryptex; watchOS keeps it on System; macOS uses System/Library/dyld.
  static const char* const kDirs[] = {
      "/System/Cryptexes/OS/System/Library/Caches/com.apple.dyld",
      "/System/Cryptexes/OS/System/Library/dyld",
      "/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld",
      "/System/Library/Caches/com.apple.dyld",
  };
  static const char* found = nullptr;
  if (found) return found;
  for (const char* d : kDirs) {
    char guest[path::kMax], host[path::kMax];
    snprintf(guest, sizeof guest, "%s/dyld_shared_cache_arm64e", d);
    if (path::resolve(guest, true, host) == 0 && access(host, R_OK) == 0) return found = d;
  }
  return found = kDirs[0];
}

void map_shared_cache(const char* guest_dir) {
  g_nknown = 0;
  g_cache = SharedCache{};
  g_nwr_files = 0;
  g_nwr_maps = 0;
  g_nro_ranges = 0;
  g_cache_ready = false;
  g_cache_overflow = false;
  g_nexec_maps = 0;
  snprintf(g_cache_dir, sizeof g_cache_dir, "%s", guest_dir);
  char host[path::kMax];
  if (path::resolve(guest_dir, true, host) != 0) fatal("cache dir %s", guest_dir);
  DIR* d = opendir(host);
  if (!d) fatal("cache dir %s: %s", host, strerror(errno));
  char main_path[path::kMax];
  snprintf(main_path, sizeof main_path, "%s/dyld_shared_cache_arm64e", host);
  map_cache_file(main_path, true);
  if (!g_cache.base) fatal("no shared cache at %s", main_path);
  while (dirent* e = readdir(d)) {
    if (!is_cache_file(e->d_name) || strcmp(e->d_name, "dyld_shared_cache_arm64e") == 0) continue;
    char p[path::kMax];
    snprintf(p, sizeof p, "%s/%s", host, e->d_name);
    map_cache_file(p, false);
  }
  closedir(d);
  g_cache_metal = needs_metal();
  if (g_cache_metal) {
    // An iPad's QuartzCore is the phone's, at the phone's addresses (restore_metal_compositor
    // looks before it writes). macOS has no CPU-only QuartzCore patches to undo.
    if (identity::ios()) restore_metal_compositor();
    else if (!identity::mac())
      apply_cache_words(host, gpu::kept_from("backboardd") ? "idroid-restore-apps" : "idroid-restore");
  }
  // Even GPU-backed extensions send their snapshots to the CPU window server.
  if (identity::ios() && (!gpu::present() || gpu::kept_from("backboardd"))) {
    apply_cache_words(host, "idroid-cpu");
  }
  if (identity::ios()) apply_cache_words(host, "idroid-always");
  g_cache_cpu_apps = needs_cpu_apps();
  if (g_cache_cpu_apps) apply_cache_words(host, "idroid-cpu-apps");
  if (identity::phone()) set_counter_rate();
  std::vector<vm::Range> tsd_text;
  patch_shared_cache_fast_svc(tsd_text);
  make_dynamic_region(guest_dir);
  reserve_pacga_regions();
  if (g_cache.dynamic_offset && g_cache.dynamic_size) {
    uint64_t daddr = g_cache.base + g_cache.dynamic_offset;
    uint64_t dlen = vm::round_up(g_cache.dynamic_size);
    if ((daddr & (vm::kPage - 1)) == 0 && g_nro_ranges < kMaxRoRanges) {
      g_ro_ranges[g_nro_ranges++] = {daddr, daddr + dlen};
    } else {
      g_cache_overflow = true;
    }
  }
  for (auto text : tsd_text) patch_tsd_reads(text);
  if (!g_cache_overflow && g_nro_ranges > 0) {
    std::sort(g_ro_ranges, g_ro_ranges + g_nro_ranges,
              [](const vm::Range& a, const vm::Range& b) { return a.lo < b.lo; });
    int merged = 0;
    for (int i = 0; i < g_nro_ranges; ++i) {
      if (merged > 0 && g_ro_ranges[i].lo <= g_ro_ranges[merged - 1].hi) {
        if (g_ro_ranges[i].hi > g_ro_ranges[merged - 1].hi)
          g_ro_ranges[merged - 1].hi = g_ro_ranges[i].hi;
      } else {
        g_ro_ranges[merged++] = g_ro_ranges[i];
      }
    }
    g_nro_ranges = merged;
    bool overlap = false;
    for (int m = 0; m < g_nwr_maps && !overlap; ++m) {
      uint64_t mlo = g_wr_maps[m].addr, mhi = mlo + vm::round_up(g_wr_maps[m].size);
      for (int r = 0; r < g_nro_ranges; ++r) {
        if (mlo < g_ro_ranges[r].hi && g_ro_ranges[r].lo < mhi) { overlap = true; break; }
      }
    }
    if (!overlap) {
      vm::set_ro_cache_ranges(g_ro_ranges, g_nro_ranges);
      g_cache_ready = true;
    }
  }
  ILOG(kLoad, "shared cache base %#llx size %#llx dyld %#llx entry %#llx (ro %d ranges, wr %d maps/%d files)",
       (unsigned long long)g_cache.base, (unsigned long long)g_cache.size,
       (unsigned long long)g_cache.dyld_mh, (unsigned long long)g_cache.dyld_entry,
       g_nro_ranges, g_nwr_maps, g_nwr_files);
}

void patch_pacga(uint64_t site, uint32_t insn) {
  if (!g_npacga_regions || (site >= g_pacga_keep.lo && site < g_pacga_keep.hi)) return;
  // A thread that finds another patching goes on trapping here until a later run.
  if (g_pacga_lock.test_and_set(std::memory_order_acquire)) return;
  struct Unlock {
    ~Unlock() { g_pacga_lock.clear(std::memory_order_release); }
  } unlock;
  bool code = false;
  for (int i = 0; i < g_nexec_maps && !code; ++i)
    code = site >= g_exec_maps[i].lo && site + 4 <= g_exec_maps[i].hi;
  // Another thread may have rewritten the site since this one trapped.
  if (!code || *reinterpret_cast<const uint32_t*>(site) != insn) return;
  for (int i = 0; i < g_npacga_regions; ++i) {
    pacga::Region& r = g_pacga_regions[i];
    uint64_t used = 0;
    if (!pacga::region_has_room(r, pacga::kStubBytes, &used)) continue;
    uint32_t stub[pacga::kStubBytes / 4], branch;
    const uint64_t at = r.lo + used;
    const size_t size = pacga::emit_stub(stub, at, r.lo + pacga::kRoutineEntry, site, insn);
    if (!size || !pacga::region_has_room(r, size) || !pacga::encode_b(site, at, &branch)) continue;
    // The stub first, then publish `used`, then the site word: a thread that sees
    // `branch` at `site` also sees the stub in `[r.lo + kRoutineBytes, r.lo + used)`.
    if (!vm::write_code(at, stub, size, true)) return;
    r.used.store(used + size, std::memory_order_release);
    if (!vm::write_code(site, &branch, 4, true)) return;
    ++g_pacga_sites;
    ILOG(kLoad, "pacga: %#llx -> stub %#llx (%llu sites)", (unsigned long long)site,
         (unsigned long long)at, (unsigned long long)g_pacga_sites);
    return;
  }
}

bool is_pacga_branch(uint64_t site, uint32_t insn) {
  if (!g_npacga_regions || (site >= g_pacga_keep.lo && site < g_pacga_keep.hi)) return false;
  bool code = false;
  for (int i = 0; i < g_nexec_maps && !code; ++i)
    code = site >= g_exec_maps[i].lo && site + 4 <= g_exec_maps[i].hi;
  return code && pacga::is_stub_branch(site, insn, g_pacga_regions, g_npacga_regions);
}

void reset_and_map_shared_cache(const char* guest_dir) {
  // One thread now: a lock another thread held at fork is no one's.
  g_pacga_lock.clear();
  if (g_cache_ready && g_cache_metal == needs_metal() && g_cache_cpu_apps == needs_cpu_apps() &&
      !vm::ro_cache_dirty() && strcmp(guest_dir, g_cache_dir) == 0) {
    vm::reset_keeping(g_ro_ranges, g_nro_ranges);
    g_nknown = 0;
    register_file(g_cache.dev, g_cache.ino, cache_guest_path());
    for (int f = 0; f < g_nwr_files; ++f) {
      int fd = open(g_wr_files[f], O_RDONLY | O_CLOEXEC);
      if (fd < 0) fatal("open %s: %s", g_wr_files[f], strerror(errno));
      for (int m = 0; m < g_nwr_maps; ++m) {
        if (g_wr_maps[m].file_idx != f) continue;
        const WrMap& wm = g_wr_maps[m];
        void* r = mmap(reinterpret_cast<void*>(wm.addr), wm.size, to_host_prot(wm.init_prot),
                       MAP_PRIVATE | MAP_FIXED, fd, static_cast<off_t>(wm.file_off));
        if (r == MAP_FAILED)
          fatal("remap %s @%#llx: %s", g_wr_files[f], (unsigned long long)wm.addr, strerror(errno));
        vm::mark(wm.addr, wm.size, true);
      }
      close(fd);
    }
    ILOG(kLoad, "shared cache reused (%d ro ranges kept, %d wr maps from %d files)",
         g_nro_ranges, g_nwr_maps, g_nwr_files);
    return;
  }
  vm::reset();
  vm::clear_ro_cache_dirty();
  map_shared_cache(guest_dir);
}

void rewrite_tpidrro(uint64_t addr, uint64_t len) {
  // mrs xN, tpidrro_el0 -> mov xN, x18 (guest thread pointer lives in x18);
  // mrs xN, tpidr_el0   -> mov xN, xzr (guest CPU 0; TPIDR_EL0 holds ThreadHost*).
  // Both opcodes share the top 26 bits: (w & 0xFFFFFFC0) == 0xD53BD040.
  auto* w = reinterpret_cast<uint32_t*>(addr);
  uint64_t n = len / 4, hits = 0, i = 0;
#if defined(__aarch64__)
  const uint32x4_t mask = vdupq_n_u32(0xFFFFFFC0u);
  const uint32x4_t target = vdupq_n_u32(0xD53BD040u);
  for (; i + 16 <= n; i += 16) {
    const uint32x4_t m0 = vceqq_u32(vandq_u32(vld1q_u32(w + i + 0), mask), target);
    const uint32x4_t m1 = vceqq_u32(vandq_u32(vld1q_u32(w + i + 4), mask), target);
    const uint32x4_t m2 = vceqq_u32(vandq_u32(vld1q_u32(w + i + 8), mask), target);
    const uint32x4_t m3 = vceqq_u32(vandq_u32(vld1q_u32(w + i + 12), mask), target);
    const uint32x4_t any = vorrq_u32(vorrq_u32(m0, m1), vorrq_u32(m2, m3));
    if (vmaxvq_u32(any) != 0) {
      for (uint64_t j = i; j < i + 16; ++j) {
        if ((w[j] & 0xFFFFFFE0u) == 0xD53BD060u) {
          w[j] = 0xAA1203E0u | (w[j] & 31);
          ++hits;
        } else if ((w[j] & kMrsTpidrMask) == kMrsTpidrEl0) {
          w[j] = kMovFromXzr | (w[j] & 31);
          ++hits;
        }
      }
    }
  }
#endif
  for (; i < n; ++i) {
    if ((w[i] & 0xFFFFFFE0u) == 0xD53BD060u) {
      w[i] = 0xAA1203E0u | (w[i] & 31);
      ++hits;
    } else if ((w[i] & kMrsTpidrMask) == kMrsTpidrEl0) {
      w[i] = kMovFromXzr | (w[i] & 31);
      ++hits;
    }
  }
  if (hits) {
    __builtin___clear_cache(reinterpret_cast<char*>(addr), reinterpret_cast<char*>(addr + len));
    ILOG(kLoad, "rewrote %llu tpidr reads at %#llx", (unsigned long long)hits, (unsigned long long)addr);
  }
}

// Look only in mapped dyld data segments. An absent or inconsistent section
// leaves the initial record empty and does not change whether the image loads.
static void find_dyld_info(const uint8_t* seg, uint32_t cmdsize, uint64_t mapped, Image* out) {
  const char* name = reinterpret_cast<const char*>(seg + 8);
  if (strncmp(name, "__DATA", 16) && strncmp(name, "__DATA_DIRTY", 16)) return;
  uint32_t nsects = rd<uint32_t>(seg + 64);
  if (nsects > (cmdsize - 72) / 80) return;  // segment_command_64 followed by section_64
  uint64_t base = rd<uint64_t>(seg + 24), span = rd<uint64_t>(seg + 32);
  if (mapped < base) return;
  for (uint32_t i = 0; i < nsects; ++i) {
    const uint8_t* sect = seg + 72 + i * 80;
    if (memcmp(sect, "__all_image_info", 16) || memcmp(sect + 16, seg + 8, 16)) continue;
    uint64_t addr = rd<uint64_t>(sect + 32), size = rd<uint64_t>(sect + 40);
    if (!size || size > span || addr < base || addr - base > span - size) continue;
    out->all_image_info_addr = mapped + (addr - base);
    out->all_image_info_size = size;
    return;
  }
}

// Reuse a complete thin-image probe; fat slices retain their own header read.
static bool read_macho_header(int fd, const char* guest_path, uint64_t& base, uint64_t& limit,
                              uint8_t (&hdr)[macho::kHeaderSize]) {
  if (limit < sizeof hdr) return false;
  const ssize_t got = pread(fd, hdr, sizeof hdr, 0);
  if (got >= 8) {
    uint32_t magic = be32(hdr);
    if (magic == 0xCAFEBABE || magic == 0xCAFEBABF) {
      bool wide = magic == 0xCAFEBABF;
      uint32_t n = be32(hdr + 4), entsize = wide ? 32 : 20;
      std::vector<uint8_t> arch(entsize);
      bool found = false;
      // Universal Mac binaries can carry both arm64 and arm64e. Keep the first
      // usable arm64 slice as a fallback while looking for the native arm64e one.
      const uint64_t file_size = limit;
      for (uint32_t i = 0; i < n; ++i) {
        if (pread(fd, arch.data(), entsize, 8 + static_cast<off_t>(i) * entsize) !=
            static_cast<ssize_t>(entsize))
          break;
        if (be32(arch.data()) != 0x0100000C) continue;
        uint64_t off = wide ? be64(arch.data() + 8) : be32(arch.data() + 8);
        uint64_t size = wide ? be64(arch.data() + 16) : be32(arch.data() + 12);
        bool arm64e = (be32(arch.data() + 4) & 0x00ffffff) == 2;
        if ((!found || arm64e) && off <= file_size && size <= file_size - off) {
          base = off;
          limit = size;
          found = true;
          if (arm64e || !identity::mac()) break;
        }
      }
      if (!found) return false;
      ILOG(kLoad, "fat %s: slice at %#llx+%#llx", guest_path, (unsigned long long)base,
           (unsigned long long)limit);
    } else if (got == sizeof hdr) {
      return true;
    }
  }
  // Read the selected slice, or retry a short probe as before.
  return limit >= sizeof hdr && pread(fd, hdr, sizeof hdr, static_cast<off_t>(base)) == sizeof hdr;
}

static int map_macho(const char* guest_path, uint32_t filetype, Image* out) {
  *out = Image{};
  char host[path::kMax], canonical[path::kMax];
  if (int e = path::resolve(guest_path, true, host, canonical)) return e;
  trap::VolumeAccess opening(host);
  if (!opening) return darwin::EBUSY_;
  int fd = open(host, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return darwin::err(errno);
  struct stat st;
  fstat(fd, &st);
  uint64_t base = 0, limit = st.st_size > 0 ? static_cast<uint64_t>(st.st_size) : 0;
  uint8_t hdr[macho::kHeaderSize];
  if (!read_macho_header(fd, guest_path, base, limit, hdr)) {
    close(fd);
    return 8;  // ENOEXEC
  }
  const macho::Header header = macho::parse_header(hdr);
  if (header.magic != macho::kMagic64 || header.cputype != macho::kCpuTypeArm64 ||
      header.filetype != filetype) {
    close(fd);
    return 8;  // ENOEXEC
  }
  // The header states the command table's size; it has to be in the slice, and the
  // commands inside it (XNU checks both before it reads any command).
  uint32_t ncmds = header.ncmds, sizeofcmds = header.sizeofcmds;
  if (!macho::commands_in_file(sizeofcmds, limit)) {
    close(fd);
    return 8;  // ENOEXEC
  }
  std::vector<uint8_t> command_bytes(sizeofcmds);
  uint8_t* cmds = command_bytes.data();
  if (pread(fd, cmds, sizeofcmds, static_cast<off_t>(base) + macho::kHeaderSize) !=
      static_cast<ssize_t>(sizeofcmds)) { close(fd); return 8; }
  uint64_t mh = 0, entry = 0;
  uint32_t platform = 2;
  uint8_t cdhash[20] = {};
  bool has_cdhash = false;
  const long host_page = sysconf(_SC_PAGESIZE);
  // dyld is linked at 0: slide it to a free range above the executable, as XNU does.
  // PIE executables also receive a non-zero page-aligned ASLR slide, matching XNU
  // (skipped when --probe/--poke is active so absolute guest addresses stay deterministic).
  uint64_t slide = 0, dyld_tramp = 0;
  if (filetype == 2 && (header.flags & 0x200000u /* MH_PIE */) && !probes_configured()) {
    uint64_t lo = ~0ull, hi = 0;
    for (uint32_t i = 0, off = 0; i < ncmds; ++i) {
      uint32_t cmd, size = macho::command_at(cmds, sizeofcmds, off, &cmd);
      if (!size) { close(fd); return 8; }
      if (cmd == 0x19 /* LC_SEGMENT_64 */) {
        if (size < 72 /* sizeof(segment_command_64) */) { close(fd); return 8; }
        uint64_t seg_vm = rd<uint64_t>(cmds + off + 24);
        uint64_t seg_sz = rd<uint64_t>(cmds + off + 32);
        if (seg_sz && seg_vm >= vm::kGuestLo) {
          if (seg_vm < lo) lo = seg_vm;
          if (seg_vm + seg_sz > hi) hi = seg_vm + seg_sz;
        }
      }
      off += size;
    }
    uint64_t ceiling = g_cache.base ? g_cache.base : vm::guest_hi();
    if (hi <= kMainStackGuard && kMainStackGuard < ceiling) ceiling = kMainStackGuard;
    if (lo < hi && hi + vm::kPage <= ceiling) {
      uint32_t r = 0;
      if (getrandom(&r, sizeof r, 0) != sizeof r) r = static_cast<uint32_t>(getpid());
      uint64_t max_pages = (ceiling - hi) / vm::kPage;
      uint64_t cap = max_pages < 0x400ull ? max_pages : 0x400ull;  // up to 16 MiB
      uint64_t cand = (1ull + (r % cap)) * vm::kPage;
      // Exclude any slide that would overlap the fixed main stack or its guard page.
      if (lo + cand >= kMainStackTop || hi + cand <= kMainStackGuard) slide = cand;
    }
  }
  if (filetype == 7) {
    uint64_t total = 0;
    for (uint32_t i = 0, off = 0; i < ncmds; ++i) {
      uint32_t cmd, size = macho::command_at(cmds, sizeofcmds, off, &cmd);
      if (!size) { close(fd); return 8; }
      if (cmd == 0x19 /* LC_SEGMENT_64 */) {
        if (size < 72 /* sizeof(segment_command_64) */) { close(fd); return 8; }
        uint64_t end = rd<uint64_t>(cmds + off + 24) + rd<uint64_t>(cmds + off + 32);
        if (end > total) total = end;
      }
      off += size;
    }
    uint64_t aligned_total = vm::round_up(total);
    slide = vm::allocate(aligned_total + vm::kPage, 0x104000000ull);
    if (!slide) { close(fd); return 12; }
    dyld_tramp = slide + aligned_total;
  }
  for (uint32_t i = 0, off = 0; i < ncmds; ++i) {
    uint32_t cmd, size = macho::command_at(cmds, sizeofcmds, off, &cmd);
    if (!size) { close(fd); return 8; }
    if (cmd == 0x32 /* LC_BUILD_VERSION */ && size >= 12) {
      platform = rd<uint32_t>(cmds + off + 8);
    }
    if (filetype == 2 && cmd == 0x1d /* LC_CODE_SIGNATURE */ && size >= 16) {
      const uint32_t dataoff = rd<uint32_t>(cmds + off + 8);
      const uint32_t datasize = rd<uint32_t>(cmds + off + 12);
      if (datasize >= 12 && (!limit || (dataoff <= limit && datasize <= limit - dataoff))) {
        has_cdhash = trap::codesign_parse::parse_cdhash_at(fd, base + dataoff, datasize, cdhash);
      }
    }
    if (cmd == 0x5 /* LC_UNIXTHREAD */ && size >= 16 + 34 * 8 /* flavor, count, ARM_THREAD_STATE64 */ &&
        rd<uint32_t>(cmds + off + 8) == 6 /* ARM_THREAD_STATE64 */) {
      entry = rd<uint64_t>(cmds + off + 16 + 32 * 8) + slide;  // pc after x0..x28, fp, lr, sp
    }
    if (cmd == 0x19 /* LC_SEGMENT_64 */) {
      if (size < 72 /* sizeof(segment_command_64) */) { close(fd); return 8; }
      const uint8_t* c = cmds + off;
      char name[17] = {};
      memcpy(name, c + 8, 16);
      uint64_t vmaddr = rd<uint64_t>(c + 24) + slide, vmsize = rd<uint64_t>(c + 32);
      uint64_t fileoff = rd<uint64_t>(c + 40), filesize = rd<uint64_t>(c + 48);
      uint32_t initprot = rd<uint32_t>(c + 60);
      if (vmsize && vmaddr >= vm::kGuestLo) {
        if (!vm::range_in_guest(vmaddr, vmsize)) { close(fd); return 8; }
        uint64_t mapped = 0;
        if (filesize) {
          if (base && (fileoff > limit || filesize > limit - fileoff)) { close(fd); return 8; }
          mapped = (filesize + host_page - 1) & ~(host_page - 1);
          int prot = to_host_prot(initprot) | (initprot ? PROT_READ : 0);
          void* r = mmap(reinterpret_cast<void*>(vmaddr), mapped, prot | PROT_WRITE,
                         MAP_PRIVATE | MAP_FIXED, fd, static_cast<off_t>(base + fileoff));
          if (r == MAP_FAILED) { close(fd); return darwin::err(errno); }
          if (mapped > filesize) memset(reinterpret_cast<void*>(vmaddr + filesize), 0, mapped - filesize);
          if (initprot & 4) {
            rewrite_tpidrro(vmaddr, filesize);
            // write_code restores permissions a whole guest page at a time.
            // A short segment can end on a 4 KiB host boundary inside one.
            if (!fileoff && prot == (PROT_READ | PROT_EXEC) && vmaddr == vm::round_down(vmaddr))
              isa_compat::note_image(vmaddr, mapped == vm::round_down(mapped) ? filesize : vm::round_down(mapped));
            if (filetype == 7 && dyld_tramp) {
              // Rewrite standalone /usr/lib/dyld's svc #0x80 sites to the adjacent trampoline page.
              auto* w = reinterpret_cast<uint32_t*>(vmaddr);
              uint64_t nw = filesize / 4;
              std::vector<uint64_t> sites;
              for (uint64_t k = 0; k + 1 < nw; ++k) {
                if (w[k] == kSvcInsn && is_safe_svc_next(w[k + 1])) sites.push_back(vmaddr + k * 4);
              }
              constexpr size_t kMaxOnePage = (vm::kPage - 0x20) / 24;
              if (!sites.empty() && sites.size() <= kMaxOnePage &&
                  emit_svc_trampoline(dyld_tramp, vm::kPage, sites)) {
                for (size_t k = 0; k < sites.size(); ++k) {
                  uint32_t b_insn = 0;
                  if (encode_b(sites[k], dyld_tramp + 0x20 + k * 16, &b_insn)) {
                    *reinterpret_cast<uint32_t*>(sites[k]) = b_insn;
                  }
                }
                __builtin___clear_cache(reinterpret_cast<char*>(vmaddr),
                                        reinterpret_cast<char*>(vmaddr + filesize));
                ILOG(kLoad, "fast-svc: patched %zu svc sites in dyld @%#llx", sites.size(),
                     (unsigned long long)dyld_tramp);
                dyld_tramp = 0;  // consumed
              }
            }
          }
          mprotect(r, mapped, prot);
          if (fileoff == 0) mh = vmaddr;
        }
        if (vmsize > mapped) {
          void* r = mmap(reinterpret_cast<void*>(vmaddr + mapped), vmsize - mapped,
                         to_host_prot(initprot), MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
          if (r == MAP_FAILED) { close(fd); return darwin::err(errno); }
        }
        vm::mark(vmaddr, vmsize, true);
        memobj::bump_maps_gen();
        if (filetype == 7 && !out->all_image_info_addr) find_dyld_info(c, size, vmaddr, out);
        ILOG(kLoad, "exe %s %#llx+%#llx prot %u", name, (unsigned long long)vmaddr,
             (unsigned long long)vmsize, initprot);
      }
    }
    off += size;
  }
  close(fd);
  if (!mh) return 8;
  out->mh = mh;
  out->entry = entry;
  out->platform = platform;
  out->has_cdhash = has_cdhash;
  if (has_cdhash) memcpy(out->cdhash, cdhash, sizeof cdhash);
  else memset(out->cdhash, 0, sizeof out->cdhash);
  if (filetype == 2 && platform) g_platform = platform;
  const uint32_t dev = static_cast<uint32_t>(trap::volume_dev(host));
  register_file(dev, st.st_ino, canonical);
  out->dev = dev;
  out->ino = st.st_ino;
  return 0;
}

int map_executable(const char* guest_path, Image* out) { return map_macho(guest_path, 2, out); }
int map_dylinker(const char* guest_path, Image* out) { return map_macho(guest_path, 7, out); }

uint64_t build_stack(const Image& exe, const char* guest_path, int argc, const char* const* argv,
                     const char* const* envp, uint64_t* stack_lo, uint64_t* stack_hi, uint32_t main_thread_port) {
  // iOS: a 1 MiB main stack just below the shared region's neighbourhood; we take 8 MiB.
  constexpr uint64_t kSize = kMainStackSize;
  constexpr uint64_t kTop = kMainStackTop;
  uint64_t lo = kTop - kSize;
  if (!vm::is_free(lo - vm::kPage, kSize + vm::kPage)) fatal("stack range taken");
  vm::mark(lo - vm::kPage, kSize + vm::kPage, true);  // guard page stays PROT_NONE
  if (mmap(reinterpret_cast<void*>(lo), kSize, PROT_READ | PROT_WRITE,
           MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED)
    fatal("stack: %s", strerror(errno));
  memobj::bump_maps_gen();
  *stack_lo = lo;
  *stack_hi = kTop;

  uint64_t rnd[6];
  if (getrandom(rnd, sizeof rnd, 0) != sizeof rnd) memset(rnd, 0, sizeof rnd);
  // XNU populates apple[0] executable_path from vn_getpath(imgp->ip_vp) — the canonical
  // symlink-resolved path (e.g. /private/var/containers/...) rather than the unresolved
  // caller path (/var/containers/...). Frameworks such as Meta's PNGraphQLModel match
  // _dyld_get_image_name(i) against NSBundle.mainBundle.bundlePath (which is canonicalized);
  // passing /var/... caused every app-bundle image to miss the prefix check.
  char host[path::kMax], canonical[path::kMax];
  const char* exe_path =
      path::resolve(guest_path, true, host, canonical) == 0 ? canonical : guest_path;
  char exec_apple[path::kMax + 32];
  snprintf(exec_apple, sizeof exec_apple, "executable_path=%s", exe_path);
  char apple[12][160];
  int napple = 0;
  snprintf(apple[napple++], 160, "ptr_munge=0x%llx", (unsigned long long)rnd[0]);
  snprintf(apple[napple++], 160, "main_stack=0x%llx,0x%llx,0x%llx,0x%llx",
           (unsigned long long)kTop, (unsigned long long)kSize, (unsigned long long)lo, 0ull);
  snprintf(apple[napple++], 160, "executable_file=0x%llx,0x%llx", (unsigned long long)exe.dev,
           (unsigned long long)exe.ino);
  snprintf(apple[napple++], 160, "dyld_file=0x%llx,0x%llx", (unsigned long long)g_cache.dev,
           (unsigned long long)g_cache.ino);
  char cdhash_hex[41];
  if (exe.has_cdhash) {
    static constexpr char kHex[] = "0123456789abcdef";
    for (int k = 0; k < 20; ++k) {
      cdhash_hex[k * 2 + 0] = kHex[(exe.cdhash[k] >> 4) & 0xfu];
      cdhash_hex[k * 2 + 1] = kHex[exe.cdhash[k] & 0xfu];
    }
    cdhash_hex[40] = '\0';
  } else {
    memset(cdhash_hex, '0', 40);
    cdhash_hex[40] = '\0';
  }
  snprintf(apple[napple++], 160, "executable_cdhash=%s", cdhash_hex);
  snprintf(apple[napple++], 160, "executable_boothash=%040llx", 0ull);
  snprintf(apple[napple++], 160, "arm64e_abi=os");
  snprintf(apple[napple++], 160, "th_port=0x%x", main_thread_port);
  snprintf(apple[napple++], 160, "stack_guard=0x%llx", (unsigned long long)(rnd[1] & ~0xFFull));
  snprintf(apple[napple++], 160, "malloc_entropy=0x%llx,0x%llx", (unsigned long long)rnd[2],
           (unsigned long long)rnd[3]);

  int nenv = 0;
  while (envp && envp[nenv]) ++nenv;

  // Strings at the top, then the pointer block below them.
  uint64_t sp = kTop;
  auto push_str = [&](const char* s) {
    size_t n = strlen(s) + 1;
    sp -= n;
    memcpy(reinterpret_cast<void*>(sp), s, n);
    return sp;
  };
  uint64_t* ptrs = static_cast<uint64_t*>(alloca(sizeof(uint64_t) * (argc + nenv + napple + 8)));
  int np = 0;
  ptrs[np++] = exe.mh;
  ptrs[np++] = static_cast<uint64_t>(argc);
  for (int i = 0; i < argc; ++i) ptrs[np++] = push_str(argv[i]);
  ptrs[np++] = 0;
  for (int i = 0; i < nenv; ++i) ptrs[np++] = push_str(envp[i]);
  ptrs[np++] = 0;
  ptrs[np++] = push_str(exec_apple);
  for (int i = 0; i < napple; ++i) ptrs[np++] = push_str(apple[i]);
  ptrs[np++] = 0;
  sp &= ~15ull;
  sp -= np * 8;
  sp &= ~15ull;
  memcpy(reinterpret_cast<void*>(sp), ptrs, np * 8);
  return sp;
}

}  // namespace idroid::loader
