// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of the scaler's copy (kernel/scaler.cpp): the layouts it takes, the levels of
// 8- and 10-bit Y'CbCr in video and full range, scaling, the Transform option's turn and
// mirrors, and laying one picture over another.
//   scripts/test-host.sh
#include <pthread.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "../../kernel/iosurface.h"
#include "../../kernel/scaler.h"

// The rest of the kernel is not part of this unit: the copy needs no surface of the
// table's, and its rows' threads are plain ones here.
namespace idroid {
int create_host_thread(pthread_t* t, const pthread_attr_t* attr, void* (*main)(void*), void* arg) {
  return pthread_create(t, attr, main, arg);
}
namespace iosurface {
bool hold(uint32_t, Props*, void**) { return false; }
void unhold(uint32_t) {}
void cpu_reads(uint32_t) {}
void cpu_writes(uint32_t) {}
}  // namespace iosurface
}  // namespace idroid

using namespace idroid;

namespace {

int failures;

void expect(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok  " : "FAIL", what);
  if (!ok) ++failures;
}

constexpr uint32_t kBGRA = 0x42475241, k420v = 0x34323076, k420f = 0x34323066, kX420 = 0x78343230,
                   kXf20 = 0x78663230;

// A linear surface's layout, as IOSurface lays one out: rows 64-byte aligned, the chroma
// plane after the luma one.
iosurface::Props bgra(uint64_t w, uint64_t h) {
  iosurface::Props p{};
  p.width = w, p.height = h, p.pixel_format = kBGRA;
  p.bytes_per_element = 4, p.element_width = 1, p.element_height = 1;
  p.bytes_per_row = (w * 4 + 63) / 64 * 64;
  p.alloc_size = p.bytes_per_row * h;
  return p;
}

// A BGRA surface with extended pixels around it (as #1310 lays out a 640x360 one): its
// pixel (0, 0) is IOSurfaceOffset into the allocation, 64 rows and 64 pixels in.
iosurface::Props bordered() {
  iosurface::Props p = bgra(640, 360);
  p.bytes_per_row = 3072;
  p.offset = 0x30100;
  p.alloc_size = 0x16e040;
  return p;
}

iosurface::Props yuv(uint64_t w, uint64_t h, uint32_t format) {
  const bool ten = format == kX420 || format == kXf20;
  iosurface::Props p{};
  p.width = w, p.height = h, p.pixel_format = format, p.plane_count = 2;
  const uint16_t unit = ten ? 2 : 1;
  const uint64_t luma = (w * unit + 63) / 64 * 64, chroma = ((w + 1) / 2 * 2 * unit + 63) / 64 * 64;
  p.planes[0] = {w, h, 0, luma, luma * h, unit, 1, 1};
  p.planes[1] = {(w + 1) / 2, (h + 1) / 2, luma * h, chroma, chroma * ((h + 1) / 2), uint16_t(2 * unit), 1, 1};
  p.bytes_per_row = luma, p.bytes_per_element = unit, p.element_width = 1, p.element_height = 1;
  p.alloc_size = luma * h + chroma * ((h + 1) / 2);
  return p;
}

// Fills a Y'CbCr surface with one colour: codes of 8 bits, or of 10 in a word's high bits.
void fill_yuv(const iosurface::Props& p, std::vector<uint8_t>& m, uint32_t y, uint32_t cb, uint32_t cr) {
  const bool ten = p.planes[0].bytes_per_element == 2;
  for (uint64_t r = 0; r < p.planes[0].height; ++r)
    for (uint64_t x = 0; x < p.planes[0].width; ++x) {
      uint8_t* q = m.data() + p.planes[0].offset + r * p.planes[0].bytes_per_row + x * (ten ? 2 : 1);
      if (ten) {
        const uint16_t v = uint16_t(y << 6);
        memcpy(q, &v, 2);
      } else {
        *q = uint8_t(y);
      }
    }
  for (uint64_t r = 0; r < p.planes[1].height; ++r)
    for (uint64_t x = 0; x < p.planes[1].width; ++x) {
      uint8_t* q = m.data() + p.planes[1].offset + r * p.planes[1].bytes_per_row + x * (ten ? 4 : 2);
      if (ten) {
        const uint16_t v[2] = {uint16_t(cb << 6), uint16_t(cr << 6)};
        memcpy(q, v, 4);
      } else {
        q[0] = uint8_t(cb), q[1] = uint8_t(cr);
      }
    }
}

// The BGRA pixel at (x, y), as R, G, B, A.
void rgba_at(const iosurface::Props& p, const std::vector<uint8_t>& m, uint64_t x, uint64_t y, int out[4]) {
  const uint8_t* q = m.data() + p.offset + y * p.bytes_per_row + x * 4;
  out[0] = q[2], out[1] = q[1], out[2] = q[0], out[3] = q[3];
}

bool near(const int got[4], int r, int g, int b, int tolerance = 1) {
  return abs(got[0] - r) <= tolerance && abs(got[1] - g) <= tolerance && abs(got[2] - b) <= tolerance;
}

// One Y'CbCr colour of `format` to BGRA: the pixel at the middle of the copy.
bool converts(uint32_t format, uint32_t y, uint32_t cb, uint32_t cr, int r, int g, int b) {
  const iosurface::Props s = yuv(64, 32, format), d = bgra(64, 32);
  std::vector<uint8_t> sm(s.alloc_size), dm(d.alloc_size);
  fill_yuv(s, sm, y, cb, cr);
  scaler::copy(s, sm.data(), {0, 0, 64, 32}, d, dm.data(), {0, 0, 64, 32}, 0);
  int px[4];
  rgba_at(d, dm, 32, 16, px);
  if (!near(px, r, g, b)) printf("     got %d %d %d, want %d %d %d\n", px[0], px[1], px[2], r, g, b);
  return near(px, r, g, b) && px[3] == 255;
}

}  // namespace

int main() {
  // Layouts: linear ones are taken, any other refused before a pixel is touched.
  expect(scaler::knows(bgra(64, 32)), "knows a linear BGRA surface");
  expect(scaler::knows(yuv(65, 33, k420v)), "knows a linear 420v surface of odd size");
  expect(scaler::knows(yuv(64, 32, kX420)), "knows a linear x420 surface");
  {
    iosurface::Props p = yuv(64, 32, k420v);
    p.plane_count = 0;
    expect(!scaler::knows(p), "refuses 420v without its planes");
    p = yuv(64, 32, k420v);
    p.planes[1].bytes_per_element = 1;
    expect(!scaler::knows(p), "refuses a chroma plane of one byte an element");
    p = yuv(64, 32, k420v);
    p.planes[0].element_width = 2;
    expect(!scaler::knows(p), "refuses elements of more than one pixel");
    p = yuv(64, 32, k420v);
    p.planes[1].bytes_per_row = 32;
    expect(!scaler::knows(p), "refuses rows shorter than the plane's width");
    p = yuv(64, 32, k420v);
    p.alloc_size -= 1;
    expect(!scaler::knows(p), "refuses a plane that runs past the allocation");
    p = bgra(64, 32);
    p.bytes_per_element = 8;
    expect(!scaler::knows(p), "refuses BGRA of 8 bytes an element");
    p = bgra(64, 32);
    p.pixel_format = 0x4c303038;  // 'L008'
    expect(!scaler::knows(p), "refuses a format it does not convert");
  }

  // A surface whose visible pixels start at IOSurfaceOffset: a copy out of it reads them, not
  // the border before them, and one into it writes them and leaves the border as it was.
  {
    const iosurface::Props e = bordered();
    expect(scaler::knows(e), "knows BGRA with IOSurfaceOffset");
    iosurface::Props past = e;
    past.offset = past.alloc_size - past.bytes_per_row;
    expect(!scaler::knows(past), "refuses BGRA whose rows run past the allocation from its offset");
    const auto visible = [&e](size_t i) {
      if (i < e.offset) return false;
      const uint64_t at = i - e.offset;
      return at / e.bytes_per_row < e.height && at % e.bytes_per_row < e.width * 4;
    };
    std::vector<uint8_t> em(e.alloc_size);
    for (size_t i = 0; i < em.size(); i += 4) {
      const bool v = visible(i);  // visible red, border green
      em[i] = 0, em[i + 1] = v ? 0 : 255, em[i + 2] = v ? 255 : 0, em[i + 3] = 255;
    }
    const iosurface::Props a = bgra(640, 360);
    std::vector<uint8_t> am(a.alloc_size);
    scaler::copy(e, em.data(), {0, 0, 640, 360}, a, am.data(), {0, 0, 640, 360}, 0);
    int px[4], corner[4];
    rgba_at(a, am, 0, 0, corner);
    rgba_at(a, am, 639, 359, px);
    expect(near(corner, 255, 0, 0) && near(px, 255, 0, 0), "a copy out of it reads its visible pixels");
    for (size_t i = 0; i < am.size(); i += 4) am[i] = 255, am[i + 1] = 0, am[i + 2] = 0, am[i + 3] = 255;  // blue
    std::fill(em.begin(), em.end(), 0xab);
    scaler::copy(a, am.data(), {0, 0, 640, 360}, e, em.data(), {0, 0, 640, 360}, 0);
    bool border = true, shown = true;
    for (size_t i = 0; i < em.size(); ++i)
      if (!visible(i))
        border = border && em[i] == 0xab;
      else if (i % 4 == 0)
        shown = shown && em[i] == 255 && em[i + 1] == 0 && em[i + 2] == 0;
    expect(shown, "a copy into it writes all its visible pixels");
    expect(border, "a copy into it leaves the border as it was");
  }

  // A plane that declares more than 4:2:0 gives it (a chroma plane twice as wide as its rows
  // hold) is taken at the size knows() checked: a copy into it keeps to its rows and to the
  // allocation, and one out of it reads the colour written.
  {
    iosurface::Props y = yuv(64, 32, k420v);
    y.planes[1].width = 64;
    expect(scaler::knows(y), "knows 420v whose chroma plane declares more than it needs");
    constexpr size_t kGuard = 256;
    std::vector<uint8_t> ym(y.alloc_size + kGuard, 0xab);
    const iosurface::Props a = bgra(64, 32);
    std::vector<uint8_t> am(a.alloc_size), bm(a.alloc_size);
    for (uint64_t r = 0; r < 32; ++r)
      for (uint64_t x = 0; x < 64; ++x) {
        uint8_t* q = am.data() + r * a.bytes_per_row + x * 4;
        q[0] = 60, q[1] = 120, q[2] = 200, q[3] = 255;
      }
    scaler::copy(a, am.data(), {0, 0, 64, 32}, y, ym.data(), {0, 0, 64, 32}, 0);
    bool kept = true;
    for (size_t i = y.alloc_size; i < ym.size(); ++i) kept = kept && ym[i] == 0xab;
    expect(kept, "a copy into it writes nothing past the allocation");
    scaler::copy(y, ym.data(), {0, 0, 64, 32}, a, bm.data(), {0, 0, 64, 32}, 0);
    int px[4];
    rgba_at(a, bm, 40, 20, px);
    expect(near(px, 200, 120, 60, 2), "its rows keep the colour written (no row overlaps the next)");
  }

  // Scale a 4x4 picture down to 2x2 and transpose it (mirror then turn). Each output
  // code averages four inputs. Only the inset and its one chroma pair change.
  for (uint32_t format : {k420v, k420f}) {
    const iosurface::Props s = yuv(4, 4, format), d = yuv(6, 6, format);
    std::vector<uint8_t> sm(s.alloc_size), dm(d.alloc_size, 0xab), want = dm;
    for (int y = 0; y < 4; ++y)
      for (int x = 0; x < 4; ++x) sm[y * s.planes[0].bytes_per_row + x] = uint8_t((4 * y + x) * 8);
    for (int y = 0; y < 2; ++y)
      for (int x = 0; x < 2; ++x) {
        uint8_t* q = sm.data() + s.planes[1].offset + y * s.planes[1].bytes_per_row + 2 * x;
        q[0] = uint8_t(40 + 8 * x), q[1] = uint8_t(180 + 8 * y);
      }
    const uint64_t stride = d.planes[0].bytes_per_row;
    want[2 * stride + 2] = 20, want[2 * stride + 3] = 84;
    want[3 * stride + 2] = 36, want[3 * stride + 3] = 100;
    const uint64_t uv = d.planes[1].offset + d.planes[1].bytes_per_row + 2;
    want[uv] = 44, want[uv + 1] = 184;
    scaler::copy(s, sm.data(), {0, 0, 4, 4}, d, dm.data(), {2, 2, 2, 2}, scaler::kMirrorY | scaler::kTurn);
    expect(dm == want, format == k420v ? "420v scales into the inset" : "420f scales into the inset");
  }
  // Both are 8-bit 4:2:0, but a change of range still needs the colour conversion.
  {
    const iosurface::Props s = yuv(4, 4, k420v), d = yuv(4, 4, k420f);
    std::vector<uint8_t> sm(s.alloc_size), dm(d.alloc_size, 0xab);
    fill_yuv(s, sm, 16, 128, 128);
    scaler::copy(s, sm.data(), {0, 0, 4, 4}, d, dm.data(), {0, 0, 4, 4}, 0);
    expect(dm[0] == 0, "420v black still converts to 420f black");
  }

  // Camera preview scales and turns NV12, while recording also copies it without a turn.
  for (uint32_t fmt : {k420v, k420f}) {
    const auto s = yuv(4, 4, fmt), d = yuv(8, 8, fmt);
    std::vector<uint8_t> sm(s.alloc_size), dm(d.alloc_size, 0xab), copy(d.alloc_size, 0xcd);
    for (int y = 0; y < 4; ++y)
      for (int x = 0; x < 4; ++x)
        sm[y * s.bytes_per_row + x] = 16 + 16 * x + 32 * y;
    for (int i = 0; i < 4; ++i) {
      uint8_t* uv = sm.data() + s.planes[1].offset + (i / 2) * s.planes[1].bytes_per_row + 2 * (i % 2);
      uv[0] = 32 + 32 * i;
      uv[1] = 192 - 16 * i;
    }
    scaler::copy(s, sm.data(), {0, 0, 4, 4}, d, dm.data(), {0, 0, 8, 8}, scaler::kTurn);
    expect(dm[0] == 112 && dm[7 * d.bytes_per_row + 7] == 64 && dm[3 * d.bytes_per_row + 2] == 108,
           "turned NV12 clamps the edges and interpolates luma");
    const auto uv = d.planes[1].offset + 2 * d.planes[1].bytes_per_row + 2;
    expect(dm[uv] == 104 && dm[uv + 1] == 156, "turned NV12 interpolates each chroma channel");
    scaler::copy(d, dm.data(), {0, 0, 8, 8}, d, copy.data(), {0, 0, 8, 8}, 0);
    bool kept = true;
    for (int i = 0; i < 2; ++i) {
      const auto& pl = d.planes[i];
      for (uint64_t row = 0; row < pl.height; ++row) {
        const auto at = pl.offset + row * pl.bytes_per_row;
        kept = kept && !memcmp(&copy[at], &dm[at], 8) && copy[at + 8] == 0xcd;
      }
    }
    expect(kept, "NV12 copy takes both planes and leaves row padding alone");
    scaler::copy(s, sm.data(), {0, 0, 4, 4}, d, dm.data(), {0, 0, 8, 8}, 0);
    expect(dm[3 * d.bytes_per_row + 2] == 68 && dm[uv] == 88 && dm[uv + 1] == 164,
           "NV12 enlargement interpolates both planes without a turn");
  }

  // At 3x each source texel centre still lands exactly on a destination centre.
  {
    const auto s = yuv(64, 66, k420v), d = yuv(198, 64, k420v);
    std::vector<uint8_t> src(s.alloc_size), turned(d.alloc_size), back(s.alloc_size);
    for (size_t i = 0; i < src.size(); ++i) src[i] = uint8_t(i % 64 + i / 64);
    scaler::copy(s, src.data(), {0, 0, 64, 66}, d, turned.data(), {0, 0, 198, 64}, scaler::kTurn);
    scaler::copy(d, turned.data(), {0, 0, 198, 64}, s, back.data(), {0, 0, 64, 66},
                 scaler::kTurn | scaler::kMirrorX | scaler::kMirrorY);
    expect(src == back, "turned NV12 enlargement keeps the centres of both planes across partial tiles");
  }

  // The levels: black, white and neutral grey in each range and depth, and a colour by
  // BT.601 (below 720 lines, as these surfaces are).
  expect(converts(k420v, 16, 128, 128, 0, 0, 0), "420v black is black");
  expect(converts(k420v, 235, 128, 128, 255, 255, 255), "420v white is white");
  expect(converts(k420v, 126, 128, 128, 128, 128, 128), "420v grey is neutral");
  expect(converts(k420f, 0, 128, 128, 0, 0, 0), "420f black is black");
  expect(converts(k420f, 255, 128, 128, 255, 255, 255), "420f white is white");
  expect(converts(kX420, 64, 512, 512, 0, 0, 0), "x420 black (64) is black");
  expect(converts(kX420, 940, 512, 512, 255, 255, 255), "x420 white (940) is white");
  expect(converts(kX420, 502, 512, 512, 128, 128, 128), "x420 grey is neutral");
  expect(converts(kXf20, 1023, 512, 512, 255, 255, 255), "xf20 white is white");
  expect(converts(k420v, 126, 128, 200, 243, 70, 128), "420v Cr+72 by BT.601");
  expect(converts(k420v, 126, 200, 128, 128, 100, 255), "420v Cb+72 by BT.601");

  // A video layer placed over an inset. Scale each 2x2 block to one pixel:
  // Cr+72 and Cb+72 on the first row, black and white below. Mirror it.
  for (uint32_t format : {k420v, kX420}) {
    const iosurface::Props s = yuv(4, 4, format), d = bgra(6, 4);
    std::vector<uint8_t> sm(s.alloc_size), dm(d.alloc_size, 0xab);
    const int bytes = s.planes[0].bytes_per_element;
    auto set = [bytes](uint8_t* q, uint8_t code) {
      if (bytes == 1) q[0] = code;
      else q[0] = 0, q[1] = code;  // Four times the 8-bit level, in the high ten bits.
    };
    for (int y = 0; y < 4; ++y)
      for (int x = 0; x < 4; ++x)
        set(sm.data() + y * s.planes[0].bytes_per_row + x * bytes, y < 2 ? 126 : (x < 2 ? 16 : 235));
    for (int y = 0; y < 2; ++y)
      for (int x = 0; x < 2; ++x) {
        uint8_t* uv = sm.data() + s.planes[1].offset + y * s.planes[1].bytes_per_row + x * 2 * bytes;
        set(uv, !y && x ? 200 : 128);
        set(uv + bytes, !y && !x ? 200 : 128);
      }
    scaler::copy(s, sm.data(), {0, 0, 4, 4}, d, dm.data(), {2, 1, 2, 2}, scaler::kMirrorX, true);
    int px[4];
    auto pixel = [&](int x, int y, int r, int g, int b) {
      rgba_at(d, dm, x, y, px);
      return near(px, r, g, b) && px[3] == 255;
    };
    bool ok = pixel(2, 1, 128, 100, 255) && pixel(3, 1, 243, 70, 128) &&
              pixel(2, 2, 255, 255, 255) && pixel(3, 2, 0, 0, 0);
    for (size_t i = 0; i < dm.size(); ++i) {
      const size_t row = i / d.bytes_per_row, x = i % d.bytes_per_row;
      if (row < 1 || row > 2 || x < 8 || x >= 16) ok = ok && dm[i] == 0xab;
    }
    expect(ok, format == k420v ? "420v over the inset is opaque" : "x420 over the inset is opaque");
  }

  // RGB to Y'CbCr and back keeps a colour.
  {
    const iosurface::Props a = bgra(64, 32), y = yuv(64, 32, k420v);
    std::vector<uint8_t> am(a.alloc_size), ym(y.alloc_size), bm(a.alloc_size);
    for (uint64_t r = 0; r < 32; ++r)
      for (uint64_t x = 0; x < 64; ++x) {
        uint8_t* q = am.data() + r * a.bytes_per_row + x * 4;
        q[0] = 60, q[1] = 120, q[2] = 200, q[3] = 255;  // B, G, R, A
      }
    scaler::copy(a, am.data(), {0, 0, 64, 32}, y, ym.data(), {0, 0, 64, 32}, 0);
    scaler::copy(y, ym.data(), {0, 0, 64, 32}, a, bm.data(), {0, 0, 64, 32}, 0);
    int px[4];
    rgba_at(a, bm, 20, 10, px);
    expect(near(px, 200, 120, 60, 2), "BGRA to 420v and back keeps the colour");
  }

  // Scaling, the turn and the mirrors, on a picture whose left half is red, right half blue.
  {
    const iosurface::Props s = bgra(8, 4);
    std::vector<uint8_t> sm(s.alloc_size);
    for (uint64_t r = 0; r < 4; ++r)
      for (uint64_t x = 0; x < 8; ++x) {
        uint8_t* q = sm.data() + r * s.bytes_per_row + x * 4;
        q[0] = x < 4 ? 0 : 255, q[1] = 0, q[2] = x < 4 ? 255 : 0, q[3] = 255;
      }
    const iosurface::Props d = bgra(16, 8);
    std::vector<uint8_t> dm(d.alloc_size);
    int px[4];
    scaler::copy(s, sm.data(), {0, 0, 8, 4}, d, dm.data(), {0, 0, 16, 8}, 0);
    rgba_at(d, dm, 1, 4, px);
    expect(near(px, 255, 0, 0), "scaled up: the left is red");
    rgba_at(d, dm, 14, 4, px);
    expect(near(px, 0, 0, 255), "scaled up: the right is blue");
    scaler::copy(s, sm.data(), {0, 0, 8, 4}, d, dm.data(), {0, 0, 16, 8}, scaler::kMirrorX);
    rgba_at(d, dm, 1, 4, px);
    expect(near(px, 0, 0, 255), "mirrored left to right: the left is blue");
    const iosurface::Props t = bgra(4, 8);
    std::vector<uint8_t> tm(t.alloc_size);
    scaler::copy(s, sm.data(), {0, 0, 8, 4}, t, tm.data(), {0, 0, 4, 8}, scaler::kTurn);
    rgba_at(t, tm, 2, 1, px);
    expect(near(px, 255, 0, 0), "turned clockwise: the left comes to the top");
    rgba_at(t, tm, 2, 6, px);
    expect(near(px, 0, 0, 255), "turned clockwise: the right comes to the bottom");
  }

  // The turn with a mirror: the mirror first, then the turn (a back camera asks for 6), on a
  // picture of four quarters: red, blue above green, white.
  {
    const iosurface::Props s = bgra(8, 4), t = bgra(4, 8);
    std::vector<uint8_t> sm(s.alloc_size), tm(t.alloc_size);
    for (uint64_t r = 0; r < 4; ++r)
      for (uint64_t x = 0; x < 8; ++x) {
        uint8_t* q = sm.data() + r * s.bytes_per_row + x * 4;
        const bool right = x >= 4, bottom = r >= 2;
        const int R = bottom == right ? 255 : 0, G = bottom ? 255 : 0, B = right ? 255 : 0;
        q[0] = uint8_t(B), q[1] = uint8_t(G), q[2] = uint8_t(R), q[3] = 255;
      }
    // Each case: the colours at the top left, top right, bottom left and bottom right.
    struct Case { uint32_t transform; int rgb[4][3]; const char* what; };
    const Case cases[] = {
        {scaler::kTurn, {{0, 255, 0}, {255, 0, 0}, {255, 255, 255}, {0, 0, 255}}, "turned"},
        {scaler::kTurn | scaler::kMirrorY, {{255, 0, 0}, {0, 255, 0}, {0, 0, 255}, {255, 255, 255}},
         "mirrored top to bottom, then turned"},
        {scaler::kTurn | scaler::kMirrorX, {{255, 255, 255}, {0, 0, 255}, {0, 255, 0}, {255, 0, 0}},
         "mirrored left to right, then turned"},
        {scaler::kTurn | scaler::kMirrorX | scaler::kMirrorY,
         {{0, 0, 255}, {255, 255, 255}, {255, 0, 0}, {0, 255, 0}}, "turned three quarters"},
    };
    const uint64_t at[4][2] = {{0, 1}, {3, 1}, {0, 6}, {3, 6}};
    for (const Case& c : cases) {
      scaler::copy(s, sm.data(), {0, 0, 8, 4}, t, tm.data(), {0, 0, 4, 8}, c.transform);
      bool ok = true;
      int px[4];
      for (int i = 0; i < 4; ++i) {
        rgba_at(t, tm, at[i][0], at[i][1], px);
        ok = ok && near(px, c.rgb[i][0], c.rgb[i][1], c.rgb[i][2]);
      }
      expect(ok, c.what);
    }
  }

  // Over: a premultiplied picture half transparent over grey.
  {
    const iosurface::Props s = bgra(4, 4), d = bgra(4, 4);
    std::vector<uint8_t> sm(s.alloc_size), dm(d.alloc_size);
    for (uint64_t r = 0; r < 4; ++r)
      for (uint64_t x = 0; x < 4; ++x) {
        uint8_t* q = sm.data() + r * s.bytes_per_row + x * 4;
        q[0] = 0, q[1] = 0, q[2] = 128, q[3] = 128;  // red at half coverage, premultiplied
        uint8_t* o = dm.data() + r * d.bytes_per_row + x * 4;
        o[0] = 100, o[1] = 100, o[2] = 100, o[3] = 255;
      }
    scaler::copy(s, sm.data(), {0, 0, 4, 4}, d, dm.data(), {0, 0, 4, 4}, 0, true);
    int px[4];
    rgba_at(d, dm, 2, 2, px);
    expect(near(px, 178, 50, 50, 2) && px[3] == 255, "over: half red over grey");
  }

  // A clear overlay except for two pixels. Advance through the clear pixels, do not
  // treat nonzero colour with zero alpha as black, and leave the border untouched.
  {
    const iosurface::Props s = bgra(5, 1), d = bgra(7, 1);
    std::vector<uint8_t> sm(s.alloc_size), dm(d.alloc_size, 42);
    sm[4] = 17;
    sm[12] = 35, sm[15] = 255;
    auto expected = dm;
    expected[8] += 17;
    expected[16] = 35, expected[17] = 0, expected[18] = 0, expected[19] = 255;
    scaler::copy(s, sm.data(), {0, 0, 5, 1}, d, dm.data(), {1, 0, 5, 1}, 0, true);
    expect(dm == expected, "over: clear, additive and opaque pixels in a subrectangle");
  }

  printf(failures ? "FAILED\n" : "done\n");
  return failures ? 1 : 0;
}
