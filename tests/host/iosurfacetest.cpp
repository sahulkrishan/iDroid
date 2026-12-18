// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of iosurface::layout (kernel/iosurface.cpp): callers (such as cameracaptured's
// LUT/curve buffers) may size an IOSurface to the end of the last row's elements without
// trailing stride padding ((rows - 1) * stride + row_bytes, or row_bytes for a 1-row surface),
// while omitted sizes still derive full rows * stride and short strides/sizes are refused.
//   scripts/test-host.sh
#include <fcntl.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "../../kernel/gpu.h"
#include "../../kernel/iosurface.h"
#include "../../kernel/ipc.h"
#include "../../kernel/path.h"
#include "../../kernel/shm.h"
#include "../../kernel/vm.h"

namespace idroid {
char g_exe_path[1024] = "iosurfacetest";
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
namespace path {
static char g_shm_dir[256];  // of this run alone (main)
const char* shm_dir() { return g_shm_dir; }
}  // namespace path
namespace shm {
static std::mutex g_shm_cv_mtx;
static std::condition_variable g_shm_cv;
static std::atomic<uint64_t> g_lock_acquires{0};
static std::atomic<int> g_locks_held{0};
static std::atomic<int> g_quiesce_active{0};
void* alloc(size_t n) { return calloc(1, n); }
QuiesceGuard::QuiesceGuard() { g_quiesce_active.fetch_add(1, std::memory_order_relaxed); }
QuiesceGuard::~QuiesceGuard() { g_quiesce_active.fetch_sub(1, std::memory_order_relaxed); }
void Lock::lock() {
  std::unique_lock<std::mutex> lk(g_shm_cv_mtx);
  g_shm_cv.wait(lk, [&] { return s_.load(std::memory_order_relaxed) == 0; });
  s_.store(1, std::memory_order_release);
  g_lock_acquires.fetch_add(1, std::memory_order_relaxed);
  g_locks_held.fetch_add(1, std::memory_order_relaxed);
}
void Lock::unlock() {
  {
    std::lock_guard<std::mutex> lk(g_shm_cv_mtx);
    s_.store(0, std::memory_order_release);
    g_locks_held.fetch_sub(1, std::memory_order_relaxed);
  }
  g_shm_cv.notify_all();
}
}  // namespace shm
namespace vm {
static std::atomic<int> g_release_calls{0};
static std::atomic<uint64_t> g_last_released_addr{0};
static std::atomic<uint64_t> g_last_released_len{0};
uint64_t allocate(uint64_t len, uint64_t, uint64_t) {
  void* p = mmap(nullptr, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  return p == MAP_FAILED ? 0 : reinterpret_cast<uint64_t>(p);
}
void release(uint64_t addr, uint64_t len) {
  g_last_released_addr.store(addr, std::memory_order_relaxed);
  g_last_released_len.store(len, std::memory_order_relaxed);
  g_release_calls.fetch_add(1, std::memory_order_relaxed);
  munmap(reinterpret_cast<void*>(addr), len);
}
}  // namespace vm
namespace ipc {
uint32_t g_next_port = 0;
mig::Kobj kobject_of(uint32_t, uint64_t*) { return mig::Kobj::kNone; }
uint32_t kobject_port(mig::Kobj, uint64_t) { return g_next_port; }
}  // namespace ipc
namespace gpu {
// The GPU host's alignment of linear images' rows, as the device info gives it (64: none).
uint32_t g_rows = 64;
int g_ram_fd = -1;
uint64_t g_ram_size = 0;
uint32_t surface_row_alignment() { return g_rows; }
bool surface_ram(int* fd, uint64_t* size) {
  if (g_ram_fd < 0) return false;
  *fd = g_ram_fd;
  *size = g_ram_size;
  return true;
}
bool surface_gone(uint32_t) { return true; }
void surface_lock(uint32_t, bool) {}
}  // namespace gpu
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

int main() {
  // 514x514 RGBA with 32-byte aligned stride (2080) and tight last-row alloc_size (513*2080 + 514*4).
  {
    iosurface::Props p{};
    p.width = 514;
    p.height = 514;
    p.pixel_format = 0x52474241;  // 'RGBA'
    p.bytes_per_row = 2080;
    p.alloc_size = 0x105028;
    check(iosurface::layout(p), "514x514 RGBA tight last row accepted");
    check(p.bytes_per_element == 4 && p.bytes_per_row == 2080, "514x514 RGBA keeps bpe/bpr");
    check(p.alloc_size == vm::round_up(0x105028), "514x514 RGBA page-rounded alloc_size");
  }
  {
    iosurface::Props p{};
    p.width = 514;
    p.height = 514;
    p.pixel_format = 0x52474241;
    p.bytes_per_row = 2080;
    p.alloc_size = 0x105027;  // 1 byte short of last row
    check(!iosurface::layout(p), "514x514 RGBA 1 byte short refused");
  }

  // 360x1 A008 with omitted stride (derived 384) and exact single-row alloc_size 0x168 (360).
  {
    iosurface::Props p{};
    p.width = 360;
    p.height = 1;
    p.pixel_format = 0x41303038;  // 'A008'
    p.alloc_size = 0x168;
    check(iosurface::layout(p), "360x1 A008 tight single row accepted");
    check(p.bytes_per_element == 1 && p.bytes_per_row == 384, "360x1 A008 derives bpe=1 bpr=384");
    check(p.alloc_size == vm::kPage, "360x1 A008 rounds alloc_size to page");
  }
  {
    iosurface::Props p{};
    p.width = 360;
    p.height = 1;
    p.pixel_format = 0x41303038;
    p.alloc_size = 0x167;  // 1 byte short
    check(!iosurface::layout(p), "360x1 A008 1 byte short refused");
  }

  // Explicit stride narrower than a row's elements must be refused.
  {
    iosurface::Props p{};
    p.width = 514;
    p.height = 514;
    p.pixel_format = 0x52474241;
    p.bytes_per_row = 2052;  // < 514 * 4 = 2056
    p.alloc_size = 0x200000;
    check(!iosurface::layout(p), "stride narrower than row_bytes refused");
  }

  // Omitted alloc_size still derives full rows * stride (including tiled elements).
  {
    iosurface::Props p{};
    p.width = 35;
    p.height = 33;
    p.plane_count = 1;
    p.planes[0] = {35, 33, 0, 0, 0, 2048, 16, 16};
    check(iosurface::layout(p), "tiled plane derives full extent");
    check(p.planes[0].bytes_per_row == 3 * 2048 && p.planes[0].size == 3 * 3 * 2048,
          "tiled plane stride and size");
    check(p.alloc_size == vm::round_up(3 * 3 * 2048), "tiled plane alloc_size");
  }

  // Multi-plane surface with tight last-row plane sizes keeps explicit offsets.
  {
    iosurface::Props p{};
    p.width = 100;
    p.height = 2;
    p.plane_count = 2;
    p.planes[0] = {100, 2, 0, 128, 128 + 100, 1, 1, 1};
    p.planes[1] = {50, 1, 256, 128, 100, 2, 1, 1};
    p.alloc_size = 256 + 100;
    check(iosurface::layout(p), "multi-plane tight last rows accepted");
    check(p.alloc_size == vm::kPage, "multi-plane alloc_size rounded to page");
  }

  // Raw 1D alloc_size-only surface (0x0 dimensions).
  {
    iosurface::Props p{};
    p.alloc_size = 4096;
    check(iosurface::layout(p), "0x0 alloc_size-only surface accepted");
    check(p.alloc_size == vm::kPage, "0x0 alloc_size rounded to page");
  }

  // Overflow in row_bytes or rows * stride must be refused.
  {
    iosurface::Props p{};
    p.width = std::numeric_limits<uint64_t>::max();
    p.height = 2;
    p.bytes_per_element = 4;
    check(!iosurface::layout(p), "overflowing width * bpe refused");
  }
  {
    iosurface::Props p{};
    p.width = 16;
    p.height = std::numeric_limits<uint64_t>::max();
    p.bytes_per_element = 4;
    p.bytes_per_row = 64;
    check(!iosurface::layout(p), "overflowing rows * stride refused");
  }

  // A tight size whose last row ends on a page boundary is backed to the end of that row's
  // padding: the GPU's copy of the surface moves whole rows at their stride.
  {
    iosurface::Props p{};
    p.width = 128;
    p.height = 43;
    p.pixel_format = 0x42475241;  // 'BGRA'
    p.bytes_per_row = 768;
    p.alloc_size = 32768;  // 42 * 768 + 128 * 4: two pages exactly
    check(iosurface::layout(p), "128x43 BGRA tight to a page boundary accepted");
    check(p.alloc_size >= 43 * 768 && p.alloc_size == vm::round_up(43 * 768),
          "128x43 BGRA backed to full rows");
  }
  {
    iosurface::Props p{};
    p.plane_count = 1;
    p.planes[0] = {128, 43, 0, 768, 32768, 4, 1, 1};
    p.alloc_size = 32768;
    check(iosurface::layout(p) && p.alloc_size == vm::round_up(43 * 768),
          "tight plane to a page boundary backed to full rows");
  }

  // A format whose element size is a guess keeps the creator's stride, held to full rows.
  {
    iosurface::Props p{};
    p.width = 640;
    p.height = 2;
    p.pixel_format = 0x00000018;  // 24-bit RGB: 3 bytes an element, not the guessed 4
    p.bytes_per_row = 1920;
    p.alloc_size = 3840;
    check(iosurface::layout(p) && p.bytes_per_row == 1920, "640x2 24RGB keeps its 1920-byte stride");
  }
  {
    iosurface::Props p{};
    p.width = 640;
    p.height = 2;
    p.pixel_format = 0x00000018;
    p.bytes_per_row = 1920;
    p.alloc_size = 3839;
    check(!iosurface::layout(p), "640x2 24RGB short of full rows refused");
  }
  // A GPU host whose linear images take rows of 256 bytes in place (Turnip, RADV): the rows and
  // plane offsets IOSurface works out are multiples of 256, as the bundle's placeInPlace needs.
  gpu::g_rows = 256;
  {
    iosurface::Props p{};
    p.width = 1179;  // a phone's full width: 4716 bytes of BGRA a row
    p.height = 10;
    p.pixel_format = 0x42475241;  // 'BGRA'
    check(iosurface::layout(p), "1179x10 BGRA at 256");
    check(p.bytes_per_row == 4864 && p.alloc_size == vm::round_up(4864 * 10),
          "1179x10 BGRA rows aligned to 256");
  }
  {
    iosurface::Props p{};
    p.width = 100;
    p.height = 3;
    p.pixel_format = 0x34323076;  // '420v'
    check(iosurface::layout(p), "100x3 420v at 256");
    check(p.planes[0].bytes_per_row == 256 && p.planes[1].bytes_per_row == 256 &&
              p.planes[1].offset == 768,
          "420v rows and second plane's offset aligned to 256");
  }
  {
    // A creator's own stride is kept, aligned or not.
    iosurface::Props p{};
    p.width = 514;
    p.height = 514;
    p.pixel_format = 0x52474241;
    p.bytes_per_row = 2080;
    p.alloc_size = 0x105028;
    check(iosurface::layout(p) && p.bytes_per_row == 2080, "explicit stride kept at 256");
  }
  {
    // A single row sized to its elements still fits a wider derived stride.
    iosurface::Props p{};
    p.width = 360;
    p.height = 1;
    p.pixel_format = 0x41303038;  // 'A008'
    p.alloc_size = 0x168;
    check(iosurface::layout(p) && p.bytes_per_row == 512, "360x1 A008 derives bpr=512 at 256");
  }
  // A layout that fits at 64 bytes but not at the host's wider rows keeps its 64-byte layout
  // (the surface is then a copy for the GPU), never refused and never overlapping.
  {
    // A first plane with its stride left out before a second plane at an offset the creator gave:
    // 256-byte rows would run the first plane's second row into the second plane.
    iosurface::Props p{};
    p.plane_count = 2;
    p.planes[0] = {128, 2, 0, 0, 0, 1, 1, 1};
    p.planes[1] = {64, 1, 256, 0, 0, 1, 1, 1};
    check(iosurface::layout(p), "explicit second plane offset at 256");
    check(p.planes[0].bytes_per_row == 128 && p.planes[0].size == 256 && p.planes[1].offset == 256,
          "first plane keeps 64-byte rows before an explicit offset");
  }
  {
    // Two rows sized to the last row's elements at 64-byte rows: 128 + 100.
    iosurface::Props p{};
    p.width = 100;
    p.height = 2;
    p.pixel_format = 0x41303038;  // 'A008'
    p.alloc_size = 228;
    check(iosurface::layout(p) && p.bytes_per_row == 128, "100x2 A008 of 228 bytes keeps 64-byte rows");
  }
  {
    // A whole surface's size the creator gave for two planes at 64-byte rows.
    iosurface::Props p{};
    p.plane_count = 2;
    p.planes[0] = {100, 2, 0, 0, 0, 1, 1, 1};
    p.planes[1] = {50, 1, 0, 0, 0, 2, 1, 1};
    p.alloc_size = 384;  // 2 * 128, then 128
    check(iosurface::layout(p) && p.planes[0].bytes_per_row == 128 && p.planes[1].offset == 256,
          "two planes in 384 bytes keep 64-byte rows");
  }
  {
    // A single row sized to its elements fits 256-byte rows: no fallback needed.
    iosurface::Props p{};
    p.width = 128;
    p.height = 1;
    p.pixel_format = 0x41303038;
    p.alloc_size = 128;
    check(iosurface::layout(p) && p.bytes_per_row == 256, "128x1 A008 of 128 bytes at 256");
  }
  gpu::g_rows = 64;

  // Lossless-compression formats arrive from the guest with 16x16 compressed-tile plane
  // geometry and a compressed size estimate; they are served as their linear equivalents
  // with linear strides/element sizes (#949, #1045).
  {
    iosurface::Props p{};
    p.width = 1088;
    p.height = 1984;
    p.pixel_format = 0x26424741;  // '&BGA'
    p.plane_count = 1;
    p.planes[0] = {1088, 1984, 0, 0, 0x85cf40, 1024, 16, 16};
    p.planes[0].ext_right = 4;
    p.alloc_size = 0x85cf40;
    check(iosurface::layout(p) && p.pixel_format == 0x42475241 && p.plane_count == 0 &&
              p.bytes_per_element == 4 && p.element_width == 1 && p.element_height == 1 &&
              p.bytes_per_row == 1088 * 4 && p.planes[0].ext_right == 0,
          "&BGA strips 16x16 tile geometry and serves linear BGRA");
  }
  {
    iosurface::Props p{};
    p.width = 576;
    p.height = 2048;
    p.pixel_format = 0x26526841;  // '&RhA'
    p.plane_count = 1;
    p.planes[0] = {576, 2048, 0, 0, 0x910040, 2048, 16, 16};
    p.alloc_size = 0x910040;
    check(iosurface::layout(p) && p.pixel_format == 0x52476841 && p.plane_count == 0 &&
              p.bytes_per_element == 8 && p.element_width == 1 && p.element_height == 1 &&
              p.bytes_per_row == 576 * 8,
          "&RhA strips 16x16 tile geometry and serves linear RGhA");
  }
  {
    iosurface::Props p{};
    p.width = 1536;
    p.height = 1536;
    p.pixel_format = 0x26773372;  // '&w3r'
    p.plane_count = 1;
    p.planes[0] = {1536, 1536, 0, 98304, 9584640, 1024, 16, 16};
    p.alloc_size = 9584640;
    check(iosurface::layout(p) && p.pixel_format == 0x77333072 && p.plane_count == 0 &&
              p.bytes_per_element == 4 && p.element_width == 1 && p.element_height == 1 &&
              p.bytes_per_row == 1536 * 4,
          "&w3r strips 16x16 tile geometry (98304 -> 6144 bpr) and serves linear w30r");
  }
  {
    // The reported #1045 request (1488x2266, alloc estimate 0xd25d28): linear stride
    // pads 5952 -> 6144 at 256-byte host alignment.
    iosurface::Props p{};
    p.width = 1488;
    p.height = 2266;
    p.pixel_format = 0x26773372;  // '&w3r'
    p.plane_count = 1;
    p.planes[0] = {1488, 2266, 0, 95232, 0xd25d28, 1024, 16, 16};
    p.alloc_size = 0xd25d28;
    check(iosurface::layout(p) && p.pixel_format == 0x77333072 && p.bytes_per_row == 5952 &&
              p.alloc_size == vm::round_up(5952ull * 2266),
          "&w3r 1488x2266 derives 5952 bpr at 64-byte alignment");
    gpu::g_rows = 256;
    iosurface::Props q{};
    q.width = 1488;
    q.height = 2266;
    q.pixel_format = 0x26773372;  // '&w3r'
    q.plane_count = 1;
    q.planes[0] = {1488, 2266, 0, 95232, 0xd25d28, 1024, 16, 16};
    q.alloc_size = 0xd25d28;
    check(iosurface::layout(q) && q.pixel_format == 0x77333072 && q.bytes_per_row == 6144 &&
              q.alloc_size == vm::round_up(6144ull * 2266),
          "&w3r 1488x2266 derives 6144 bpr at 256-byte alignment");
    gpu::g_rows = 64;
  }
  {
    // '&b38' as WebKit's GPU process asks for it on device: two planes in
    // compressed 16x16 tiles (1024/256 bytes per element), the whole alloc the
    // compressed estimate.
    iosurface::Props p{};
    p.width = 1170;
    p.height = 2097;
    p.pixel_format = 0x26623338;  // '&b38'
    p.plane_count = 2;
    p.planes[0] = {1170, 2097, 0, 0, 10264576, 1024, 16, 16};
    p.planes[1] = {1170, 2097, 10264576, 0, 2762752, 256, 16, 16};
    p.alloc_size = 0xc6e608;
    check(iosurface::layout(p) && p.pixel_format == 0x62336138 && p.plane_count == 2 &&
              p.planes[0].bytes_per_element == 4 && p.planes[1].bytes_per_element == 1 &&
              p.planes[0].element_width == 1 && p.planes[1].element_width == 1 &&
              p.planes[0].bytes_per_row == 4736 && p.planes[1].bytes_per_row == 1216 &&
              p.alloc_size == vm::round_up(4736ull * 2097 + 1216ull * 2097),
          "&b38 strips 16x16 tile geometry and serves linear two-plane b3a8");
  }
  {
    // '&20h' as PhotosPosterProvider asks for it (#2131): one plane in 16x16
    // compressed tiles of 1024 bytes (4 a pixel), the whole alloc the compressed
    // estimate. Its linear equivalent is 2C0h, two 16-bit half components.
    iosurface::Props p{};
    p.width = 1024;
    p.height = 1536;
    p.pixel_format = 0x26323068;  // '&20h'
    p.plane_count = 1;
    p.planes[0] = {1024, 1536, 0, 0, 0x610900, 1024, 16, 16};
    p.alloc_size = 0x610900;
    check(iosurface::layout(p) && p.pixel_format == 0x32433068 && p.plane_count == 0 &&
              p.bytes_per_element == 4 && p.element_width == 1 && p.element_height == 1 &&
              p.bytes_per_row == 1024 * 4,
          "&20h strips 16x16 tile geometry and serves linear 2C0h");
  }
  {
    // Unmapped '&8v0' with an alloc too small for generic layout: method() must answer
    // Unsupported (the retry-as-linear signal), not BadArgument from layout.
    iosurface::Props p{};
    p.width = 1170;
    p.height = 2097;
    p.pixel_format = 0x26387630;  // '&8v0'
    p.plane_count = 2;
    p.planes[0] = {1170, 2097, 0, 0, 0, 1024, 16, 16};
    p.planes[1] = {585, 1049, 0, 0, 0, 512, 16, 16};
    p.alloc_size = 1;
    std::vector<uint64_t> out;
    std::vector<uint8_t> struct_out;
    check(iosurface::method(0, {}, "", &p, out, struct_out) == static_cast<int32_t>(0xe00002c7),
          "unmapped &8v0 answers Unsupported before layout");
  }

  // Extended-border 4K 10-bit 'x420' surface (VideoToolbox HEVC Main 10 pattern):
  // IOSurfacePlaneBase is the backing start (including top/left extended pixels) while
  // IOSurfacePlaneOffset points to visible pixel (0, 0) and IOSurfacePlaneSize covers the
  // full extended plane starting at base.
  {
    iosurface::Props p{};
    p.width = 3840;
    p.height = 2160;
    p.pixel_format = 0x78343230;  // 'x420'
    p.bytes_per_row = 12612;
    p.bytes_per_element = 1;
    p.alloc_size = 0x19fae00;
    p.plane_count = 2;
    p.planes[0] = {3840, 2160, 0x7c280, 7936, 0x1151000, 2, 1, 1, 0x200, true};
    p.planes[1] = {1920, 1080, 0x118f280, 7936, 0x8a8800, 4, 1, 1, 0x1151200, true};
    gpu::g_rows = 256;
    check(iosurface::layout(p), "4K x420 with extended borders and IOSurfacePlaneBase accepted");
    check(p.planes[0].base == 0x200 && p.planes[0].offset == 0x7c280 &&
              p.planes[1].base == 0x1151200 && p.planes[1].offset == 0x118f280,
          "4K x420 keeps plane bases and visible offsets");
    gpu::g_rows = 64;
  }
  {
    // Plane base after plane offset must be refused.
    iosurface::Props p{};
    p.plane_count = 1;
    p.planes[0] = {64, 64, 0x100, 128, 0x4000, 2, 1, 1, 0x200, true};
    p.alloc_size = 0x8000;
    check(!iosurface::layout(p), "plane base > plane offset refused");
  }
  {
    // Plane size too small for (offset - base) + visible rows must be refused.
    iosurface::Props p{};
    p.plane_count = 1;
    p.planes[0] = {64, 4, 0x200, 128, 0x100 + 3 * 128 + 127, 2, 1, 1, 0x100, true};
    p.alloc_size = 0x4000;
    check(!iosurface::layout(p), "plane size short of lead + visible rows refused");
  }
  {
    // Plane base == 0 with non-zero offset (border starting at byte 0).
    iosurface::Props p{};
    p.plane_count = 1;
    p.planes[0] = {64, 4, 0x100, 128, 0x100 + 4 * 128, 2, 1, 1, 0, true};
    p.alloc_size = 0x100 + 4 * 128;
    check(iosurface::layout(p), "plane base=0 with non-zero offset accepted");
  }
  {
    // Single-plane surface with extended pixels (non-zero IOSurfaceOffset).
    iosurface::Props p{};
    p.width = 640;
    p.height = 360;
    p.pixel_format = 0x42475241;  // 'BGRA'
    p.bytes_per_row = 3072;
    p.bytes_per_element = 4;
    p.offset = 0x30100;
    p.alloc_size = 0x16e040;
    check(iosurface::layout(p) && p.offset == 0x30100, "single-plane BGRA with IOSurfaceOffset accepted");
  }
  {
    // Single-plane surface with IOSurfaceOffset exceeding alloc_size must be refused.
    iosurface::Props p{};
    p.width = 640;
    p.height = 360;
    p.pixel_format = 0x42475241;
    p.bytes_per_row = 3072;
    p.bytes_per_element = 4;
    p.offset = 0x30100;
    p.alloc_size = 0x30100 + 359 * 3072 + 640 * 4 - 1;
    check(!iosurface::layout(p), "single-plane BGRA short of offset + visible rows refused");
  }
  {
    // Second plane with explicit IOSurfacePlaneBase == 0 aliasing plane 0 must be refused
    // under both default (64B) and wider host (256B) alignment.
    for (uint64_t align : {64ull, 256ull}) {
      iosurface::Props p{};
      p.plane_count = 2;
      p.planes[0] = {16, 4, 0, 64, 256, 1, 1, 1, 0, true};
      p.planes[1] = {16, 4, 0, 64, 256, 1, 1, 1, 0, true};
      p.alloc_size = 512;
      gpu::g_rows = align;
      check(!iosurface::layout(p), "explicit zero base on second plane aliasing plane 0 refused");
    }
    gpu::g_rows = 64;
  }
  {
    // Planar surfaces ignore top-level IOSurfaceOffset so reply() never publishes an
    // unchecked out-of-bounds offset.
    iosurface::Props p{};
    p.width = 64;
    p.height = 64;
    p.pixel_format = 0x78343230;  // 'x420'
    p.offset = 0xdead0000;
    p.plane_count = 2;
    p.planes[0] = {64, 64, 0, 128, 64 * 128, 2, 1, 1, 0, false};
    p.planes[1] = {32, 32, 64 * 128, 128, 32 * 128, 4, 1, 1, 0, false};
    check(iosurface::layout(p) && p.offset == 0,
          "planar surface clears unchecked top-level IOSurfaceOffset");
  }

  // CMPhoto odd-height 4:2:0 JPEG decode ('420f' 1216x2633 with ext_bottom=1 on luma):
  // explicit bpr/size/offsets must be preserved under both 64B and 256B host alignment.
  for (uint64_t align : {64ull, 256ull}) {
    gpu::g_rows = align;
    iosurface::Props p{};
    p.width = 1216;
    p.height = 2633;
    p.pixel_format = 0x34323066;  // '420f'
    p.plane_count = 2;
    p.planes[0] = {1216, 2633, 0, 1216, 2634ull * 1216, 1, 1, 1};
    p.planes[0].ext_bottom = 1;
    p.planes[1] = {608, 1317, 2634ull * 1216, 1216, 1317ull * 1216, 2, 1, 1};
    p.alloc_size = (2634ull + 1317ull) * 1216;
    check(iosurface::layout(p) && p.planes[0].bytes_per_row == 1216 &&
              p.planes[0].size == 2634ull * 1216 && p.planes[0].offset == 0 &&
              p.planes[0].base == 0 && p.planes[0].ext_bottom == 1 &&
              p.planes[1].offset == 2634ull * 1216 && p.planes[1].size == 1317ull * 1216,
          align == 64 ? "420f 1216x2633 ext_bottom=1 preserves explicit layout at 64B"
                      : "420f 1216x2633 ext_bottom=1 preserves explicit layout at 256B");
  }
  gpu::g_rows = 64;

  // 4K 10-bit 'x420' with IOSurfacePlaneBase and all four extended borders set:
  // lead (offset - base) must not be double-counted against ext_top.
  {
    iosurface::Props p{};
    p.width = 3840;
    p.height = 2160;
    p.pixel_format = 0x78343230;  // 'x420'
    p.bytes_per_row = 12612;
    p.bytes_per_element = 1;
    p.alloc_size = 0x19fae00;
    p.plane_count = 2;
    p.planes[0] = {3840, 2160, 0x7c280, 7936, 0x1151000, 2, 1, 1, 0x200, true, true};
    p.planes[0].ext_left = p.planes[0].ext_right = p.planes[0].ext_top = p.planes[0].ext_bottom = 64;
    p.planes[1] = {1920, 1080, 0x118f280, 7936, 0x8a8800, 4, 1, 1, 0x1151200, true, true};
    p.planes[1].ext_left = p.planes[1].ext_right = p.planes[1].ext_top = p.planes[1].ext_bottom = 32;
    check(iosurface::layout(p) && p.planes[0].base == 0x200 && p.planes[0].offset == 0x7c280 &&
              p.planes[0].ext_left == 64 && p.planes[0].ext_right == 64 &&
              p.planes[0].ext_top == 64 && p.planes[0].ext_bottom == 64 &&
              p.planes[1].ext_left == 32 && p.planes[1].ext_bottom == 32,
          "4K x420 with PlaneBase and matching ext_left/right/top/bottom accepted");
  }

  // Omitted stride, size, and offset derive backing for (width + ext_left + ext_right)
  // by (height + ext_top + ext_bottom), placing visible pixel (0, 0) past top/left border.
  {
    iosurface::Props p{};
    p.width = 64;
    p.height = 32;
    p.plane_count = 2;
    p.planes[0] = {64, 32, 0, 0, 0, 1, 1, 1};
    p.planes[0].ext_left = 2;
    p.planes[0].ext_right = 3;
    p.planes[0].ext_top = 4;
    p.planes[0].ext_bottom = 5;
    p.planes[1] = {32, 16, 0, 0, 0, 2, 1, 1};
    p.planes[1].ext_left = 1;
    p.planes[1].ext_right = 1;
    p.planes[1].ext_top = 2;
    p.planes[1].ext_bottom = 3;
    check(iosurface::layout(p), "omitted bpr/size/offset with extended pixels lays out");
    // Plane 0: total_w=69 -> bpr=128, total_h=41 -> size=5248, offset=4*128+2=514.
    // Plane 1: base=5248, total_w=34*2=68 -> bpr=128, total_h=21 -> size=2688, offset=5248+2*128+2.
    check(p.planes[0].bytes_per_row == 128 && p.planes[0].size == 41 * 128 &&
              p.planes[0].base == 0 && p.planes[0].offset == 4 * 128 + 2 &&
              p.planes[1].base == 41 * 128 && p.planes[1].bytes_per_row == 128 &&
              p.planes[1].size == 21 * 128 && p.planes[1].offset == 41 * 128 + 2 * 128 + 2 &&
              p.alloc_size == vm::round_up((41 + 21) * 128),
          "omitted bpr/size/offset derives extended backing and non-overlapping second plane");
  }
  {
    // Odd width + height with right/bottom extension only (omitted bpr/size).
    iosurface::Props p{};
    p.width = 1215;
    p.height = 2633;
    p.pixel_format = 0x34323066;  // '420f'
    p.plane_count = 2;
    p.planes[0] = {1215, 2633, 0, 0, 0, 1, 1, 1};
    p.planes[0].ext_right = 1;
    p.planes[0].ext_bottom = 1;
    p.planes[1] = {608, 1317, 0, 0, 0, 2, 1, 1};
    check(iosurface::layout(p) && p.planes[0].bytes_per_row == 1216 &&
              p.planes[0].size == 2634ull * 1216 && p.planes[0].offset == 0 &&
              p.planes[1].offset == 2634ull * 1216 && p.planes[1].bytes_per_row == 1216,
          "420f 1215x2633 ext_right=1 ext_bottom=1 derives 1216 bpr and 2634 rows");
  }
  {
    // Left-padded plane with no bottom border: logical plane size stays 128 bytes, while
    // full-stride GPU write-back covers [offset, offset + vis_rows * stride) = [4, 132).
    // Automatically placed plane 1 must start clear of byte 132 (at 192), an explicit
    // plane 1 at 128 must be refused, and an exact 128-byte caller alloc_size must work
    // for both omitted and explicit plane sizes (while page-crossing write-back grows
    // the backing allocation cleanly).
    iosurface::Props p{};
    p.width = 60;
    p.height = 2;
    p.plane_count = 2;
    p.planes[0] = {60, 2, 0, 64, 0, 1, 1, 1};
    p.planes[0].ext_left = 4;
    p.planes[1] = {30, 1, 0, 64, 0, 2, 1, 1};
    check(iosurface::layout(p) && p.planes[0].base == 0 && p.planes[0].offset == 4 &&
              p.planes[0].size == 128 && p.planes[1].base == 192 && p.planes[1].offset == 192,
          "left-padded omitted-size plane keeps logical size 128 and next auto plane at 192");

    iosurface::Props q{};
    q.width = 60;
    q.height = 2;
    q.plane_count = 2;
    q.planes[0] = {60, 2, 0, 64, 128, 1, 1, 1};
    q.planes[0].ext_left = 4;
    q.planes[1] = {30, 1, 0, 64, 0, 2, 1, 1};
    check(iosurface::layout(q) && q.planes[0].size == 128 && q.planes[0].offset == 4 &&
              q.planes[1].base == 192 && q.planes[1].offset == 192,
          "left-padded explicit-size plane keeps next auto plane clear of full-stride GPU writes");

    iosurface::Props ov{};
    ov.width = 60;
    ov.height = 2;
    ov.plane_count = 2;
    ov.planes[0] = {60, 2, 4, 64, 128, 1, 1, 1};
    ov.planes[0].ext_left = 4;
    ov.planes[1] = {30, 1, 128, 64, 64, 2, 1, 1};
    check(!iosurface::layout(ov),
          "left-padded plane refuses explicit second plane inside full-stride write-back");

    iosurface::Props ok_explicit = ov;
    ok_explicit.planes[1].offset = 132;
    check(iosurface::layout(ok_explicit) && ok_explicit.planes[0].size == 128 &&
              ok_explicit.planes[1].base == 132 && ok_explicit.planes[1].offset == 132,
          "left-padded plane accepts explicit second plane starting at offset + vis_extent");

    iosurface::Props tight_omitted{};
    tight_omitted.width = 60;
    tight_omitted.height = 2;
    tight_omitted.plane_count = 1;
    tight_omitted.planes[0] = {60, 2, 0, 64, 0, 1, 1, 1};
    tight_omitted.planes[0].ext_left = 4;
    tight_omitted.alloc_size = 128;
    check(iosurface::layout(tight_omitted) && tight_omitted.planes[0].size == 128 &&
              tight_omitted.planes[0].offset == 4 && tight_omitted.alloc_size == vm::kPage,
          "left-padded omitted plane size accepts exact 128-byte caller alloc_size");

    iosurface::Props tight_explicit{};
    tight_explicit.width = 60;
    tight_explicit.height = 2;
    tight_explicit.plane_count = 1;
    tight_explicit.planes[0] = {60, 2, 0, 64, 128, 1, 1, 1};
    tight_explicit.planes[0].ext_left = 4;
    tight_explicit.alloc_size = 128;
    check(iosurface::layout(tight_explicit) && tight_explicit.planes[0].size == 128 &&
              tight_explicit.planes[0].offset == 4 && tight_explicit.alloc_size == vm::kPage,
          "left-padded explicit plane size accepts exact 128-byte caller alloc_size");

    iosurface::Props page_cross{};
    page_cross.width = 60;
    page_cross.height = vm::kPage / 64;
    page_cross.plane_count = 1;
    page_cross.planes[0] = {60, vm::kPage / 64, 0, 64, 0, 1, 1, 1};
    page_cross.planes[0].ext_left = 4;
    page_cross.alloc_size = vm::kPage;
    check(iosurface::layout(page_cross) && page_cross.planes[0].size == vm::kPage &&
              page_cross.planes[0].offset == 4 && page_cross.alloc_size == 2 * vm::kPage,
          "left-padded page-aligned plane keeps logical size and grows backing for full-stride writes");
  }
  {
    // Omitted bytes_per_element and stride with no borders must keep accepting a tight
    // final-row size (128 + 100 = 228) while rejecting 1 byte short.
    iosurface::Props p{};
    p.plane_count = 1;
    p.planes[0] = {100, 2, 0, 0, 228, 0, 1, 1};
    check(iosurface::layout(p) && p.planes[0].bytes_per_row == 128 && p.planes[0].size == 228,
          "omitted stride and bpe accepts tight final-row plane size");

    iosurface::Props q{};
    q.plane_count = 1;
    q.planes[0] = {100, 2, 0, 0, 227, 0, 1, 1};
    check(!iosurface::layout(q), "omitted stride and bpe rejects size 1 byte short of final row");
  }
  {
    // Omitted bytes_per_element with explicit stride and horizontal border must still
    // validate that (width + ext_left + ext_right) fits in the stride, using format bpe
    // where known (e.g. 420f chroma = 2B) and 1B minimum otherwise.
    iosurface::Props p{};
    p.width = 64;
    p.height = 2;
    p.pixel_format = 0x34323066;  // '420f'
    p.plane_count = 1;
    p.planes[0] = {64, 2, 0, 64, 0, 0, 1, 1};
    p.planes[0].ext_right = 1;
    check(!iosurface::layout(p), "omitted bpe with 64B stride rejects 64px + ext_right=1");

    iosurface::Props q{};
    q.width = 64;
    q.height = 4;
    q.pixel_format = 0x34323066;  // '420f'
    q.plane_count = 2;
    q.planes[0] = {64, 4, 0, 128, 0, 0, 1, 1};
    q.planes[1] = {32, 2, 0, 64, 0, 0, 1, 1};
    q.planes[1].ext_right = 1;  // chroma is 2B/el -> 33 * 2 = 66 > 64
    check(!iosurface::layout(q), "omitted bpe derives 420f chroma 2B and rejects 64B stride for 32+1");

    iosurface::Props r{};
    r.width = 64;
    r.height = 2;
    r.plane_count = 1;
    r.planes[0] = {64, 2, 0, 64, 0, 0, 1, 1};
    r.planes[0].ext_right = 1;
    check(!iosurface::layout(r), "omitted bpe on unknown format rejects 64B stride for 64+1");
  }

  // Lead validation, 256B -> 64B alignment fallback, base recovery when IOSurfacePlaneBase is
  // omitted, and explicit zero offset with non-zero top/left extended pixels.
  {
    // has_base = true with lead < top_lead must be rejected (no underflow before base).
    iosurface::Props p{};
    p.plane_count = 1;
    p.planes[0] = {64, 32, 0x200, 128, 0x4000, 1, 1, 1, 0x200, true, true};
    p.planes[0].ext_top = 64;
    p.alloc_size = 0x8000;
    check(!iosurface::layout(p), "has_base with offset == base and ext_top > 0 refused");

    iosurface::Props q{};
    q.plane_count = 1;
    q.planes[0] = {64, 32, 0x200 + 64 * 128 - 1, 128, 0x4000, 1, 1, 1, 0x200, true, true};
    q.planes[0].ext_top = 64;
    q.alloc_size = 0x8000;
    check(!iosurface::layout(q), "has_base with lead 1 byte short of top_lead refused");

    iosurface::Props r{};
    r.plane_count = 1;
    r.planes[0] = {64, 32, 0x200 + 3, 128, 0x4000, 1, 1, 1, 0x200, true, true};
    r.planes[0].ext_left = 4;
    r.alloc_size = 0x8000;
    check(!iosurface::layout(r), "has_base with lead 1 byte short of left_bytes refused");
  }
  {
    // 256B -> 64B host-alignment fallback when bpr=0, size=0, has_base=true, base=0, offset=516
    // (4 * 128 + 4) with 64x32 bpe=1 ext_left=4 ext_top=4: 256B stride needs top_lead=1028 > 516,
    // so layout() falls back cleanly to 64B stride 128.
    gpu::g_rows = 256;
    iosurface::Props p{};
    p.width = 64;
    p.height = 32;
    p.plane_count = 1;
    p.planes[0] = {64, 32, 516, 0, 0, 1, 1, 1, 0, true, true};
    p.planes[0].ext_left = 4;
    p.planes[0].ext_top = 4;
    check(iosurface::layout(p) && p.planes[0].bytes_per_row == 128 &&
              p.planes[0].base == 0 && p.planes[0].offset == 516 &&
              p.planes[0].size == 36 * 128 && p.alloc_size == vm::round_up(36 * 128),
          "256B -> 64B alignment fallback when explicit offset fits 64B top_lead only");
    gpu::g_rows = 64;
  }
  {
    // has_base = false with explicit offset = top_lead recovers base = 0 and fits tightly in alloc_size.
    iosurface::Props p{};
    p.width = 64;
    p.height = 32;
    p.plane_count = 1;
    p.planes[0] = {64, 32, 516, 128, 36 * 128, 1, 1, 1};
    p.planes[0].ext_left = 4;
    p.planes[0].ext_top = 4;
    p.alloc_size = 36 * 128;
    check(iosurface::layout(p) && p.planes[0].base == 0 && p.planes[0].offset == 516 &&
              p.planes[0].size == 36 * 128 && p.alloc_size == vm::round_up(36 * 128),
          "omitted PlaneBase with offset == top_lead recovers base=0 and fits tight alloc_size");

    // Packed 2-plane layout omitting IOSurfacePlaneBase recovers true plane bases without
    // false planes_overlap or alloc_size overshoot.
    iosurface::Props q{};
    q.width = 64;
    q.height = 32;
    q.plane_count = 2;
    q.planes[0] = {64, 32, 4 * 128 + 4, 128, 40 * 128, 1, 1, 1};
    q.planes[0].ext_left = q.planes[0].ext_right = q.planes[0].ext_top = q.planes[0].ext_bottom = 4;
    q.planes[1] = {32, 16, 40 * 128 + 2 * 128 + 4, 128, 20 * 128, 2, 1, 1};
    q.planes[1].ext_left = q.planes[1].ext_right = q.planes[1].ext_top = q.planes[1].ext_bottom = 2;
    q.alloc_size = (40 + 20) * 128;
    check(iosurface::layout(q) && q.planes[0].base == 0 && q.planes[0].offset == 4 * 128 + 4 &&
              q.planes[1].base == 40 * 128 && q.planes[1].offset == 40 * 128 + 2 * 128 + 4 &&
              q.alloc_size == vm::round_up((40 + 20) * 128),
          "packed 2-plane layout without PlaneBase recovers bases without false overlap");

    // has_base = false with explicit offset < top_lead must be rejected (no underflow).
    iosurface::Props r{};
    r.plane_count = 1;
    r.planes[0] = {64, 32, 515, 128, 36 * 128, 1, 1, 1};
    r.planes[0].ext_left = 4;
    r.planes[0].ext_top = 4;
    check(!iosurface::layout(r), "omitted PlaneBase with offset < top_lead refused");
  }
  {
    // Explicit has_offset = true, offset = 0 with ext_top > 0 must be rejected cleanly,
    // while omitted offset (has_offset = false) derives offset = base + top_lead.
    iosurface::Props p{};
    p.plane_count = 1;
    p.planes[0] = {64, 32, 0, 128, 36 * 128, 1, 1, 1, 0, false, true};
    p.planes[0].ext_top = 4;
    check(!iosurface::layout(p), "explicit has_offset=true offset=0 with ext_top>0 refused");

    iosurface::Props q{};
    q.plane_count = 1;
    q.planes[0] = {64, 32, 0, 128, 36 * 128, 1, 1, 1, 0, true, true};
    q.planes[0].ext_top = 4;
    check(!iosurface::layout(q), "has_base=true base=0 with explicit offset=0 and ext_top>0 refused");

    iosurface::Props r{};
    r.width = 64;
    r.height = 32;
    r.pixel_format = 0x34323066;  // '420f'
    r.plane_count = 2;
    r.planes[0] = {64, 32, 0, 128, 36 * 128, 1, 1, 1, 0, false, true};
    r.planes[0].ext_top = 4;
    r.planes[1] = {32, 16, 36 * 128, 128, 16 * 128, 2, 1, 1};
    check(!iosurface::layout(r), "420f explicit offset=0 with ext_top>0 refused without fallback");

    iosurface::Props s{};
    s.plane_count = 1;
    s.planes[0] = {64, 32, 0, 128, 36 * 128, 1, 1, 1, 0, true, false};
    s.planes[0].ext_top = 4;
    check(iosurface::layout(s) && s.planes[0].base == 0 && s.planes[0].offset == 4 * 128,
          "has_base=true with omitted offset derives offset = base + top_lead");
  }

  // Short size, short stride, compressed normalize, and overflow/invalid extended counts.
  {
    // 1 row short of ext_bottom=1 must fail and must not fall back to dropping ext_bottom.
    iosurface::Props p{};
    p.width = 1216;
    p.height = 2633;
    p.pixel_format = 0x34323066;  // '420f'
    p.plane_count = 2;
    p.planes[0] = {1216, 2633, 0, 1216, 2633ull * 1216, 1, 1, 1};
    p.planes[0].ext_bottom = 1;
    p.planes[1] = {608, 1317, 2633ull * 1216, 1216, 1317ull * 1216, 2, 1, 1};
    p.alloc_size = (2633ull + 1317ull) * 1216;
    check(!iosurface::layout(p), "420f plane size short of ext_bottom refused");
  }
  {
    iosurface::Props p{};
    p.width = 1215;
    p.height = 2633;
    p.plane_count = 1;
    p.planes[0] = {1215, 2633, 0, 1215, 2634ull * 1216, 1, 1, 1};
    p.planes[0].ext_right = 1;
    check(!iosurface::layout(p), "explicit bpr narrower than width + ext_right refused");
  }
  {
    // Compressed '&b38' strips plane extended pixels and has_offset alongside base/tile geometry.
    iosurface::Props p{};
    p.width = 128;
    p.height = 128;
    p.pixel_format = 0x26623338;  // '&b38'
    p.plane_count = 2;
    p.planes[0] = {128, 128, 0, 0, 0, 1024, 16, 16, 0x100, true, true};
    p.planes[0].ext_left = 2;
    p.planes[0].ext_right = 3;
    p.planes[0].ext_top = 4;
    p.planes[0].ext_bottom = 5;
    p.planes[1] = {128, 128, 0x10000, 0, 0, 256, 16, 16, 0x200, true, true};
    p.planes[1].ext_left = p.planes[1].ext_right = p.planes[1].ext_top = p.planes[1].ext_bottom = 1;
    check(iosurface::layout(p) && !p.planes[0].has_offset && !p.planes[1].has_offset &&
              p.planes[0].offset == 0 && p.planes[1].offset == p.planes[0].size &&
              p.planes[0].ext_left == 0 && p.planes[0].ext_right == 0 &&
              p.planes[0].ext_top == 0 && p.planes[0].ext_bottom == 0 &&
              p.planes[1].ext_left == 0 && p.planes[1].ext_right == 0 &&
              p.planes[1].ext_top == 0 && p.planes[1].ext_bottom == 0,
          "&b38 compress_normalize clears extended pixel counts and has_offset");
  }
  {
    iosurface::Props p{};
    p.width = 16;
    p.height = 16;
    p.pixel_format = 0x34323066;  // '420f'
    p.plane_count = 2;
    p.planes[0] = {16, 16, 0, 0, 0, 1, 1, 1};
    p.planes[0].ext_right = 0x80000000u;
    p.planes[1] = {8, 8, 0, 0, 0, 2, 1, 1};
    check(!iosurface::layout(p), "ext_right > INT32_MAX refused without biplanar fallback");
  }
  {
    iosurface::Props p{};
    p.width = 16;
    p.height = 16;
    p.plane_count = 1;
    p.planes[0] = {16, 16, 0, 0, 0, 1, 1, 1};
    p.planes[0].ext_left = 0x40000000u;
    p.planes[0].ext_right = 0x40000000u;
    check(!iosurface::layout(p), "ext_left + ext_right > INT32_MAX refused");
  }
  {
    iosurface::Props p{};
    p.width = 16;
    p.height = 16;
    p.plane_count = 1;
    p.planes[0] = {16, 16, 0, 0, 0, 1, 1, 1};
    p.planes[0].ext_top = 0x40000000u;
    p.planes[0].ext_bottom = 0x40000000u;
    check(!iosurface::layout(p), "ext_top + ext_bottom > INT32_MAX refused");
  }
  {
    iosurface::Props p{};
    p.width = std::numeric_limits<uint64_t>::max() - 2;
    p.height = 1;
    p.plane_count = 1;
    p.planes[0] = {std::numeric_limits<uint64_t>::max() - 2, 1, 0, 0, 0, 1, 1, 1};
    p.planes[0].ext_right = 5;
    check(!iosurface::layout(p), "width + ext_right uint64 overflow refused");
  }
  {
    iosurface::Props p{};
    p.width = 1;
    p.height = std::numeric_limits<uint64_t>::max() - 2;
    p.plane_count = 1;
    p.planes[0] = {1, std::numeric_limits<uint64_t>::max() - 2, 0, 0, 0, 1, 1, 1};
    p.planes[0].ext_bottom = 5;
    check(!iosurface::layout(p), "height + ext_bottom uint64 overflow refused");
  }
  {
    iosurface::Props p{};
    p.width = 1216;
    p.height = 2633;
    p.pixel_format = 0x34323066;  // '420f'
    p.plane_count = 2;
    p.planes[0] = {1216, 2633, 0, 0, 0, 1, 1, 1};
    p.planes[0].ext_bottom = 100000000u;
    p.planes[1] = {608, 1317, 0, 0, 0, 2, 1, 1};
    check(!iosurface::layout(p), "ext_bottom exceeding 2 GiB alloc bound refused");
  }
  {
    iosurface::Props p{};
    p.plane_count = 1;
    p.planes[0] = {0, 16, 0, 0, 0, 1, 1, 1};
    p.planes[0].ext_bottom = 4;
    check(!iosurface::layout(p), "non-zero extended pixels on zero-width plane refused");
  }

  {
    // Bulk attachments: only the fields of the mask change, and together they are all there is.
    uint8_t at[iosurface::kBulkAttachments], from[sizeof at];
    auto differ = [&](uint64_t have, uint64_t changed) {
      memset(at, 0xaa, sizeof at);
      memset(from, 0x55, sizeof from);
      iosurface::set_bulk_attachments(at, from, have, changed);
      std::string which;
      for (size_t i = 0; i < sizeof at; ++i)
        if (at[i] == 0x55) which += std::to_string(i) + " ";
      return which;
    };
    check(differ(sizeof at, 0x4000) == "100 ", "0x4000 sets the byte that says how alpha is meant, alone");
    check(differ(sizeof at, 0x2) == "32 33 34 35 36 37 38 39 40 41 42 43 44 45 46 47 ", "0x2 sets 16 bytes at 32");
    check(differ(sizeof at, 0).empty(), "no field changed: none is set");
    check(differ(100, 0x4000).empty(), "a field past what the caller has is left");
    check(differ(sizeof at, ~0ull << 22).empty(), "bits that stand for no field set none");
    differ(sizeof at, 0x3fffff);
    int left = 0;
    for (uint8_t b : at) left += b != 0x55;
    check(left == 1 && at[103] == 0xaa, "all of them: every byte but the padding at 103");
  }

  {
    // The same on a surface: a client sets some (method 27), takes one away (trap 9) and sets
    // another, which does not bring the first one back.
    const char* base = getenv("TMPDIR");
    if (!base) base = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
    snprintf(path::g_shm_dir, sizeof path::g_shm_dir, "%s/iosurfacetest.%d", base, getpid());
    iosurface::init();
    iosurface::Props p{};
    p.width = p.height = 16;
    p.pixel_format = 0x42475241;  // 'BGRA'
    std::vector<uint64_t> out;
    std::vector<uint8_t> made, none;
    check(iosurface::method(0, {}, "", &p, out, made) == 0 && made.size() >= 0x1c, "a surface to set attachments of");
    uint64_t state = 0;
    uint32_t id = 0;
    if (made.size() >= 0x1c) {
      memcpy(&state, made.data() + 0x08, 8);
      memcpy(&id, made.data() + 0x18, 4);
    }
    auto set = [&](uint8_t value, uint64_t changed) {
      std::string arg(0xa0, '\0');
      const uint64_t have = iosurface::kBulkAttachments;
      memset(arg.data(), value, have);
      memcpy(arg.data() + 0x88, &have, 8);
      memcpy(arg.data() + 0x90, &changed, 8);
      memcpy(arg.data() + 0x98, &id, 4);
      return iosurface::method(27, {}, arg, nullptr, out, none);
    };
    auto take = [&](uint32_t of, uint64_t which) {
      const uint64_t a[6] = {of, which};
      return static_cast<uint32_t>(iosurface::trap(9, a));
    };
    if (state) {
      const auto* at = reinterpret_cast<const uint8_t*>(state + 0x34);  // where clients read them
      check(set(1, 0x4000 | 0x8) == 0 && at[100] == 1 && at[56] == 1, "attachments set on a surface are in its state page");
      check(take(id, 0x4000) == 0 && at[100] == 0 && at[56] == 1, "one taken away is zero again, the other stays");
      check(set(2, 0x10) == 0 && at[57] == 2 && at[100] == 0, "another one set later does not bring it back");
      check(take(id, 0x3fffff) == 0 && at[56] == 0 && at[57] == 0, "all of them taken away");
      check(take(id + 1, 0x4000) != 0, "there is none to take from a surface that does not exist");

      // Key-value attachments (selectors 9, 10, 11) coexist with bulk attachments (method 27 / trap 9)
      // and clean up ios-<id>-kv when the surface's last reference is dropped.
      auto push_u32 = [](std::string& s, uint32_t w) {
        s.append(reinterpret_cast<const char*>(&w), 4);
      };
      auto push_str_tok = [&](std::string& s, uint32_t type, bool end, const char* text) {
        size_t n = strlen(text) + 1;
        push_u32(s, (end ? 0x80000000u : 0u) | (type << 24) | static_cast<uint32_t>(n));
        s.append(text, n);
        while (s.size() & 3u) s.push_back('\0');
      };
      auto kv_hdr = [&](uint32_t surf_id) {
        std::string s(12, '\0');
        memcpy(s.data(), &surf_id, 4);
        return s;
      };
      auto kv_get = [&](uint32_t surf_id, const char* key, std::vector<uint8_t>& reply) {
        std::string arg = kv_hdr(surf_id);
        arg.append(key, strlen(key) + 1);
        reply.clear();
        return iosurface::method(10, {}, arg, nullptr, out, reply);
      };
      auto kv_remove = [&](uint32_t surf_id, const char* key, std::vector<uint8_t>& reply) {
        std::string arg = kv_hdr(surf_id);
        arg.append(key, strlen(key) + 1);
        reply.clear();
        return iosurface::method(11, {}, arg, nullptr, out, reply);
      };
      auto st_word = [&](uint64_t off) {
        uint32_t w = 0;
        memcpy(&w, reinterpret_cast<const uint8_t*>(state + off), 4);
        return w;
      };

      // Single-key set_value ([value, key]) and bulk attachment coexist cleanly.
      check(set(3, 0x4000) == 0 && at[100] == 3, "bulk attachment still active before KV writes");
      std::string set1 = kv_hdr(id);
      push_u32(set1, 0x000000d3u);
      push_u32(set1, 0x80000000u | (2u << 24) | 2u);
      push_str_tok(set1, 9, false, "Val1");
      push_str_tok(set1, 8, true, "Key1");
      std::vector<uint8_t> reply;
      check(iosurface::method(9, {}, set1, nullptr, out, reply) == 0 && reply.size() == 4,
            "selector 9 sets single KV attachment");
      uint32_t seed1 = 0;
      if (reply.size() == 4) memcpy(&seed1, reply.data(), 4);
      check(seed1 != 0 && st_word(0x20) == seed1 && st_word(0x28) > 0 && at[100] == 3,
            "KV set updates kStAttachSeed/kStAttachSize without disturbing kStBulk");
      check(kv_get(id, "Key1", reply) == 0 && reply.size() > 16, "selector 10 retrieves stored key");
      uint32_t got_seed = 0, got_magic = 0;
      if (reply.size() >= 16) {
        memcpy(&got_seed, reply.data(), 4);
        memcpy(&got_magic, reply.data() + 12, 4);
      }
      check(got_seed == seed1 && got_magic == 0x000000d3u &&
                std::string(reinterpret_cast<const char*>(reply.data() + 12), reply.size() - 12).find("Val1") !=
                    std::string::npos,
            "selector 10 reply carries matching seed and OSSerializeBinary value");
      check(kv_get(id, "Missing", reply) == 0 && reply.empty(), "selector 10 returns empty for missing key");

      // A reference must name a complete object, not the array being parsed.
      std::string unfinished = kv_hdr(id);
      push_u32(unfinished, 0xd3u);
      push_u32(unfinished, 0x82000002u);
      push_u32(unfinished, 12u << 24);
      push_str_tok(unfinished, 8, true, "Incomplete");
      const uint32_t before_invalid = st_word(0x20);
      check(iosurface::method(9, {}, unfinished, nullptr, out, reply) != 0 &&
            st_word(0x20) == before_invalid, "reject unfinished attachment without changing the seed");

      // An array of repeated data references must fit after expansion.
      std::string oversized = kv_hdr(id);
      push_u32(oversized, 0xd3u);
      push_u32(oversized, 0x82000002u);
      push_u32(oversized, (2u << 24) | 16u);
      push_u32(oversized, (10u << 24) | (1u << 20));
      oversized.append(1u << 20, 'x');
      for (int i = 1; i < 16; ++i)
        push_u32(oversized, (i == 15 ? 0x80000000u : 0u) | (12u << 24) | 2u);
      push_str_tok(oversized, 8, true, "OverBudget");
      const uint32_t before_oversized = st_word(0x20);
      check(iosurface::method(9, {}, oversized, nullptr, out, reply) ==
                static_cast<int32_t>(0xe00002c2) &&
            st_word(0x20) == before_oversized, "reject over-budget attachment without changing the seed");

      // A completed reference still has to fit at the point it is expanded.
      std::string deep = kv_hdr(id);
      push_u32(deep, 0xd3u);
      push_u32(deep, 0x82000002u);
      push_u32(deep, (2u << 24) | 2u);
      for (int i = 0; i < 7; ++i)
        push_u32(deep, (i ? 0x80000000u : 0u) | (2u << 24) | 1u);
      push_u32(deep, 0x80000000u | (11u << 24) | 1u);
      for (int i = 0; i < 10; ++i) push_u32(deep, 0x80000000u | (2u << 24) | 1u);
      push_u32(deep, 0x80000000u | (12u << 24) | 2u);
      push_str_tok(deep, 8, true, "TooDeep");
      const uint32_t before_deep = st_word(0x20);
      check(iosurface::method(9, {}, deep, nullptr, out, reply) != 0 &&
            st_word(0x20) == before_deep, "reject over-depth reference expansion without changing the seed");

      // Dict set_value with shared kOSSerializeObject (type 12) reference survives removing first key.
      std::string set_dict = kv_hdr(id);
      push_u32(set_dict, 0x000000d3u);
      push_u32(set_dict, 0x80000000u | (1u << 24) | 2u);  // objs[0]: dict
      push_str_tok(set_dict, 8, false, "SharedA");         // objs[1]
      push_str_tok(set_dict, 9, false, "SharedVal");       // objs[2]
      push_str_tok(set_dict, 8, false, "SharedB");         // objs[3]
      push_u32(set_dict, 0x80000000u | (12u << 24) | 2u);  // ref -> objs[2]
      reply.clear();
      check(iosurface::method(9, {}, set_dict, nullptr, out, reply) == 0 && reply.size() == 4,
            "selector 9 accepts dict with kOSSerializeObject ref");
      check(kv_remove(id, "SharedA", reply) == 0 && reply.size() == 4, "selector 11 removes SharedA");
      check(kv_get(id, "SharedA", reply) == 0 && reply.empty(), "removed SharedA is absent");
      check(kv_get(id, "SharedB", reply) == 0 && reply.size() > 16 &&
                std::string(reinterpret_cast<const char*>(reply.data() + 12), reply.size() - 12).find("SharedVal") !=
                    std::string::npos,
            "SharedB stays intact after removing SharedA");
      check(kv_get(id, "", reply) == 0 && reply.size() > 20, "selector 10 empty key returns all attachments dict");
      check(kv_remove(id, "", reply) == 0 && st_word(0x28) == 0, "selector 11 empty key clears all and zeros size");
      // Leave one key present before trap(5) so rmdir(g_shm_dir) verifies drop_global unlinks ios-<id>-kv.
      check(iosurface::method(9, {}, set1, nullptr, out, reply) == 0 && at[100] == 3,
            "KV re-set before release leaves bulk attachment intact");
      check(take(id, 0x4000) == 0 && at[100] == 0 && st_word(0x28) > 0,
            "trap 9 clears bulk attachment without clearing KV store");

      const uint64_t a[6] = {id};
      iosurface::trap(5, a);  // its last reference, and its files (ios-<id> and ios-<id>-kv)
    }

    // method(35) failing to allocate a port must not leak a global surface reference.
    {
      iosurface::Props p{};
      p.width = p.height = 16;
      p.pixel_format = 0x42475241;
      std::vector<uint64_t> out(1, 0);
      std::vector<uint8_t> made, looked;
      check(iosurface::method(0, {}, "", &p, out, made) == 0 && made.size() >= 0x1c,
            "create surface for port-failure check");
      if (made.size() >= 0x1c) {
        uint32_t pid = 0;
        memcpy(&pid, made.data() + 0x18, 4);
        ipc::g_next_port = 0;
        check(iosurface::method(35, {pid}, "", nullptr, out, looked) == static_cast<int32_t>(0xe00002bd),
              "method 35 returns kIOReturnNoMemory when kobject_port fails");
        const uint64_t rel[6] = {pid};
        check(iosurface::trap(5, rel) == 0, "trap 5 releases sole remaining reference");
        check(iosurface::method(4, {pid}, "", nullptr, out, looked) == static_cast<int32_t>(0xe00002f0),
              "surface is gone after failed port creation and single trap 5");
      }
    }

    // Concurrent trap 5 on the last local reference must drop the global ref at most once.
    {
      bool conc_ok = true;
      for (int round = 0; round < 200 && conc_ok; ++round) {
        iosurface::Props p{};
        p.width = p.height = 16;
        p.pixel_format = 0x42475241;
        std::vector<uint64_t> out(1, 0);
        std::vector<uint8_t> made, looked;
        if (iosurface::method(0, {}, "", &p, out, made) != 0 || made.size() < 0x1c) {
          conc_ok = false;
          break;
        }
        uint32_t cid = 0;
        memcpy(&cid, made.data() + 0x18, 4);
        ipc::g_next_port = 7;
        if (iosurface::method(35, {cid}, "", nullptr, out, looked) != 0 || out[0] != 7) {
          conc_ok = false;
          break;
        }
        ipc::g_next_port = 0;

        pthread_barrier_t bar;
        pthread_barrier_init(&bar, nullptr, 2);
        struct Arg {
          pthread_barrier_t* bar;
          uint32_t id;
          uint64_t rc;
        } a0{&bar, cid, 0}, a1{&bar, cid, 0};
        auto fn = +[](void* vp) -> void* {
          auto* a = static_cast<Arg*>(vp);
          const uint64_t tp[6] = {a->id};
          pthread_barrier_wait(a->bar);
          a->rc = iosurface::trap(5, tp);
          return nullptr;
        };
        pthread_t t0, t1;
        pthread_create(&t0, nullptr, fn, &a0);
        pthread_create(&t1, nullptr, fn, &a1);
        pthread_join(t0, nullptr);
        pthread_join(t1, nullptr);
        pthread_barrier_destroy(&bar);

        constexpr uint64_t kNotFound = 0xe00002f0u;
        const bool one_ok = (a0.rc == 0 && a1.rc == kNotFound) || (a1.rc == 0 && a0.rc == kNotFound);
        if (!one_ok || iosurface::method(4, {cid}, "", nullptr, out, looked) != 0) conc_ok = false;
        const uint64_t rel[6] = {cid};
        if (iosurface::trap(5, rel) != 0) conc_ok = false;
        iosurface::port_gone(cid);
        if (iosurface::method(4, {cid}, "", nullptr, out, looked) != static_cast<int32_t>(0xe00002f0))
          conc_ok = false;
      }
      check(conc_ok, "concurrent trap 5 never double-drops global surface reference");
    }

    // Concurrent trap 1 use-count decrements must saturate at zero without underflow.
    {
      iosurface::Props p{};
      p.width = p.height = 16;
      p.pixel_format = 0x42475241;
      std::vector<uint64_t> out;
      std::vector<uint8_t> made;
      check(iosurface::method(0, {}, "", &p, out, made) == 0 && made.size() >= 0x1c,
            "create surface for trap 1 underflow check");
      if (made.size() >= 0x1c) {
        uint64_t st = 0;
        uint32_t uid = 0;
        memcpy(&st, made.data() + 0x08, 8);
        memcpy(&uid, made.data() + 0x18, 4);
        if (st) {
          auto* use_count = reinterpret_cast<std::atomic<uint64_t>*>(st + 0x18);
          const uint64_t tp[6] = {uid};
          check(iosurface::trap(1, tp) == 0 && use_count->load() == 0,
                "trap 1 at zero use count remains zero");
          bool u_ok = true;
          for (int round = 0; round < 500 && u_ok; ++round) {
            if (iosurface::trap(0, tp) != 0 || use_count->load() != 1) {
              u_ok = false;
              break;
            }
            pthread_barrier_t bar;
            pthread_barrier_init(&bar, nullptr, 2);
            struct Arg {
              pthread_barrier_t* bar;
              uint32_t id;
            } a0{&bar, uid}, a1{&bar, uid};
            auto fn = +[](void* vp) -> void* {
              auto* a = static_cast<Arg*>(vp);
              const uint64_t p0[6] = {a->id};
              pthread_barrier_wait(a->bar);
              iosurface::trap(1, p0);
              return nullptr;
            };
            pthread_t t0, t1;
            pthread_create(&t0, nullptr, fn, &a0);
            pthread_create(&t1, nullptr, fn, &a1);
            pthread_join(t0, nullptr);
            pthread_join(t1, nullptr);
            pthread_barrier_destroy(&bar);
            if (use_count->load() != 0) u_ok = false;
          }
          check(u_ok, "concurrent trap 1 decrements saturate at zero without underflow");
          iosurface::trap(5, tp);
        }
      }
    }

    // KV attachment helpers for round-trip, concurrency, and non-blocking g->lock checks.
    auto append_u32 = [](std::string& s, uint32_t w) {
      s.append(reinterpret_cast<const char*>(&w), 4);
    };
    auto append_str_tok = [&](std::string& s, uint32_t type, bool end, const std::string& text) {
      size_t n = text.size() + 1;
      append_u32(s, (end ? 0x80000000u : 0u) | (type << 24) | static_cast<uint32_t>(n));
      s.append(text.data(), text.size());
      s.push_back('\0');
      while (s.size() & 3u) s.push_back('\0');
    };
    auto make_kv_hdr = [](uint32_t surf_id) {
      std::string s(12, '\0');
      memcpy(s.data(), &surf_id, 4);
      return s;
    };
    auto make_set_one = [&](uint32_t surf_id, const std::string& key, const std::string& val) {
      std::string s = make_kv_hdr(surf_id);
      append_u32(s, 0x000000d3u);
      append_u32(s, 0x80000000u | (2u << 24) | 2u);
      append_str_tok(s, 9, false, val);
      append_str_tok(s, 8, true, key);
      return s;
    };
    auto make_set_dict = [&](uint32_t surf_id, const std::vector<std::pair<std::string, std::string>>& kvs,
                             bool wrap_array = false) {
      std::string s = make_kv_hdr(surf_id);
      append_u32(s, 0x000000d3u);
      if (wrap_array) append_u32(s, 0x80000000u | (2u << 24) | 1u);
      append_u32(s, 0x80000000u | (1u << 24) | static_cast<uint32_t>(kvs.size()));
      for (size_t i = 0; i < kvs.size(); ++i) {
        append_str_tok(s, 8, false, kvs[i].first);
        append_str_tok(s, 9, i + 1 == kvs.size(), kvs[i].second);
      }
      return s;
    };
    auto make_key_arg = [&](uint32_t surf_id, const char* key) {
      std::string s = make_kv_hdr(surf_id);
      s.append(key, strlen(key) + 1);
      return s;
    };
    auto reply_has = [](const std::vector<uint8_t>& rep, const std::string& needle) {
      if (rep.size() < 16) return false;
      uint32_t magic = 0;
      memcpy(&magic, rep.data() + 12, 4);
      if (magic != 0x000000d3u) return false;
      return std::string(reinterpret_cast<const char*>(rep.data() + 12), rep.size() - 12).find(needle) !=
             std::string::npos;
    };

    // Round-trip set_value, copy_value, set_values (dict and wrapped array), copy_all_values,
    // remove_value, remove_all_values, and missing-surface errors.
    {
      iosurface::Props p{};
      p.width = p.height = 16;
      p.pixel_format = 0x42475241;
      std::vector<uint64_t> out;
      std::vector<uint8_t> made, rep;
      check(iosurface::method(0, {}, "", &p, out, made) == 0 && made.size() >= 0x1c,
            "create surface for KV round-trip check");
      if (made.size() >= 0x1c) {
        uint64_t st = 0;
        uint32_t rid = 0;
        memcpy(&st, made.data() + 0x08, 8);
        memcpy(&rid, made.data() + 0x18, 4);
        uint32_t seed_a = 0, seed_b = 0;
        check(iosurface::method(9, {}, make_set_one(rid, "Alpha", "First"), nullptr, out, rep) == 0 && rep.size() == 4,
              "KV round-trip set_value Alpha");
        if (rep.size() == 4) memcpy(&seed_a, rep.data(), 4);
        check(iosurface::method(10, {}, make_key_arg(rid, "Alpha"), nullptr, out, rep) == 0 &&
                  reply_has(rep, "First"),
              "KV round-trip copy_value Alpha");
        check(iosurface::method(9, {}, make_set_one(rid, "Alpha", "Updated"), nullptr, out, rep) == 0 &&
                  rep.size() == 4,
              "KV round-trip overwrite Alpha");
        if (rep.size() == 4) memcpy(&seed_b, rep.data(), 4);
        check(seed_b > seed_a &&
                  iosurface::method(10, {}, make_key_arg(rid, "Alpha"), nullptr, out, rep) == 0 &&
                  reply_has(rep, "Updated") && !reply_has(rep, "First"),
              "KV round-trip overwrite updates value and advances seed");

        const std::vector<std::pair<std::string, std::string>> bulk = {
            {"Beta", "BVal"}, {"Gamma", "GVal"}, {"Delta", "DVal"}};
        check(iosurface::method(9, {}, make_set_dict(rid, bulk, false), nullptr, out, rep) == 0,
              "KV round-trip set_values dict");
        check(iosurface::method(9, {}, make_set_dict(rid, {{"Epsilon", "EVal"}}, true), nullptr, out, rep) == 0,
              "KV round-trip set_values array-wrapped dict");
        check(iosurface::method(10, {}, make_key_arg(rid, ""), nullptr, out, rep) == 0 &&
                  reply_has(rep, "Updated") && reply_has(rep, "BVal") && reply_has(rep, "GVal") &&
                  reply_has(rep, "DVal") && reply_has(rep, "EVal"),
              "KV round-trip copy_all_values returns every key");
        check(iosurface::method(11, {}, make_key_arg(rid, "Beta"), nullptr, out, rep) == 0,
              "KV round-trip remove_value Beta");
        check(iosurface::method(10, {}, make_key_arg(rid, "Beta"), nullptr, out, rep) == 0 && rep.empty() &&
                  iosurface::method(10, {}, make_key_arg(rid, "Gamma"), nullptr, out, rep) == 0 &&
                  reply_has(rep, "GVal"),
              "KV round-trip remove_value deletes only target key");
        check(iosurface::method(11, {}, make_key_arg(rid, ""), nullptr, out, rep) == 0,
              "KV round-trip remove_all_values clears store");
        uint32_t attach_sz = 0;
        if (st) memcpy(&attach_sz, reinterpret_cast<const uint8_t*>(st + 0x28), 4);
        check(attach_sz == 0 && iosurface::method(10, {}, make_key_arg(rid, ""), nullptr, out, rep) == 0 &&
                  rep.size() == 20,
              "KV round-trip remove_all_values leaves empty dict and zero size");

        const uint32_t bogus = rid + 9999;
        constexpr int32_t kNotFound = static_cast<int32_t>(0xe00002f0);
        check(iosurface::method(9, {}, make_set_one(bogus, "K", "V"), nullptr, out, rep) == kNotFound &&
                  iosurface::method(10, {}, make_key_arg(bogus, "K"), nullptr, out, rep) == kNotFound &&
                  iosurface::method(11, {}, make_key_arg(bogus, "K"), nullptr, out, rep) == kNotFound,
              "KV selectors return kIOReturnNotFound for unknown surface");
        const uint64_t rel[6] = {rid};
        iosurface::trap(5, rel);
      }
    }

    // Multi-threaded concurrent set_value, set_values, copy_value, and remove_value on the
    // same surface must serialize via kv_locks without lost updates or torn reads.
    {
      iosurface::Props p{};
      p.width = p.height = 16;
      p.pixel_format = 0x42475241;
      std::vector<uint64_t> out;
      std::vector<uint8_t> made;
      check(iosurface::method(0, {}, "", &p, out, made) == 0 && made.size() >= 0x1c,
            "create surface for concurrent KV update check");
      if (made.size() >= 0x1c) {
        uint32_t cid = 0;
        memcpy(&cid, made.data() + 0x18, 4);
        constexpr int kWriters = 8;
        constexpr int kPerWriter = 25;
        constexpr int kReaders = 2;
        std::atomic<bool> writers_done{false};
        std::atomic<bool> ok{true};
        pthread_barrier_t bar;
        pthread_barrier_init(&bar, nullptr, kWriters + kReaders);

        struct WriterArg {
          pthread_barrier_t* bar;
          uint32_t id;
          int idx;
          std::atomic<bool>* ok;
          std::vector<std::string> payloads;
        };
        std::vector<WriterArg> wargs(kWriters);
        for (int w = 0; w < kWriters; ++w) {
          wargs[w].bar = &bar;
          wargs[w].id = cid;
          wargs[w].idx = w;
          wargs[w].ok = &ok;
          for (int j = 0; j < kPerWriter; ++j) {
            std::string k = "w" + std::to_string(w) + "_k" + std::to_string(j);
            std::string v = "val_" + std::to_string(w) + "_" + std::to_string(j);
            if (j % 3 == 0) wargs[w].payloads.push_back(make_set_dict(cid, {{k, v}}));
            else wargs[w].payloads.push_back(make_set_one(cid, k, v));
          }
        }
        auto writer_fn = +[](void* vp) -> void* {
          auto* a = static_cast<WriterArg*>(vp);
          std::vector<uint64_t> lo;
          std::vector<uint8_t> rep;
          pthread_barrier_wait(a->bar);
          for (const auto& payload : a->payloads) {
            rep.clear();
            if (iosurface::method(9, {}, payload, nullptr, lo, rep) != 0 || rep.size() != 4) {
              a->ok->store(false, std::memory_order_relaxed);
            }
          }
          return nullptr;
        };

        struct ReaderArg {
          pthread_barrier_t* bar;
          std::atomic<bool>* writers_done;
          std::atomic<bool>* ok;
          std::string all_arg;
          std::string one_arg;
        };
        ReaderArg rarg{&bar, &writers_done, &ok, make_key_arg(cid, ""), make_key_arg(cid, "w0_k0")};
        auto reader_fn = +[](void* vp) -> void* {
          auto* a = static_cast<ReaderArg*>(vp);
          std::vector<uint64_t> lo;
          std::vector<uint8_t> rep;
          pthread_barrier_wait(a->bar);
          int iter = 0;
          while (!a->writers_done->load(std::memory_order_acquire)) {
            rep.clear();
            const std::string& arg = (iter++ & 1) ? a->all_arg : a->one_arg;
            if (iosurface::method(10, {}, arg, nullptr, lo, rep) != 0) {
              a->ok->store(false, std::memory_order_relaxed);
            } else if (!rep.empty()) {
              uint32_t magic = 0;
              if (rep.size() < 16) {
                a->ok->store(false, std::memory_order_relaxed);
              } else {
                memcpy(&magic, rep.data() + 12, 4);
                if (magic != 0x000000d3u) a->ok->store(false, std::memory_order_relaxed);
              }
            }
          }
          return nullptr;
        };

        pthread_t wthreads[kWriters], rthreads[kReaders];
        for (int w = 0; w < kWriters; ++w) pthread_create(&wthreads[w], nullptr, writer_fn, &wargs[w]);
        for (int r = 0; r < kReaders; ++r) pthread_create(&rthreads[r], nullptr, reader_fn, &rarg);
        for (int w = 0; w < kWriters; ++w) pthread_join(wthreads[w], nullptr);
        writers_done.store(true, std::memory_order_release);
        for (int r = 0; r < kReaders; ++r) pthread_join(rthreads[r], nullptr);
        pthread_barrier_destroy(&bar);

        std::vector<uint8_t> rep;
        for (int w = 0; w < kWriters && ok.load(); ++w) {
          for (int j = 0; j < kPerWriter && ok.load(); ++j) {
            std::string k = "w" + std::to_string(w) + "_k" + std::to_string(j);
            std::string v = "val_" + std::to_string(w) + "_" + std::to_string(j);
            if (iosurface::method(10, {}, make_key_arg(cid, k.c_str()), nullptr, out, rep) != 0 ||
                !reply_has(rep, v)) {
              ok.store(false);
            }
          }
        }
        check(ok.load(), "concurrent set_value on same surface loses zero updates");

        // Concurrent remove_value of even keys must preserve all odd keys.
        pthread_barrier_init(&bar, nullptr, kWriters);
        std::vector<WriterArg> dargs(kWriters);
        for (int w = 0; w < kWriters; ++w) {
          dargs[w].bar = &bar;
          dargs[w].id = cid;
          dargs[w].idx = w;
          dargs[w].ok = &ok;
          for (int j = 0; j < kPerWriter; j += 2) {
            std::string k = "w" + std::to_string(w) + "_k" + std::to_string(j);
            dargs[w].payloads.push_back(make_key_arg(cid, k.c_str()));
          }
        }
        auto del_fn = +[](void* vp) -> void* {
          auto* a = static_cast<WriterArg*>(vp);
          std::vector<uint64_t> lo;
          std::vector<uint8_t> rep;
          pthread_barrier_wait(a->bar);
          for (const auto& payload : a->payloads) {
            rep.clear();
            if (iosurface::method(11, {}, payload, nullptr, lo, rep) != 0 || rep.size() != 4) {
              a->ok->store(false, std::memory_order_relaxed);
            }
          }
          return nullptr;
        };
        for (int w = 0; w < kWriters; ++w) pthread_create(&wthreads[w], nullptr, del_fn, &dargs[w]);
        for (int w = 0; w < kWriters; ++w) pthread_join(wthreads[w], nullptr);
        pthread_barrier_destroy(&bar);

        for (int w = 0; w < kWriters && ok.load(); ++w) {
          for (int j = 0; j < kPerWriter && ok.load(); ++j) {
            std::string k = "w" + std::to_string(w) + "_k" + std::to_string(j);
            std::string v = "val_" + std::to_string(w) + "_" + std::to_string(j);
            if (iosurface::method(10, {}, make_key_arg(cid, k.c_str()), nullptr, out, rep) != 0) {
              ok.store(false);
            } else if ((j & 1) == 0 ? !rep.empty() : !reply_has(rep, v)) {
              ok.store(false);
            }
          }
        }
        check(ok.load(), "concurrent remove_value preserves all remaining keys");
        const uint64_t rel[6] = {cid};
        iosurface::trap(5, rel);
      }
    }

    auto unblock_fifo = [](const char* fifo_path) {
      for (int i = 0; i < 2000; ++i) {
        int wfd = open(fifo_path, O_WRONLY | O_NONBLOCK | O_CLOEXEC);
        if (wfd >= 0) {
          close(wfd);
          return true;
        }
        if (errno != ENXIO) return false;
        usleep(1000);
      }
      return false;
    };

    // Blocking KV I/O on a FIFO must NOT hold g->lock: pages_for_gpu, lookup, create,
    // KV ops on another stripe, and drop_global must all complete while KV I/O is blocked.
    {
      char ram_path[320];
      snprintf(ram_path, sizeof ram_path, "%s/test-ram", path::g_shm_dir);
      int ram_fd = open(ram_path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
      unlink(ram_path);
      constexpr uint64_t kRamBytes = 256 * 1024;
      const bool ram_ready = ram_fd >= 0 && ftruncate(ram_fd, static_cast<off_t>(kRamBytes)) == 0;
      check(ram_ready, "backing file for in-ram pages_for_gpu test");
      if (ram_ready) {
        gpu::g_ram_fd = ram_fd;
        gpu::g_ram_size = kRamBytes;
        iosurface::Props p{};
        p.width = p.height = 16;
        p.pixel_format = 0x42475241;
        std::vector<uint64_t> out;
        std::vector<uint8_t> ram_made, kv_made;
        check(iosurface::method(0, {}, "", &p, out, ram_made) == 0 && ram_made.size() >= 0x28 &&
                  iosurface::method(0, {}, "", &p, out, kv_made) == 0 && kv_made.size() >= 0x1c,
              "create in-ram and KV surfaces for non-blocking g->lock check");
        if (ram_made.size() >= 0x28 && kv_made.size() >= 0x1c) {
          uint64_t ram_pixels = 0, ram_alloc = 0;
          uint32_t ram_id = 0, kv_id = 0;
          memcpy(&ram_pixels, ram_made.data() + 0x00, 8);
          memcpy(&ram_id, ram_made.data() + 0x18, 4);
          memcpy(&ram_alloc, ram_made.data() + 0x20, 8);
          memcpy(&kv_id, kv_made.data() + 0x18, 4);

          auto verify_unlocked_during = [&](uint32_t sel, const std::string& arg, const char* label) {
            alarm(30);
            char fifo_path[320];
            snprintf(fifo_path, sizeof fifo_path, "%s/ios-%u-kv", path::g_shm_dir, kv_id);
            unlink(fifo_path);
            if (mkfifo(fifo_path, 0600) != 0) {
              alarm(0);
              check(false, label);
              return;
            }
            const uint64_t base_acq = shm::g_lock_acquires.load(std::memory_order_relaxed);
            struct BlockArg {
              uint32_t sel;
              std::string arg;
              std::atomic<bool> done{false};
              int32_t rc = -1;
            } ba{sel, arg};
            auto fn = +[](void* vp) -> void* {
              auto* a = static_cast<BlockArg*>(vp);
              std::vector<uint64_t> lo;
              std::vector<uint8_t> rep;
              a->rc = iosurface::method(a->sel, {}, a->arg, nullptr, lo, rep);
              a->done.store(true, std::memory_order_release);
              return nullptr;
            };
            pthread_t th;
            if (pthread_create(&th, nullptr, fn, &ba) != 0) {
              unlink(fifo_path);
              alarm(0);
              check(false, label);
              return;
            }

            // Wait until the worker released g->lock (SurfacePin) and took kv_lock_for(kv_id).
            bool entered_kv = false;
            for (int i = 0; i < 2000; ++i) {
              if (shm::g_lock_acquires.load(std::memory_order_relaxed) >= base_acq + 2 &&
                  shm::g_locks_held.load(std::memory_order_relaxed) >= 1) {
                entered_kv = true;
                break;
              }
              usleep(1000);
            }
            usleep(5000);

            const bool quiesce_held = shm::g_quiesce_active.load(std::memory_order_relaxed) >= 1;
            bool ops_ok = entered_kv && quiesce_held && !ba.done.load(std::memory_order_acquire);
            if (ops_ok) {
              uint64_t gpu_at = 0, gpu_len = 0;
              if (!iosurface::pages_for_gpu(ram_id, ram_pixels, ram_alloc, &gpu_at, &gpu_len)) ops_ok = false;

              std::vector<uint8_t> looked, created, rep;
              if (iosurface::method(4, {ram_id}, "", nullptr, out, looked) != 0) {
                ops_ok = false;
              } else {
                const uint64_t rel_ram[6] = {ram_id};
                if (iosurface::trap(5, rel_ram) != 0) ops_ok = false;
              }

              if (iosurface::method(0, {}, "", &p, out, created) != 0 || created.size() < 0x1c) {
                ops_ok = false;
              } else {
                uint32_t other_id = 0;
                memcpy(&other_id, created.data() + 0x18, 4);
                check(((other_id ^ kv_id) & 63) != 0, "other_id uses a distinct KV stripe");
                if (iosurface::method(9, {}, make_set_one(other_id, "ParK", "ParV"), nullptr, out, rep) != 0 ||
                    iosurface::method(10, {}, make_key_arg(other_id, "ParK"), nullptr, out, rep) != 0 ||
                    !reply_has(rep, "ParV")) {
                  ops_ok = false;
                }
                const uint64_t rel_other[6] = {other_id};
                if (iosurface::trap(5, rel_other) != 0) ops_ok = false;
              }
            }
            const bool still_blocked = !ba.done.load(std::memory_order_acquire);
            const bool unblocked = unblock_fifo(fifo_path);
            pthread_join(th, nullptr);
            alarm(0);
            const bool quiesce_released = shm::g_quiesce_active.load(std::memory_order_relaxed) == 0;
            check(ops_ok && still_blocked && unblocked && ba.rc == 0 && quiesce_released, label);
          };

          verify_unlocked_during(10, make_key_arg(kv_id, "AnyKey"),
                                 "g->lock stays unlocked during blocked selector 10 (get_value) I/O");
          verify_unlocked_during(9, make_set_one(kv_id, "AnyKey", "AnyVal"),
                                 "g->lock stays unlocked during blocked selector 9 (set_value) I/O");
          verify_unlocked_during(11, make_key_arg(kv_id, "AnyKey"),
                                 "g->lock stays unlocked during blocked selector 11 (remove_value) I/O");

          const uint64_t rel_kv[6] = {kv_id};
          const uint64_t rel_ram[6] = {ram_id};
          iosurface::trap(5, rel_kv);
          iosurface::trap(5, rel_ram);
        }
        gpu::g_ram_fd = -1;
        gpu::g_ram_size = 0;
        close(ram_fd);
      } else if (ram_fd >= 0) {
        close(ram_fd);
      }
    }

    // Releasing the last client reference (trap 5 / drop_global) while a KV write is
    // blocked in flight must not unlink ios-<id>-kv early or crash on the unmapped state
    // page, and must clean up both ios-<id> and ios-<id>-kv once the KV op unpins.
    {
      iosurface::Props p{};
      p.width = p.height = 16;
      p.pixel_format = 0x42475241;
      std::vector<uint64_t> out;
      std::vector<uint8_t> made, looked;
      check(iosurface::method(0, {}, "", &p, out, made) == 0 && made.size() >= 0x1c,
            "create surface for drop_global vs KV I/O race check");
      if (made.size() >= 0x1c) {
        uint32_t race_id = 0;
        memcpy(&race_id, made.data() + 0x18, 4);
        const uint64_t rel[6] = {race_id};
        char fifo_path[320];
        snprintf(fifo_path, sizeof fifo_path, "%s/ios-%u-kv", path::g_shm_dir, race_id);
        unlink(fifo_path);
        alarm(30);
        const bool fifo_ok = mkfifo(fifo_path, 0600) == 0;
        check(fifo_ok, "create FIFO for drop_global vs KV race");
        if (!fifo_ok) {
          alarm(0);
          iosurface::trap(5, rel);
        } else {
          const uint64_t base_acq = shm::g_lock_acquires.load(std::memory_order_relaxed);
          struct RaceArg {
            std::string arg;
            std::atomic<bool> done{false};
            int32_t rc = -1;
          } ra{make_set_one(race_id, "RaceK", "RaceV")};
          auto fn = +[](void* vp) -> void* {
            auto* a = static_cast<RaceArg*>(vp);
            std::vector<uint64_t> lo;
            std::vector<uint8_t> rep;
            a->rc = iosurface::method(9, {}, a->arg, nullptr, lo, rep);
            a->done.store(true, std::memory_order_release);
            return nullptr;
          };
          pthread_t th;
          const bool th_ok = pthread_create(&th, nullptr, fn, &ra) == 0;
          if (!th_ok) {
            unlink(fifo_path);
            alarm(0);
            iosurface::trap(5, rel);
            check(false, "concurrent trap 5 defers cleanup until in-flight KV write finishes and unlinks ios-<id>-kv");
          } else {
            bool entered_kv = false;
            for (int i = 0; i < 2000; ++i) {
              if (shm::g_lock_acquires.load(std::memory_order_relaxed) >= base_acq + 2 &&
                  shm::g_locks_held.load(std::memory_order_relaxed) >= 1) {
                entered_kv = true;
                break;
              }
              usleep(1000);
            }
            usleep(5000);

            constexpr uint64_t kNotFound = 0xe00002f0u;
            const bool quiesce_held = shm::g_quiesce_active.load(std::memory_order_relaxed) >= 1;
            const uint64_t trap_rc = iosurface::trap(5, rel);
            const uint64_t dup_trap_rc = iosurface::trap(5, rel);
            const uint64_t trap4_rc = iosurface::trap(4, rel);
            const bool pinned_alive = access(fifo_path, F_OK) == 0 && !ra.done.load(std::memory_order_acquire);

            const bool unblocked = unblock_fifo(fifo_path);
            pthread_join(th, nullptr);
            alarm(0);

            const bool quiesce_released = shm::g_quiesce_active.load(std::memory_order_relaxed) == 0;
            const bool gone_after =
                iosurface::method(4, {race_id}, "", nullptr, out, looked) == static_cast<int32_t>(0xe00002f0);
            const bool kv_cleaned = access(fifo_path, F_OK) != 0 && errno == ENOENT;
            check(entered_kv && quiesce_held && quiesce_released && trap_rc == 0 && dup_trap_rc == kNotFound &&
                      trap4_rc == kNotFound && pinned_alive && unblocked && ra.rc == 0 && gone_after && kv_cleaned,
                  "concurrent trap 5 defers cleanup until in-flight KV write finishes and unlinks ios-<id>-kv");
          }
        }
      }
    }

    // When a surviving reference (such as a Mach port) retains the surface, detaching the
    // writer's last local mapping while selector 9 is blocked in KV I/O must still publish
    // kStAttachSeed and kStAttachSize onto the shared state page for surviving clients.
    {
      iosurface::Props p{};
      p.width = p.height = 16;
      p.pixel_format = 0x42475241;
      std::vector<uint64_t> out(1, 0);
      std::vector<uint8_t> made, looked, rep;
      check(iosurface::method(0, {}, "", &p, out, made) == 0 && made.size() >= 0x1c,
            "create surface for surviving-port KV publish race check");
      if (made.size() >= 0x1c) {
        uint64_t st0 = 0;
        uint32_t sid = 0;
        memcpy(&st0, made.data() + 0x08, 8);
        memcpy(&sid, made.data() + 0x18, 4);
        const uint64_t rel[6] = {sid};
        uint32_t seed_before = 0, size_before = 0;
        const bool init_ok =
            iosurface::method(9, {}, make_set_one(sid, "Init", "Old"), nullptr, out, rep) == 0 && rep.size() == 4;
        if (st0) {
          memcpy(&seed_before, reinterpret_cast<const uint8_t*>(st0 + 0x20), 4);
          memcpy(&size_before, reinterpret_cast<const uint8_t*>(st0 + 0x28), 4);
        }
        ipc::g_next_port = 11;
        const bool port_ok = iosurface::method(35, {sid}, "", nullptr, out, looked) == 0 && out[0] == 11;
        ipc::g_next_port = 0;
        check(init_ok && seed_before == 3 && size_before > 0 && port_ok,
              "seed baseline attachment and retain port reference");

        if (!port_ok) {
          iosurface::trap(5, rel);
        } else {
          char fifo_path[320];
          snprintf(fifo_path, sizeof fifo_path, "%s/ios-%u-kv", path::g_shm_dir, sid);
          unlink(fifo_path);
          alarm(30);
          const bool fifo_ok = mkfifo(fifo_path, 0600) == 0;
          check(fifo_ok, "create FIFO for surviving-port KV publish race");
          if (!fifo_ok) {
            alarm(0);
            iosurface::trap(5, rel);
            iosurface::port_gone(sid);
          } else {
            const uint64_t base_acq = shm::g_lock_acquires.load(std::memory_order_relaxed);
            struct PublishArg {
              std::string arg;
              std::atomic<bool> done{false};
              int32_t rc = -1;
              uint32_t seed = 0;
            } pa{make_set_one(sid, "SurviveK", "SurviveValueLong")};
            auto fn = +[](void* vp) -> void* {
              auto* a = static_cast<PublishArg*>(vp);
              std::vector<uint64_t> lo;
              std::vector<uint8_t> lrep;
              a->rc = iosurface::method(9, {}, a->arg, nullptr, lo, lrep);
              if (lrep.size() == 4) memcpy(&a->seed, lrep.data(), 4);
              a->done.store(true, std::memory_order_release);
              return nullptr;
            };
            pthread_t th;
            const bool th_ok = pthread_create(&th, nullptr, fn, &pa) == 0;
            if (!th_ok) {
              unlink(fifo_path);
              alarm(0);
              iosurface::trap(5, rel);
              iosurface::port_gone(sid);
              check(false, "detached writer still publishes kStAttachSeed and kStAttachSize to surviving clients");
            } else {
              bool entered_kv = false;
              for (int i = 0; i < 2000; ++i) {
                if (shm::g_lock_acquires.load(std::memory_order_relaxed) >= base_acq + 2 &&
                    shm::g_locks_held.load(std::memory_order_relaxed) >= 1) {
                  entered_kv = true;
                  break;
                }
                usleep(1000);
              }
              usleep(5000);

              constexpr uint64_t kNotFound = 0xe00002f0u;
              const uint64_t trap_rc = iosurface::trap(5, rel);
              const uint64_t dup_trap_rc = iosurface::trap(5, rel);
              const uint64_t trap4_rc = iosurface::trap(4, rel);
              const bool pinned_alive = access(fifo_path, F_OK) == 0 && !pa.done.load(std::memory_order_acquire);

              const bool unblocked = unblock_fifo(fifo_path);
              pthread_join(th, nullptr);
              alarm(0);

              looked.clear();
              const bool relooked = iosurface::method(4, {sid}, "", nullptr, out, looked) == 0 && looked.size() >= 0x1c;
              uint64_t st2 = 0;
              uint32_t seed_after = 0, size_after = 0;
              if (relooked) {
                memcpy(&st2, looked.data() + 0x08, 8);
                if (st2) {
                  memcpy(&seed_after, reinterpret_cast<const uint8_t*>(st2 + 0x20), 4);
                  memcpy(&size_after, reinterpret_cast<const uint8_t*>(st2 + 0x28), 4);
                }
              }
              std::vector<uint8_t> all_rep, one_rep;
              const bool read_all = iosurface::method(10, {}, make_key_arg(sid, ""), nullptr, out, all_rep) == 0 &&
                                    all_rep.size() > 12;
              const bool read_one =
                  iosurface::method(10, {}, make_key_arg(sid, "SurviveK"), nullptr, out, one_rep) == 0 &&
                  reply_has(one_rep, "SurviveValueLong");
              uint32_t reply_seed = 0;
              if (one_rep.size() >= 4) memcpy(&reply_seed, one_rep.data(), 4);
              check(entered_kv && trap_rc == 0 && dup_trap_rc == kNotFound && trap4_rc == kNotFound && pinned_alive &&
                        unblocked && pa.rc == 0 && pa.seed == seed_before + 2 && relooked && seed_after == pa.seed &&
                        read_all && size_after == all_rep.size() - 12 && size_after != size_before && read_one &&
                        reply_seed == pa.seed,
                    "detached writer still publishes kStAttachSeed and kStAttachSize to surviving clients");

              // Also verify a KV write/remove with no local mapping at all (only the surviving
              // port ref) updates kStAttachSeed and kStAttachSize via the state-page fallback.
              if (relooked) {
                const bool dropped_local = iosurface::trap(5, rel) == 0;
                rep.clear();
                const bool set_nolocal =
                    iosurface::method(9, {}, make_set_one(sid, "NoLocalK", "NoLocalVal"), nullptr, out, rep) == 0 &&
                    rep.size() == 4;
                uint32_t nolocal_seed = 0;
                if (set_nolocal) memcpy(&nolocal_seed, rep.data(), 4);
                looked.clear();
                const bool relooked2 =
                    iosurface::method(4, {sid}, "", nullptr, out, looked) == 0 && looked.size() >= 0x1c;
                uint64_t st3 = 0;
                uint32_t seed3 = 0, size3 = 0;
                if (relooked2) {
                  memcpy(&st3, looked.data() + 0x08, 8);
                  if (st3) {
                    memcpy(&seed3, reinterpret_cast<const uint8_t*>(st3 + 0x20), 4);
                    memcpy(&size3, reinterpret_cast<const uint8_t*>(st3 + 0x28), 4);
                  }
                }
                all_rep.clear();
                one_rep.clear();
                const bool read_all2 =
                    iosurface::method(10, {}, make_key_arg(sid, ""), nullptr, out, all_rep) == 0 && all_rep.size() > 12;
                const bool read_one2 =
                    iosurface::method(10, {}, make_key_arg(sid, "NoLocalK"), nullptr, out, one_rep) == 0 &&
                    reply_has(one_rep, "NoLocalVal");
                check(dropped_local && set_nolocal && nolocal_seed == seed_after + 2 && relooked2 &&
                          seed3 == nolocal_seed && read_all2 && size3 == all_rep.size() - 12 && read_one2,
                      "unmapped writer publishes kStAttachSeed and kStAttachSize via state-page fallback");
                if (relooked2) {
                  const bool dropped_local2 = iosurface::trap(5, rel) == 0;
                  rep.clear();
                  const bool rm_nolocal =
                      iosurface::method(11, {}, make_key_arg(sid, "NoLocalK"), nullptr, out, rep) == 0 &&
                      rep.size() == 4;
                  uint32_t rm_seed = 0;
                  if (rm_nolocal) memcpy(&rm_seed, rep.data(), 4);
                  looked.clear();
                  const bool relooked3 =
                      iosurface::method(4, {sid}, "", nullptr, out, looked) == 0 && looked.size() >= 0x1c;
                  uint64_t st4 = 0;
                  uint32_t seed4 = 0, size4 = 0;
                  if (relooked3) {
                    memcpy(&st4, looked.data() + 0x08, 8);
                    if (st4) {
                      memcpy(&seed4, reinterpret_cast<const uint8_t*>(st4 + 0x20), 4);
                      memcpy(&size4, reinterpret_cast<const uint8_t*>(st4 + 0x28), 4);
                    }
                    iosurface::trap(5, rel);
                  }
                  check(dropped_local2 && rm_nolocal && rm_seed == seed3 + 2 && relooked3 && seed4 == rm_seed &&
                            size4 == size_after,
                        "unmapped remove_value updates kStAttachSeed and kStAttachSize via state-page fallback");
                }
              }
              iosurface::port_gone(sid);
              const bool gone_final =
                  iosurface::method(4, {sid}, "", nullptr, out, looked) == static_cast<int32_t>(0xe00002f0);
              const bool kv_gone = access(fifo_path, F_OK) != 0 && errno == ENOENT;
              check(gone_final && kv_gone, "releasing final surviving port cleans up surface and KV file");
            }
          }
        }
      }
    }

    // Forking while an in-flight KV op keeps an orphaned (refs == 0, busy > 0) mapping in
    // g_local must defer vm::release() in the child until finish_fork_cleanup() runs after
    // VM/memobj locks are reset, and skip vm::release() completely on spawn/exec reset().
    {
      iosurface::Props p{};
      p.width = p.height = 16;
      p.pixel_format = 0x42475241;
      std::vector<uint64_t> out;
      std::vector<uint8_t> made, looked;
      check(iosurface::method(0, {}, "", &p, out, made) == 0 && made.size() >= 0x28,
            "create surface for fork orphan mapping cleanup check");
      if (made.size() >= 0x28) {
        uint64_t state_addr = 0, alloc_size = 0;
        uint32_t fid = 0;
        memcpy(&state_addr, made.data() + 0x08, 8);
        memcpy(&fid, made.data() + 0x18, 4);
        memcpy(&alloc_size, made.data() + 0x20, 8);
        const uint64_t expected_len = vm::kPage + alloc_size;
        const uint64_t rel[6] = {fid};
        char fifo_path[320];
        snprintf(fifo_path, sizeof fifo_path, "%s/ios-%u-kv", path::g_shm_dir, fid);
        unlink(fifo_path);
        alarm(30);
        const bool fifo_ok = mkfifo(fifo_path, 0600) == 0;
        check(fifo_ok, "create FIFO for fork orphan mapping cleanup check");
        if (!fifo_ok) {
          alarm(0);
          iosurface::trap(5, rel);
        } else {
          const uint64_t base_acq = shm::g_lock_acquires.load(std::memory_order_relaxed);
          struct ForkArg {
            std::string arg;
            std::atomic<bool> done{false};
            int32_t rc = -1;
          } fa{make_set_one(fid, "ForkK", "ForkV")};
          auto fn = +[](void* vp) -> void* {
            auto* a = static_cast<ForkArg*>(vp);
            std::vector<uint64_t> lo;
            std::vector<uint8_t> lrep;
            a->rc = iosurface::method(9, {}, a->arg, nullptr, lo, lrep);
            a->done.store(true, std::memory_order_release);
            return nullptr;
          };
          pthread_t th;
          const bool th_ok = pthread_create(&th, nullptr, fn, &fa) == 0;
          if (!th_ok) {
            unlink(fifo_path);
            alarm(0);
            iosurface::trap(5, rel);
            check(false, "fork child defers orphaned mapping release until finish_fork_cleanup");
          } else {
            bool entered_kv = false;
            for (int i = 0; i < 2000; ++i) {
              if (shm::g_lock_acquires.load(std::memory_order_relaxed) >= base_acq + 2 &&
                  shm::g_locks_held.load(std::memory_order_relaxed) >= 1) {
                entered_kv = true;
                break;
              }
              usleep(1000);
            }
            usleep(5000);

            constexpr uint64_t kNotFound = 0xe00002f0u;
            const int rel_before = vm::g_release_calls.load(std::memory_order_relaxed);
            const uint64_t trap5_rc = iosurface::trap(5, rel);
            const uint64_t trap4_rc = iosurface::trap(4, rel);
            const bool detach_deferred = vm::g_release_calls.load(std::memory_order_relaxed) == rel_before;

            fflush(stdout);
            fflush(stderr);
            iosurface::before_fork();
            pid_t plain_child = ::fork();
            iosurface::after_fork(plain_child == 0);
            if (plain_child == 0) {
              alarm(15);
              bool cok = vm::g_release_calls.load(std::memory_order_relaxed) == rel_before;
              iosurface::reset_after_fork();
              cok = cok && vm::g_release_calls.load(std::memory_order_relaxed) == rel_before;
              cok = cok && iosurface::trap(4, rel) == kNotFound && iosurface::trap(5, rel) == kNotFound;
              iosurface::finish_fork_cleanup();
              cok = cok && vm::g_release_calls.load(std::memory_order_relaxed) == rel_before + 1 &&
                    vm::g_last_released_addr.load(std::memory_order_relaxed) == state_addr &&
                    vm::g_last_released_len.load(std::memory_order_relaxed) == expected_len;
              iosurface::finish_fork_cleanup();
              cok = cok && vm::g_release_calls.load(std::memory_order_relaxed) == rel_before + 1;
              _exit(cok ? 0 : 1);
            }
            int st1 = 0;
            bool plain_ok = false;
            if (plain_child > 0) {
              while (waitpid(plain_child, &st1, 0) < 0 && errno == EINTR) {}
              plain_ok = WIFEXITED(st1) && WEXITSTATUS(st1) == 0;
            }

            fflush(stdout);
            fflush(stderr);
            iosurface::before_fork();
            pid_t spawn_child = ::fork();
            iosurface::after_fork(spawn_child == 0);
            if (spawn_child == 0) {
              alarm(15);
              iosurface::reset_after_fork();
              bool cok = vm::g_release_calls.load(std::memory_order_relaxed) == rel_before;
              iosurface::reset();
              cok = cok && vm::g_release_calls.load(std::memory_order_relaxed) == rel_before;
              iosurface::finish_fork_cleanup();
              cok = cok && vm::g_release_calls.load(std::memory_order_relaxed) == rel_before;
              _exit(cok ? 0 : 1);
            }
            int st2 = 0;
            bool spawn_ok = false;
            if (spawn_child > 0) {
              while (waitpid(spawn_child, &st2, 0) < 0 && errno == EINTR) {}
              spawn_ok = WIFEXITED(st2) && WEXITSTATUS(st2) == 0;
            }

            // Simulate execve(), which calls reset_after_fork() without before_fork()/after_fork().
            fflush(stdout);
            fflush(stderr);
            pid_t exec_child = ::fork();
            if (exec_child == 0) {
              alarm(15);
              iosurface::reset_after_fork();
              iosurface::finish_fork_cleanup();
              bool cok = vm::g_release_calls.load(std::memory_order_relaxed) == rel_before;
              iosurface::reset();
              cok = cok && vm::g_release_calls.load(std::memory_order_relaxed) == rel_before;
              _exit(cok ? 0 : 1);
            }
            int st3 = 0;
            bool exec_ok = false;
            if (exec_child > 0) {
              while (waitpid(exec_child, &st3, 0) < 0 && errno == EINTR) {}
              exec_ok = WIFEXITED(st3) && WEXITSTATUS(st3) == 0;
            }

            const bool parent_still_pinned =
                vm::g_release_calls.load(std::memory_order_relaxed) == rel_before &&
                !fa.done.load(std::memory_order_acquire);
            const bool unblocked = unblock_fifo(fifo_path);
            pthread_join(th, nullptr);
            alarm(0);

            const bool parent_released =
                vm::g_release_calls.load(std::memory_order_relaxed) == rel_before + 1 &&
                vm::g_last_released_addr.load(std::memory_order_relaxed) == state_addr &&
                vm::g_last_released_len.load(std::memory_order_relaxed) == expected_len;
            const bool gone_after =
                iosurface::method(4, {fid}, "", nullptr, out, looked) == static_cast<int32_t>(0xe00002f0);
            const bool kv_cleaned = access(fifo_path, F_OK) != 0 && errno == ENOENT;
            const bool quiesce_released = shm::g_quiesce_active.load(std::memory_order_relaxed) == 0;
            check(entered_kv && trap5_rc == 0 && trap4_rc == kNotFound && detach_deferred && plain_ok &&
                      spawn_ok && exec_ok && parent_still_pinned && unblocked && fa.rc == 0 && parent_released &&
                      gone_after && kv_cleaned && quiesce_released,
                  "fork child defers orphaned mapping release until finish_fork_cleanup and skips it on reset");
          }
        }
      }
    }

    // When a surviving port keeps a surface alive without a local mapping and the fallback
    // state-page mapping fails, selectors 9, 10, and 11 must fail with kIOReturnNoMemory
    // without touching the KV file, kStAttachSeed, kStAttachSize, or leaking global refs.
    {
      auto read_all_bytes = [](const char* path, std::vector<uint8_t>& dst) {
        dst.clear();
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) return false;
        uint8_t buf[512];
        while (true) {
          ssize_t n = read(fd, buf, sizeof buf);
          if (n < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return false;
          }
          if (n == 0) break;
          dst.insert(dst.end(), buf, buf + n);
        }
        close(fd);
        return true;
      };

      iosurface::Props p{};
      p.width = p.height = 16;
      p.pixel_format = 0x42475241;
      std::vector<uint64_t> out(1, 0);
      std::vector<uint8_t> made, looked, rep;
      check(iosurface::method(0, {}, "", &p, out, made) == 0 && made.size() >= 0x1c,
            "create surface for failed fallback state-mapping check");
      if (made.size() >= 0x1c) {
        uint64_t st0 = 0;
        uint32_t msid = 0;
        memcpy(&st0, made.data() + 0x08, 8);
        memcpy(&msid, made.data() + 0x18, 4);
        const uint64_t rel[6] = {msid};
        const bool set_v1 =
            iosurface::method(9, {}, make_set_one(msid, "PersistK", "PersistV1"), nullptr, out, rep) == 0;
        const bool set_v2 =
            iosurface::method(9, {}, make_set_one(msid, "PersistK", "PersistV2"), nullptr, out, rep) == 0;
        uint32_t seed_before = 0, size_before = 0;
        if (st0) {
          memcpy(&seed_before, reinterpret_cast<const uint8_t*>(st0 + 0x20), 4);
          memcpy(&size_before, reinterpret_cast<const uint8_t*>(st0 + 0x28), 4);
        }
        ipc::g_next_port = 13;
        const bool port_ok = iosurface::method(35, {msid}, "", nullptr, out, looked) == 0 && out[0] == 13;
        ipc::g_next_port = 0;
        const bool dropped_local = port_ok && iosurface::trap(5, rel) == 0;

        if (!dropped_local) {
          if (!port_ok) iosurface::trap(5, rel);
          else iosurface::port_gone(msid);
          check(false, "failed fallback state-page mapping rejects KV calls without mutating KV or state");
        } else {
          // Confirm unmapped selector 10 succeeds and sees the real seed while ios-<id> is intact.
          rep.clear();
          const bool get_unmapped_ok =
              iosurface::method(10, {}, make_key_arg(msid, "PersistK"), nullptr, out, rep) == 0 &&
              reply_has(rep, "PersistV2");
          uint32_t unmapped_seed = 0;
          if (rep.size() >= 4) memcpy(&unmapped_seed, rep.data(), 4);

          char state_path[320], bak_path[320], kv_path[320];
          snprintf(state_path, sizeof state_path, "%s/ios-%u", path::g_shm_dir, msid);
          snprintf(bak_path, sizeof bak_path, "%s/ios-%u.bak", path::g_shm_dir, msid);
          snprintf(kv_path, sizeof kv_path, "%s/ios-%u-kv", path::g_shm_dir, msid);

          std::vector<uint8_t> kv_before, kv_after;
          const bool read_before = read_all_bytes(kv_path, kv_before) && !kv_before.empty();
          const bool moved_aside = rename(state_path, bak_path) == 0;

          constexpr int32_t kNoMemory = static_cast<int32_t>(0xe00002bd);
          constexpr int32_t kNotFound = static_cast<int32_t>(0xe00002f0);
          bool rejected_ok = false;
          if (moved_aside) {
            const int32_t rc_set1 =
                iosurface::method(9, {}, make_set_one(msid, "BlockedK", "BlockedV"), nullptr, out, rep);
            const int32_t rc_set_dict =
                iosurface::method(9, {}, make_set_dict(msid, {{"PersistK", "Corrupted"}}), nullptr, out, rep);
            const int32_t rc_get1 = iosurface::method(10, {}, make_key_arg(msid, "PersistK"), nullptr, out, rep);
            const int32_t rc_get_all = iosurface::method(10, {}, make_key_arg(msid, ""), nullptr, out, rep);
            const int32_t rc_rm1 = iosurface::method(11, {}, make_key_arg(msid, "PersistK"), nullptr, out, rep);
            const int32_t rc_rm_all = iosurface::method(11, {}, make_key_arg(msid, ""), nullptr, out, rep);
            const bool read_after = read_all_bytes(kv_path, kv_after);
            rejected_ok = rc_set1 == kNoMemory && rc_set_dict == kNoMemory && rc_get1 == kNoMemory &&
                          rc_get_all == kNoMemory && rc_rm1 == kNoMemory && rc_rm_all == kNoMemory &&
                          read_after && kv_after == kv_before;
            rename(bak_path, state_path);
          }

          looked.clear();
          const bool relooked =
              iosurface::method(4, {msid}, "", nullptr, out, looked) == 0 && looked.size() >= 0x1c;
          uint64_t st1 = 0;
          uint32_t seed_after = 0, size_after = 0;
          if (relooked) {
            memcpy(&st1, looked.data() + 0x08, 8);
            if (st1) {
              memcpy(&seed_after, reinterpret_cast<const uint8_t*>(st1 + 0x20), 4);
              memcpy(&size_after, reinterpret_cast<const uint8_t*>(st1 + 0x28), 4);
            }
          }
          std::vector<uint8_t> keep_rep, blocked_rep;
          const bool keep_ok =
              iosurface::method(10, {}, make_key_arg(msid, "PersistK"), nullptr, out, keep_rep) == 0 &&
              reply_has(keep_rep, "PersistV2");
          uint32_t keep_seed = 0;
          if (keep_rep.size() >= 4) memcpy(&keep_seed, keep_rep.data(), 4);
          const bool blocked_absent =
              iosurface::method(10, {}, make_key_arg(msid, "BlockedK"), nullptr, out, blocked_rep) == 0 &&
              blocked_rep.empty();

          if (relooked) iosurface::trap(5, rel);
          iosurface::port_gone(msid);
          const bool gone_final = iosurface::method(4, {msid}, "", nullptr, out, looked) == kNotFound;
          const bool files_gone = access(state_path, F_OK) != 0 && errno == ENOENT &&
                                  access(kv_path, F_OK) != 0 && errno == ENOENT;
          check(set_v1 && set_v2 && seed_before == 5 && size_before > 0 && get_unmapped_ok &&
                    unmapped_seed == seed_before && read_before && moved_aside && rejected_ok &&
                    relooked && seed_after == seed_before && size_after == size_before && keep_ok &&
                    keep_seed == seed_before && blocked_absent && gone_final && files_gone,
                "failed fallback state-page mapping rejects KV calls without mutating KV or state");
        }
      }
    }
    // Verify reply() serializes plane extended pixels at exact IOSurface.framework offsets
    // (o + 0x88 right, o + 0x8c bottom, o + 0x90 left, o + 0x94 top) on both create and lookup.
    {
      auto reply_u32 = [](const std::vector<uint8_t>& buf, size_t off) {
        uint32_t v = 0;
        if (off + 4 <= buf.size()) memcpy(&v, buf.data() + off, 4);
        return v;
      };

      // CMPhoto 1216x2633 '420f' with ext_bottom=1 on plane 0.
      iosurface::Props p{};
      p.width = 1216;
      p.height = 2633;
      p.pixel_format = 0x34323066;  // '420f'
      p.plane_count = 2;
      p.planes[0] = {1216, 2633, 0, 1216, 2634ull * 1216, 1, 1, 1};
      p.planes[0].ext_bottom = 1;
      p.planes[1] = {608, 1317, 2634ull * 1216, 1216, 1317ull * 1216, 2, 1, 1};
      p.alloc_size = (2634ull + 1317ull) * 1216;
      std::vector<uint64_t> out;
      std::vector<uint8_t> made, looked;
      check(iosurface::method(0, {}, "", &p, out, made) == 0 && made.size() == 0x88 + 2 * 0x98,
            "create 1216x2633 420f surface with ext_bottom=1");
      if (made.size() == 0x88 + 2 * 0x98) {
        uint32_t sid = reply_u32(made, 0x18);
        const size_t o0 = 0x88, o1 = 0x88 + 0x98;
        check(reply_u32(made, o0 + 0x88) == 0 && reply_u32(made, o0 + 0x8c) == 1 &&
                  reply_u32(made, o0 + 0x90) == 0 && reply_u32(made, o0 + 0x94) == 0 &&
                  reply_u32(made, o1 + 0x88) == 0 && reply_u32(made, o1 + 0x8c) == 0 &&
                  reply_u32(made, o1 + 0x90) == 0 && reply_u32(made, o1 + 0x94) == 0,
              "420f create reply writes ext_bottom=1 at o + 0x8c on plane 0 only");
        check(iosurface::method(4, {sid}, "", nullptr, out, looked) == 0 &&
                  looked.size() == 0x88 + 2 * 0x98 && reply_u32(looked, o0 + 0x8c) == 1,
              "420f lookup reply preserves ext_bottom=1");
        const uint64_t rel[6] = {sid};
        iosurface::trap(5, rel);
        iosurface::trap(5, rel);
      }

      // All four distinct non-zero extended values on two planes (verify no swapped fields).
      iosurface::Props q{};
      q.width = 64;
      q.height = 32;
      q.plane_count = 2;
      q.planes[0] = {64, 32, 0, 0, 0, 1, 1, 1};
      q.planes[0].ext_left = 2;
      q.planes[0].ext_right = 3;
      q.planes[0].ext_top = 4;
      q.planes[0].ext_bottom = 5;
      q.planes[1] = {32, 16, 0, 0, 0, 2, 1, 1};
      q.planes[1].ext_left = 6;
      q.planes[1].ext_right = 7;
      q.planes[1].ext_top = 8;
      q.planes[1].ext_bottom = 9;
      made.clear();
      looked.clear();
      check(iosurface::method(0, {}, "", &q, out, made) == 0 && made.size() == 0x88 + 2 * 0x98,
            "create 2-plane surface with distinct ext_left/right/top/bottom");
      if (made.size() == 0x88 + 2 * 0x98) {
        uint32_t qid = reply_u32(made, 0x18);
        const size_t o0 = 0x88, o1 = 0x88 + 0x98;
        check(reply_u32(made, o0 + 0x88) == 3 && reply_u32(made, o0 + 0x8c) == 5 &&
                  reply_u32(made, o0 + 0x90) == 2 && reply_u32(made, o0 + 0x94) == 4 &&
                  reply_u32(made, o1 + 0x88) == 7 && reply_u32(made, o1 + 0x8c) == 9 &&
                  reply_u32(made, o1 + 0x90) == 6 && reply_u32(made, o1 + 0x94) == 8,
              "create reply maps right/bottom/left/top to o+0x88/0x8c/0x90/0x94");
        check(iosurface::method(4, {qid}, "", nullptr, out, looked) == 0 &&
                  looked.size() == 0x88 + 2 * 0x98 &&
                  reply_u32(looked, o0 + 0x88) == 3 && reply_u32(looked, o0 + 0x8c) == 5 &&
                  reply_u32(looked, o0 + 0x90) == 2 && reply_u32(looked, o0 + 0x94) == 4 &&
                  reply_u32(looked, o1 + 0x88) == 7 && reply_u32(looked, o1 + 0x8c) == 9 &&
                  reply_u32(looked, o1 + 0x90) == 6 && reply_u32(looked, o1 + 0x94) == 8,
              "lookup reply preserves all four extended pixel fields on both planes");
        const uint64_t rel[6] = {qid};
        iosurface::trap(5, rel);
        iosurface::trap(5, rel);
      }

      iosurface::Props flat{};
      flat.width = 124;
      flat.height = 156;
      flat.pixel_format = 0x4c303038;  // L008
      flat.bytes_per_row = 160;
      flat.offset = 162;
      flat.alloc_size = 25600;
      flat.planes[0].ext_right = 34;
      flat.planes[0].ext_bottom = 3;
      flat.planes[0].ext_left = 2;
      flat.planes[0].ext_top = 1;
      auto flat_reply = [&](const std::vector<uint8_t>& buf) {
        return buf.size() == 0x88 + 0x98 && reply_u32(buf, 0x58) == 0 && reply_u32(buf, 0x40) == 162 &&
               reply_u32(buf, 0x110) == 34 && reply_u32(buf, 0x114) == 3 &&
               reply_u32(buf, 0x118) == 2 && reply_u32(buf, 0x11c) == 1;
      };
      made.clear();
      looked.clear();
      check(iosurface::method(0, {}, "", &flat, out, made) == 0 && flat_reply(made),
            "non-planar create reply stores all four edges in record zero");
      if (!made.empty()) {
        uint32_t id = reply_u32(made, 0x18);
        check(iosurface::method(4, {id}, "", nullptr, out, looked) == 0 && flat_reply(looked),
              "non-planar lookup preserves record zero");
        const uint64_t rel[6] = {id};
        iosurface::trap(5, rel);
        iosurface::trap(5, rel);
      }
    }
    check(rmdir(path::g_shm_dir) == 0, "surface release cleans up ios-<id> and ios-<id>-kv");
  }

  // A video surface whose creator's plane geometry does not lay out is backed by
  // IOSurface's own planes for the format instead (#717: videocodecd's 2688x1242 '420v').
  {
    iosurface::Props p{};
    p.width = 2688;
    p.height = 1242;
    p.pixel_format = 0x34323076;  // '420v'
    p.alloc_size = 0x5dd970;
    p.plane_count = 2;
    p.planes[0] = {2688, 1242, 0, 0, 0, 1, 1, 1};
    p.planes[1] = {1344, 621, 0, 1344, 0, 2, 1, 1};  // a chroma row in pixels, two bytes an element
    check(iosurface::layout(p), "420v with a chroma stride short of its row takes derived planes");
    check(p.plane_count == 2 && p.planes[0].bytes_per_row == 2688 &&
              p.planes[1].bytes_per_row == 2688 && p.planes[1].offset == p.planes[0].size,
          "420v fallback keeps two planes, luma rows and chroma after luma");
  }
  {
    iosurface::Props p{};
    p.width = 2688;
    p.height = 1242;
    p.pixel_format = 0x34323076;  // '420v'
    p.alloc_size = 0x300000;      // shorter than the derived planes
    p.plane_count = 2;
    p.planes[0] = {2688, 1242, 0, 0, 0, 1, 1, 1};
    p.planes[1] = {1344, 621, 0, 1344, 0, 2, 1, 1};
    check(!iosurface::layout(p), "420v fallback still refuses a size short of its planes");
  }
  {
    iosurface::Props p{};
    p.width = 64;
    p.height = 2;
    p.pixel_format = 0x42475241;  // 'BGRA'
    p.alloc_size = 0x10000;
    p.plane_count = 1;
    p.planes[0] = {64, 2, 0, 100, 0, 4, 1, 1};  // stride short of a row
    check(!iosurface::layout(p), "a non-video plane with a short stride is still refused");
  }

  if (failures) {
    fprintf(stderr, "iosurfacetest: %d failed\n", failures);
    return 1;
  }
  printf("iosurfacetest: all ok\n");
  return 0;
}
