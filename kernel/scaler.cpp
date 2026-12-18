// SPDX-License-Identifier: GPL-3.0-or-later

#include "scaler.h"

#include <pthread.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <vector>

#include "log.h"
#include "signals.h"

namespace idroid::scaler {
namespace {

constexpr int32_t kIOReturnBadArgument = static_cast<int32_t>(0xe00002c2);
constexpr int32_t kIOReturnNotFound = static_cast<int32_t>(0xe00002f0);
constexpr int32_t kIOReturnUnsupported = static_cast<int32_t>(0xe00002c7);

constexpr uint32_t fourcc(const char (&s)[5]) {
  return uint32_t(uint8_t(s[0])) << 24 | uint32_t(uint8_t(s[1])) << 16 | uint32_t(uint8_t(s[2])) << 8 |
         uint8_t(s[3]);
}

// A pixel format's four characters, for the log.
struct Code {
  char s[5];
};
Code code(uint32_t f) { return {{char(f >> 24), char(f >> 16), char(f >> 8), char(f), 0}}; }

// The transfer request (selector 1), as IOSurfaceAccelerator fills it in: 0x1b0 bytes.
constexpr size_t kRequestSize = 0x1b0;
constexpr size_t kSrcId = 0x00, kDstId = 0x04;
// The options: the Transform option in the low bits (kMirrorX, kMirrorY, kTurn).
constexpr size_t kOptions = 0x20;
// The source rectangle in 16.16 fixed point, 64 bits each: x, y, width, height. A zero width
// is the whole surface.
constexpr size_t kSrcRect = 0x28;
// The destination rectangle in pixels, 32 bits each: x, y, width, height. A zero width is the
// whole surface.
constexpr size_t kDstRect = 0x60;

enum class Kind { kNone, kRgb32, kYuv8, kYuv10 };

struct Format {
  Kind kind = Kind::kNone;
  bool full_range = true;
  int r = 0, g = 0, b = 0, a = 0;  // byte of each component, in a 32-bit pixel
};

Format format_of(uint32_t f) {
  switch (f) {
    case fourcc("BGRA"): return {Kind::kRgb32, true, 2, 1, 0, 3};
    case fourcc("RGBA"): return {Kind::kRgb32, true, 0, 1, 2, 3};
    case 0x20:           return {Kind::kRgb32, true, 1, 2, 3, 0};  // kCVPixelFormatType_32ARGB
    case fourcc("420v"): return {Kind::kYuv8, false};
    case fourcc("420f"): return {Kind::kYuv8, true};
    case fourcc("x420"): return {Kind::kYuv10, false};
    case fourcc("xf20"): return {Kind::kYuv10, true};
    default:             return {};
  }
}

// Components travel as 16-bit units, 0 to 65535 for the codes' 0 to 255 (or 1023).
inline uint32_t unit8(uint8_t v) { return v * 257u; }
inline uint32_t unit10(uint16_t word) {  // the code is the word's high 10 bits
  const uint32_t c = word >> 6;
  return c << 6 | c >> 4;
}
inline uint8_t code8(uint32_t u) { return uint8_t((u * 255 + 32768) >> 16); }
inline uint16_t code10(uint32_t u) { return uint16_t(((u * 1023 + 32768) >> 16) << 6); }

struct Plane {
  uint8_t* p;
  uint64_t stride;
  int w, h, bpe;
};

// A surface's pixels as the scaler reads or writes them: a biplanar YCbCr surface's luma and
// chroma planes, or an RGB one's single plane.
struct Image {
  Format f;
  Plane pl[2];
  int w, h;
  bool yuv() const { return f.kind == Kind::kYuv8 || f.kind == Kind::kYuv10; }
  bool ten() const { return f.kind == Kind::kYuv10; }
};

// Whether `bytes` rows of `row` bytes, `stride` apart from `offset`, lie in `size` bytes.
bool rows_fit(uint64_t offset, uint64_t stride, uint64_t rows, uint64_t row, uint64_t size) {
  if (!rows || !row || stride < row || offset > size) return false;
  uint64_t last;
  if (__builtin_mul_overflow(rows - 1, stride, &last) || __builtin_add_overflow(last, row, &last)) return false;
  return last <= size - offset;
}

}  // namespace

bool knows(const iosurface::Props& p) {
  const Format f = format_of(p.pixel_format);
  if (f.kind == Kind::kNone || !p.width || !p.height || p.width > 16384 || p.height > 16384) return false;
  if (f.kind == Kind::kRgb32)
    return p.plane_count == 0 && p.bytes_per_element == 4 && p.element_width == 1 && p.element_height == 1 &&
           rows_fit(p.offset, p.bytes_per_row, p.height, p.width * 4, p.alloc_size);
  // Two planes, linear: luma of one component, chroma of two at half the width and height.
  const uint64_t unit = f.kind == Kind::kYuv10 ? 2 : 1;
  if (p.plane_count != 2) return false;
  for (int i = 0; i < 2; ++i) {
    const iosurface::Plane& pl = p.planes[i];
    const uint64_t w = i ? (p.width + 1) / 2 : p.width, h = i ? (p.height + 1) / 2 : p.height;
    if (pl.element_width != 1 || pl.element_height != 1 || pl.bytes_per_element != unit * (i ? 2 : 1) ||
        pl.width < w || pl.height < h || !rows_fit(pl.offset, pl.bytes_per_row, h, w * pl.bytes_per_element, p.alloc_size))
      return false;
  }
  return true;
}

namespace {

// (The surface is one knows().) Each plane is taken at the size 4:2:0 gives it, the size
// knows() checked against its rows and allocation: a plane that declares more is read no
// further.
Image image_of(const iosurface::Props& p, const uint8_t* base) {
  Image m{};
  m.f = format_of(p.pixel_format);
  m.w = int(p.width), m.h = int(p.height);
  uint8_t* b = const_cast<uint8_t*>(base);
  if (m.yuv()) {
    for (int i = 0; i < 2; ++i)
      m.pl[i] = {b + p.planes[i].offset, p.planes[i].bytes_per_row, i ? (m.w + 1) / 2 : m.w, i ? (m.h + 1) / 2 : m.h,
                 p.planes[i].bytes_per_element};
  } else {
    m.pl[0] = {b + p.offset, p.bytes_per_row, m.w, m.h, 4};  // IOSurfaceOffset: its pixel (0, 0)
  }
  return m;
}

// One component of the texel at `q`: byte `at` of it, or for 10 bits word `at`.
inline uint32_t texel(const uint8_t* q, int at, bool ten) {
  if (ten) {
    uint16_t w;
    memcpy(&w, q + 2 * at, 2);
    return unit10(w);
  }
  return unit8(q[at]);
}

// Bilinear, at (fx, fy) in 16.16 with the texels' centres on whole numbers, held to the
// plane's edges: the components `at[0..n)` of the texel.
inline void sample(const Plane& p, int32_t fx, int32_t fy, const int* at, int n, bool ten, uint32_t* out) {
  int x0 = fx >> 16, y0 = fy >> 16;
  const uint32_t ax = (uint32_t(fx) >> 8) & 0xff, ay = (uint32_t(fy) >> 8) & 0xff;
  int x1 = x0 + 1, y1 = y0 + 1;
  x0 = std::clamp(x0, 0, p.w - 1), x1 = std::clamp(x1, 0, p.w - 1);
  y0 = std::clamp(y0, 0, p.h - 1), y1 = std::clamp(y1, 0, p.h - 1);
  const uint8_t* q00 = p.p + uint64_t(y0) * p.stride + uint64_t(x0) * p.bpe;
  if (!ax && !ay) {
    for (int c = 0; c < n; ++c) out[c] = texel(q00, at[c], ten);
    return;
  }
  const uint8_t* q01 = p.p + uint64_t(y0) * p.stride + uint64_t(x1) * p.bpe;
  const uint8_t* q10 = p.p + uint64_t(y1) * p.stride + uint64_t(x0) * p.bpe;
  const uint8_t* q11 = p.p + uint64_t(y1) * p.stride + uint64_t(x1) * p.bpe;
  for (int c = 0; c < n; ++c) {
    const uint32_t top = (texel(q00, at[c], ten) * (256 - ax) + texel(q01, at[c], ten) * ax) >> 8;
    const uint32_t bottom = (texel(q10, at[c], ten) * (256 - ax) + texel(q11, at[c], ten) * ax) >> 8;
    out[c] = (top * (256 - ay) + bottom * ay) >> 8;
  }
}

// The colour conversion from the source's three components (Y'CbCr or RGB) to the
// destination's: an affine map in 16-bit units, with 12 fractional bits.
struct Csc {
  int32_t m[3][3];
  int64_t off[3];
};

// Luma coefficients: BT.709 for high definition, BT.601 below it, as CoreVideo picks for a
// buffer that carries no matrix.
struct Matrix {
  double kr, kb;
};
Matrix matrix_for(const Image& m) { return m.h >= 720 || m.w >= 1280 ? Matrix{.2126, .0722} : Matrix{.299, .114}; }

// A Y'CbCr image's levels, as fractions of its largest code (255 or 1023): black and the
// span of Y', the centre and the span of Cb and Cr. Video range puts black at 16 and white at
// 235 (64 and 940 in 10 bits), the chroma between 16 and 240 about 128 (512).
struct Levels {
  double black, y_span, centre, c_span;
};
Levels levels_of(const Image& m) {
  const double top = m.ten() ? 1023 : 255, unit = m.ten() ? 4 : 1;
  if (m.f.full_range) return {0, 1, 128 * unit / top, 1};
  return {16 * unit / top, 219 * unit / top, 128 * unit / top, 224 * unit / top};
}

// One pixel's conversion in floating point, in units: what Csc holds as an affine map.
void convert(const Image& s, const Image& d, const double in[3], double out[3]) {
  double c[3] = {in[0] / 65535, in[1] / 65535, in[2] / 65535};
  if (s.yuv()) {  // the range taken out: Y' 0..1, Cb and Cr -0.5..0.5
    const Levels l = levels_of(s);
    c[0] = (c[0] - l.black) / l.y_span;
    for (int i = 1; i < 3; ++i) c[i] = (c[i] - l.centre) / l.c_span;
  }
  if (s.yuv() && !d.yuv()) {  // to R'G'B' by the source's matrix
    const Matrix k = matrix_for(s);
    const double r = c[0] + 2 * (1 - k.kr) * c[2], b = c[0] + 2 * (1 - k.kb) * c[1];
    const double g = (c[0] - k.kr * r - k.kb * b) / (1 - k.kr - k.kb);
    c[0] = r, c[1] = g, c[2] = b;
  } else if (!s.yuv() && d.yuv()) {  // to Y'CbCr by the destination's
    const Matrix k = matrix_for(d);
    const double y = k.kr * c[0] + (1 - k.kr - k.kb) * c[1] + k.kb * c[2];
    c[1] = (c[2] - y) / (2 * (1 - k.kb)), c[2] = (c[0] - y) / (2 * (1 - k.kr)), c[0] = y;
  }
  // (From Y'CbCr to Y'CbCr the codes keep their meaning: the scaler leaves the matrix alone.)
  if (d.yuv()) {
    const Levels l = levels_of(d);
    c[0] = c[0] * l.y_span + l.black;
    for (int i = 1; i < 3; ++i) c[i] = c[i] * l.c_span + l.centre;
  }
  for (int i = 0; i < 3; ++i) out[i] = c[i] * 65535;
}

Csc csc_for(const Image& s, const Image& d) {
  Csc k{};
  const double zero[3] = {0, 0, 0};
  double base[3];
  convert(s, d, zero, base);
  for (int j = 0; j < 3; ++j) {
    double in[3] = {0, 0, 0}, out[3];
    in[j] = 65535;
    convert(s, d, in, out);
    for (int i = 0; i < 3; ++i) k.m[i][j] = int32_t(std::lround((out[i] - base[i]) / 65535 * 4096));
  }
  for (int i = 0; i < 3; ++i) k.off[i] = std::llround(base[i] * 4096) + 2048;
  return k;
}

inline uint32_t apply(const Csc& k, int i, const uint32_t* in) {
  const int64_t v =
      (int64_t(k.m[i][0]) * in[0] + int64_t(k.m[i][1]) * in[1] + int64_t(k.m[i][2]) * in[2] + k.off[i]) >> 12;
  return uint32_t(std::clamp<int64_t>(v, 0, 65535));
}

// Runs f(ctx, first, last) over the rows [0, n) in parts, on the calling thread and on a few
// threads kept for it in this process. A forked child makes its own: its parent's are not in it.
class Pool {
 public:
  using Fn = void (*)(void*, int, int);

  static void run(int n, Fn f, void* ctx) {
    Pool* p = here();
    if (!p || !p->workers_ || n < 64 || !p->one_job_.try_lock()) {
      f(ctx, 0, n);
      return;
    }
    Job job{f, ctx, n, std::max(8, n / (4 * (p->workers_ + 1))), {0}};
    {
      std::lock_guard<std::mutex> hold(p->m_);
      p->job_ = &job;
      p->acked_ = 0;
      ++p->gen_;
    }
    p->wake_.notify_all();
    work(&job);
    {
      std::unique_lock<std::mutex> hold(p->m_);
      p->finished_.wait(hold, [&] { return p->acked_ == p->workers_; });
      p->job_ = nullptr;
    }
    p->one_job_.unlock();
  }

 private:
  struct Job {
    Fn f;
    void* ctx;
    int n, chunk;
    std::atomic<int> next;
  };

  static void work(Job* j) {
    for (;;) {
      const int first = j->next.fetch_add(1) * j->chunk;
      if (first >= j->n) return;
      j->f(j->ctx, first, std::min(first + j->chunk, j->n));
    }
  }

  static void* main(void* arg) {
    Pool* p = static_cast<Pool*>(arg);
    uint64_t seen = 0;
    for (;;) {
      Job* job;
      {
        std::unique_lock<std::mutex> hold(p->m_);
        p->wake_.wait(hold, [&] { return p->gen_ != seen; });
        seen = p->gen_;
        job = p->job_;
      }
      work(job);
      {
        std::lock_guard<std::mutex> hold(p->m_);
        ++p->acked_;
      }
      p->finished_.notify_all();
    }
    return nullptr;
  }

  static Pool* here() {
    static std::atomic<Pool*> pool{nullptr};
    static std::atomic<int> pid{0};
    static std::mutex making;
    const int me = getpid();
    if (pid.load(std::memory_order_acquire) == me) return pool.load(std::memory_order_acquire);
    // Another thread makes it (or held this lock as the process forked): this copy runs alone.
    if (!making.try_lock()) return nullptr;
    if (pid.load(std::memory_order_acquire) != me) {
      Pool* p = new Pool;
      const int cpus = int(sysconf(_SC_NPROCESSORS_ONLN));
      for (int i = 0; i < std::clamp(cpus / 2 - 1, 0, 3); ++i) {
        pthread_t t;
        if (create_host_thread(&t, nullptr, main, p) != 0) break;
        pthread_detach(t);
        ++p->workers_;
      }
      pool.store(p, std::memory_order_release);
      pid.store(me, std::memory_order_release);
    }
    making.unlock();
    return pool.load(std::memory_order_acquire);
  }

  std::mutex one_job_;
  std::mutex m_;
  std::condition_variable wake_, finished_;
  Job* job_ = nullptr;
  uint64_t gen_ = 0;
  int acked_ = 0, workers_ = 0;
};

// Where one destination plane reads a source plane: the source position (16.16, texel centres
// on whole numbers) under the plane's first texel, and its steps along a row and down a column.
struct Walk {
  int64_t x0, y0, dxx, dxy, dyx, dyy;
};

// One destination plane's copy.
struct PlaneCopy {
  const Image* s;
  const Image* d;
  const Csc* k;
  int plane;       // of the destination
  bool over;       // laid over the destination's pixels (RGB)
  int x0, x1, y0;  // its texels [x0, x1) of rows y0 + row
  Walk walk[2];    // in the source's planes (one for an RGB source)
  bool read[2];    // which source planes it reads

  // Y'CbCr to RGB without a quarter turn (in particular, a detached video
  // layer). Each source plane stays on one sample row across the output row.
  // Choose the depth once, and keep the walks and layouts local to the loop.
  template <bool ten>
  void yuv_to_rgb(int first, int last) const {
    const Plane luma = s->pl[0], chroma = s->pl[1], out = d->pl[0];
    const Walk y = walk[0], uv = walk[1];
    const Format dst = d->f;
    const Csc matrix = *k;
    static constexpr int at[2] = {0, 1};
    for (int row = first; row < last; ++row) {
      uint8_t* q = out.p + uint64_t(y0 + row) * out.stride + 4 * x0;
      int64_t lx = y.x0 + y.dyx * row, cx = uv.x0 + uv.dyx * row;
      const int32_t ly = int32_t(y.y0 + y.dyy * row), cy = int32_t(uv.y0 + uv.dyy * row);
      for (int x = x0; x < x1; ++x, q += 4) {
        uint32_t in[3];
        sample(luma, int32_t(lx), ly, at, 1, ten, in);
        sample(chroma, int32_t(cx), cy, at, 2, ten, in + 1);
        lx += y.dxx, cx += uv.dxx;
        q[dst.r] = code8(apply(matrix, 0, in));
        q[dst.g] = code8(apply(matrix, 1, in));
        q[dst.b] = code8(apply(matrix, 2, in));
        q[dst.a] = 255;  // Y'CbCr is opaque, even when laid over another layer.
      }
    }
  }
};

// Between two 420v surfaces or two 420f surfaces the colour matrix is the identity.
// Each plane reads only its counterpart, with the same sampling and rounding as copy_rows.
template <int plane>
void copy_yuv8_rows(void* ctx, int first, int last) {
  const PlaneCopy& c = *static_cast<const PlaneCopy*>(ctx);
  const Plane& src = c.s->pl[plane];
  const Plane& dst = c.d->pl[plane];
  const Walk& w = c.walk[plane];
  constexpr int n = plane + 1;  // one luma code or a Cb, Cr pair
  static constexpr int at[2] = {0, 1};
  for (int row = first; row < last; ++row) {
    uint8_t* line = dst.p + uint64_t(c.y0 + row) * dst.stride;
    int64_t px = w.x0 + w.dyx * row, py = w.y0 + w.dyy * row;
    for (int x = c.x0; x < c.x1; ++x, px += w.dxx, py += w.dxy) {
      uint32_t in[n];
      sample(src, int32_t(px), int32_t(py), at, n, false, in);
      for (int i = 0; i < n; ++i) line[n * x + i] = code8(in[i]);
    }
  }
}

struct Tap {
  int lo, hi;
  uint32_t weight;
};

std::vector<Tap> taps(int64_t pos, int64_t step, int count, int size) {
  std::vector<Tap> result;
  result.reserve(count);
  for (int i = 0; i < count; ++i, pos += step) {
    const int at = int(pos >> 16);
    result.push_back({std::clamp(at, 0, size - 1), std::clamp(at + 1, 0, size - 1), uint32_t(pos >> 8) & 255});
  }
  return result;
}

struct YuvEnlargement {
  const PlaneCopy& plane;
  std::vector<Tap> x, y;
};

template <int channels, bool turn>
void enlarge_yuv8_rows(void* ctx, int first, int last) {
  const auto& job = *static_cast<const YuvEnlargement*>(ctx);
  const PlaneCopy& c = job.plane;
  const Plane& src = c.s->pl[c.plane];
  const Plane& dst = c.d->pl[c.plane];
  // Work in source orientation so sample()'s horizontal rounding always
  // precedes the vertical blend. The pool divides up destination rows.
  const int x0 = turn ? first : 0, x1 = turn ? last : int(job.x.size());
  const int y0 = turn ? 0 : first, y1 = turn ? int(job.y.size()) : last;
  constexpr int tile = 32;
  for (int base = x0; base < x1; base += tile) {
    const int n = std::min(tile, x1 - base);
    // Adjacent source rows occupy opposite slots. Enlarging an image can
    // reuse both horizontally filtered rows for several output lines.
    uint16_t cache[2][tile * channels];
    int tag[2] = {-1, -1};
    auto line = [&](int sy) {
      const int slot = sy & 1;
      if (tag[slot] != sy) {
        const uint8_t* row = src.p + sy * src.stride;
        for (int j = 0; j < n; ++j) {
          const Tap& x = job.x[base + j];
          for (int i = 0; i < channels; ++i) {
            const uint32_t a = unit8(row[x.lo * channels + i]), b = unit8(row[x.hi * channels + i]);
            cache[slot][j * channels + i] = (a * (256 - x.weight) + b * x.weight) >> 8;
          }
        }
        tag[slot] = sy;
      }
      return cache[slot];
    };
    // A turn makes these columns in the destination. Write several at once
    // to avoid a full stride between every pair of byte stores.
    constexpr int group = turn ? 8 : 1;
    for (int y = y0; y < y1; y += group) {
      uint8_t column[group][tile * channels];
      const int count = std::min(group, y1 - y);
      for (int k = 0; k < count; ++k) {
        const Tap& t = job.y[y + k];
        const uint16_t* a = line(t.lo);
        const uint16_t* b = line(t.hi);
        uint8_t* out = turn ? column[k] : dst.p + (c.y0 + y) * dst.stride + (c.x0 + base) * channels;
        for (int i = 0; i < n * channels; ++i)
          out[i] = code8((a[i] * (256 - t.weight) + b[i] * t.weight) >> 8);
      }
      if (turn) {
        for (int x = 0; x < n; ++x) {
          uint8_t* dstrow = dst.p + (c.y0 + base + x) * dst.stride + (c.x0 + y) * channels;
          for (int k = 0; k < count; ++k)
            memcpy(dstrow + k * channels, column[k] + x * channels, channels);
        }
      }
    }
  }
}

bool try_copy_or_enlarge_yuv8(const PlaneCopy& c, int rows, bool turn) {
  const Plane& src = c.s->pl[c.plane];
  const Plane& dst = c.d->pl[c.plane];
  const Walk& w = c.walk[c.plane];
  const int width = c.x1 - c.x0;
  constexpr int one = 1 << 16;
  if (w.dxx == one && w.dyy == one && !((w.x0 | w.y0) & (one - 1)) &&
      w.x0 >= 0 && w.y0 >= 0 && (w.x0 >> 16) + width <= src.w && (w.y0 >> 16) + rows <= src.h) {
    for (int y = 0; y < rows; ++y)
      memcpy(dst.p + (c.y0 + y) * dst.stride + c.x0 * dst.bpe,
             src.p + ((w.y0 >> 16) + y) * src.stride + (w.x0 >> 16) * src.bpe, width * src.bpe);
    return true;
  }
  // Cache filtered rows for enlargement along the source vertical axis.
  // A quarter turn advances along that axis across a destination row.
  const int64_t step = turn ? w.dxy : w.dyy;
  if (std::abs(step) >= one) return false;
  YuvEnlargement job{c, taps(w.x0, turn ? w.dyx : w.dxx, turn ? rows : width, src.w),
                     taps(w.y0, step, turn ? width : rows, src.h)};
  auto fn = turn ? (c.plane ? enlarge_yuv8_rows<2, true> : enlarge_yuv8_rows<1, true>)
                 : (c.plane ? enlarge_yuv8_rows<2, false> : enlarge_yuv8_rows<1, false>);
  Pool::run(rows, fn, &job);
  return true;
}

void copy_rows(void* ctx, int first, int last) {
  const PlaneCopy& c = *static_cast<const PlaneCopy*>(ctx);
  const Image& s = *c.s;
  const Image& d = *c.d;
  const Csc& k = *c.k;
  if (s.yuv() && !d.yuv() && !c.walk[0].dxy && !c.walk[1].dxy) {
    if (s.ten()) c.yuv_to_rgb<true>(first, last);
    else c.yuv_to_rgb<false>(first, last);
    return;
  }
  const Plane& out = d.pl[c.plane];
  static constexpr int kYuvAt[2] = {0, 1};
  const int rgb_at[4] = {s.f.r, s.f.g, s.f.b, s.f.a};
  const int d_at[4] = {d.f.r, d.f.g, d.f.b, d.f.a};
  for (int row = first; row < last; ++row) {
    uint8_t* line = out.p + uint64_t(c.y0 + row) * out.stride;
    int64_t px[2], py[2];
    for (int i = 0; i < 2; ++i)
      px[i] = c.walk[i].x0 + c.walk[i].dyx * row, py[i] = c.walk[i].y0 + c.walk[i].dyy * row;
    for (int x = c.x0; x < c.x1; ++x) {
      uint32_t in[4] = {0, 32768, 32768, 65535};
      if (s.yuv()) {
        if (c.read[0]) sample(s.pl[0], int32_t(px[0]), int32_t(py[0]), kYuvAt, 1, s.ten(), in);
        if (c.read[1]) sample(s.pl[1], int32_t(px[1]), int32_t(py[1]), kYuvAt, 2, s.ten(), in + 1);
      } else {
        sample(s.pl[0], int32_t(px[0]), int32_t(py[0]), rgb_at, 4, false, in);
      }
      for (int i = 0; i < 2; ++i) px[i] += c.walk[i].dxx, py[i] += c.walk[i].dxy;
      uint8_t* q = line + uint64_t(x) * out.bpe;
      // The layer over a video may be clear over most of the picture. Transparent
      // black leaves all four bytes alone, and an opaque sample replaces them.
      if (c.over && in[3] != 65535) {
        if (!(in[0] | in[1] | in[2] | in[3])) continue;
        const uint32_t keep = 65535 - in[3];
        for (int i = 0; i < 3; ++i)
          q[d_at[i]] = code8(std::min<uint32_t>(65535, apply(k, i, in) + (unit8(q[d_at[i]]) * keep + 32767) / 65535));
        q[d_at[3]] = code8(std::min<uint32_t>(65535, in[3] + (unit8(q[d_at[3]]) * keep + 32767) / 65535));
      } else if (!d.yuv()) {
        q[d_at[0]] = code8(apply(k, 0, in));
        q[d_at[1]] = code8(apply(k, 1, in));
        q[d_at[2]] = code8(apply(k, 2, in));
        q[d_at[3]] = code8(in[3]);
      } else if (c.plane == 0) {
        const uint32_t v = apply(k, 0, in);
        if (d.ten()) {
          const uint16_t w = code10(v);
          memcpy(q, &w, 2);
        } else {
          q[0] = code8(v);
        }
      } else {
        const uint32_t cb = apply(k, 1, in), cr = apply(k, 2, in);
        if (d.ten()) {
          const uint16_t w[2] = {code10(cb), code10(cr)};
          memcpy(q, w, 4);
        } else {
          q[0] = code8(cb), q[1] = code8(cr);
        }
      }
    }
  }
}

}  // namespace

void copy(const iosurface::Props& sp, const uint8_t* sbase, Rect from, const iosurface::Props& dp, uint8_t* dbase,
          Box to, uint32_t transform, bool over) {
  const Image s = image_of(sp, sbase), d = image_of(dp, dbase);
  const Csc k = csc_for(s, d);
  // The source point (in the source's luma or only plane's pixels) under the destination's
  // point (X, Y): its place in the destination rectangle (0..1 each way), the transform undone,
  // in the source rectangle. Affine, so three points give it.
  auto src_at = [&](double X, double Y, double* sx, double* sy) {
    double u = (X - to.x) / to.w, v = (Y - to.y) / to.h;
    if (transform & kTurn) {  // a quarter turn clockwise took (a, b) to (1 - b, a); it came last
      const double a = v, b = 1 - u;
      u = a, v = b;
    }
    if (transform & kMirrorX) u = 1 - u;
    if (transform & kMirrorY) v = 1 - v;
    *sx = from.x + u * from.w, *sy = from.y + v * from.h;
  };
  double ox, oy, ax, ay, bx, by;
  src_at(0, 0, &ox, &oy);
  src_at(1, 0, &ax, &ay);
  src_at(0, 1, &bx, &by);
  ax -= ox, ay -= oy, bx -= ox, by -= oy;

  for (int dpl = 0; dpl < (d.yuv() ? 2 : 1); ++dpl) {
    const Plane& out = d.pl[dpl];
    // The destination's luma pixels one texel of this plane stands for, each way.
    const double ex = double(d.w) / out.w, ey = double(d.h) / out.h;
    PlaneCopy c{&s, &d, &k, dpl, over && !d.yuv(), 0, 0, 0, {}, {false, false}};
    c.x0 = int(to.x / ex), c.y0 = int(to.y / ey);
    c.x1 = std::min(out.w, int(std::ceil((to.x + to.w) / ex)));
    const int y1 = std::min(out.h, int(std::ceil((to.y + to.h) / ey)));
    if (c.x1 <= c.x0 || y1 <= c.y0) continue;
    // The source planes this plane's outputs read.
    const int lo = d.yuv() ? (dpl ? 1 : 0) : 0, hi = d.yuv() ? (dpl ? 2 : 0) : 2;
    bool need[3] = {false, false, false};
    for (int i = lo; i <= hi; ++i)
      for (int j = 0; j < 3; ++j) need[j] = need[j] || k.m[i][j] != 0;
    c.read[0] = !s.yuv() || need[0];
    c.read[1] = s.yuv() && (need[1] || need[2]);
    for (int spl = 0; spl < (s.yuv() ? 2 : 1); ++spl) {
      const double rx = double(s.pl[spl].w) / s.w, ry = double(s.pl[spl].h) / s.h;
      // Destination texel (i, j)'s centre is the destination's luma point ((i + .5) ex, (j + .5) ey).
      const double X = (c.x0 + .5) * ex, Y = (c.y0 + .5) * ey;
      const double sx = (ox + X * ax + Y * bx) * rx - .5, sy = (oy + X * ay + Y * by) * ry - .5;
      auto fixed = [](double v) { return int64_t(std::llround(v * 65536)); };
      c.walk[spl] = {fixed(sx), fixed(sy), fixed(ex * ax * rx), fixed(ex * ay * ry), fixed(ey * bx * rx),
                     fixed(ey * by * ry)};
    }
    Pool::Fn rows = copy_rows;
    if (s.f.kind == Kind::kYuv8 && sp.pixel_format == dp.pixel_format) {
      if (sbase != dbase && try_copy_or_enlarge_yuv8(c, y1 - c.y0, transform & kTurn)) continue;
      rows = dpl ? copy_yuv8_rows<1> : copy_yuv8_rows<0>;
    }
    Pool::run(y1 - c.y0, rows, &c);
  }
}

namespace {

// A surface held for the copy: its layout, and its pixels in this process.
struct Held {
  uint32_t id = 0;
  iosurface::Props p{};
  uint8_t* base = nullptr;
  bool held = false;
  ~Held() {
    if (held) iosurface::unhold(id);
  }
  bool take(uint32_t surface) {
    void* b;
    if (!iosurface::hold(surface, &p, &b)) return false;
    id = surface, base = static_cast<uint8_t*>(b), held = true;
    return true;
  }
};

uint64_t now_us() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return uint64_t(ts.tv_sec) * 1000000 + uint64_t(ts.tv_nsec) / 1000;
}

int32_t transfer(const std::string& in) {
  if (in.size() < kRequestSize) {
    ILOG(kMissing, "scaler: refused pid %d reason request-size bytes %zu -> %#x", getpid(), in.size(),
         static_cast<uint32_t>(kIOReturnBadArgument));
    return kIOReturnBadArgument;
  }
  auto u32 = [&](size_t o) {
    uint32_t v;
    memcpy(&v, in.data() + o, 4);
    return v;
  };
  auto u64 = [&](size_t o) {
    uint64_t v;
    memcpy(&v, in.data() + o, 8);
    return v;
  };
  Held s, d;
  if (!s.take(u32(kSrcId)) || !d.take(u32(kDstId))) {
    ILOG(kMissing, "scaler: refused pid %d reason surface src %u held %u dst %u held %u -> %#x", getpid(),
         u32(kSrcId), unsigned(s.held), u32(kDstId), unsigned(d.held), static_cast<uint32_t>(kIOReturnNotFound));
    return kIOReturnNotFound;
  }
  const uint32_t transform = u64(kOptions) & 0x1f;
  if (!knows(s.p) || !knows(d.p) || (transform & ~(kMirrorX | kMirrorY | kTurn))) {
    // Not done: a caller that can falls back to its own copy.
    ILOG(kMissing, "scaler: transfer %u (%s) -> %u (%s) transform %#x: unsupported pid %d src-known %u dst-known %u -> %#x",
         s.id, code(s.p.pixel_format).s, d.id, code(d.p.pixel_format).s, transform, getpid(), unsigned(knows(s.p)),
         unsigned(knows(d.p)), static_cast<uint32_t>(kIOReturnUnsupported));
    return kIOReturnUnsupported;
  }
  Rect from{float(u64(kSrcRect)) / 65536, float(u64(kSrcRect + 8)) / 65536, float(u64(kSrcRect + 16)) / 65536,
            float(u64(kSrcRect + 24)) / 65536};
  if (from.w <= 0 || from.h <= 0) from = {0, 0, float(s.p.width), float(s.p.height)};
  if (from.x < 0 || from.y < 0 || from.x + from.w > s.p.width + .5f || from.y + from.h > s.p.height + .5f) {
    ILOG(kMissing, "scaler: refused pid %d reason source-rect surface %u %llux%llu %s [%g %g %g %g] -> %#x",
         getpid(), s.id, static_cast<unsigned long long>(s.p.width), static_cast<unsigned long long>(s.p.height),
         code(s.p.pixel_format).s, from.x, from.y, from.w, from.h, static_cast<uint32_t>(kIOReturnBadArgument));
    return kIOReturnBadArgument;
  }
  Box to{u32(kDstRect), u32(kDstRect + 4), u32(kDstRect + 8), u32(kDstRect + 12)};
  if (!to.w || !to.h) to = {0, 0, uint32_t(d.p.width), uint32_t(d.p.height)};
  if (to.x >= d.p.width || to.y >= d.p.height) {
    ILOG(kMissing, "scaler: refused pid %d reason destination-rect surface %u %llux%llu %s [%u %u %u %u] -> %#x",
         getpid(), d.id, static_cast<unsigned long long>(d.p.width), static_cast<unsigned long long>(d.p.height),
         code(d.p.pixel_format).s, to.x, to.y, to.w, to.h, static_cast<uint32_t>(kIOReturnBadArgument));
    return kIOReturnBadArgument;
  }
  to.w = std::min<uint32_t>(to.w, uint32_t(d.p.width) - to.x);
  to.h = std::min<uint32_t>(to.h, uint32_t(d.p.height) - to.y);

  const uint64_t t0 = log_on(Log::kMissing) ? now_us() : 0;
  iosurface::cpu_reads(s.id);
  iosurface::cpu_writes(d.id);
  copy(s.p, s.base, from, d.p, d.base, to, transform);
  ILOG(kMissing, "scaler: %ux%u %s [%g %g %g %g] -> %ux%u %s [%u %u %u %u] transform %u: %llu us",
       unsigned(s.p.width), unsigned(s.p.height), code(s.p.pixel_format).s, from.x, from.y, from.w, from.h,
       unsigned(d.p.width), unsigned(d.p.height), code(d.p.pixel_format).s, to.x, to.y, to.w, to.h, transform,
       static_cast<unsigned long long>(now_us() - t0));
  return 0;
}

}  // namespace

int32_t method(uint32_t selector, const std::string& in) {
  switch (selector) {
    case 1:  // transfer
      return transfer(in);
    default:
      // The rest (settings, filter coefficients, histograms) change nothing a copy here does:
      // accepted.
      return 0;
  }
}

}  // namespace idroid::scaler
