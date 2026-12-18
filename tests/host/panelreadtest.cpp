// SPDX-License-Identifier: GPL-3.0-or-later

// MapleDroid-Next 40ae255 (bywanfeng, cherry-picked from c439f53).
// Replay a panel stream with every short read size, including splits
// inside the longer device motion packets and at the reader buffer edge.
#include <algorithm>
#include <cstdio>
#include <vector>

#include "../../kernel/panel_reader.h"

using namespace idroid::hostlink;

int main() {
  std::vector<uint8_t> stream;
  std::vector<size_t> sizes;
  // Each record's length as the panel writes it, not as the reader computes it.
  struct Record {
    uint32_t magic;
    size_t size;
  };
  static constexpr Record kRecords[] = {
      {0x4d544449u, 20},   // IDTM time
      {0x43544449u, 20},   // IDTC touch
      {0x4e534449u, 20},   // IDSN sensor
      {0x4d444449u, 48},   // IDDM device motion
      {0x50544449u, 20},   // IDTP trackpad
      {0x524d4449u, 32},   // IDMR mouse report
      {0x50474449u, 32},   // IDGP gamepad report
      {0x54474449u, 24},   // IDGT gamepad touch
      {0x53474449u, 20},   // IDGS gamepad sensor
      {0x424b4449u, 188},  // IDKB keyboard: header, 40-byte UUID, 128-byte name
      {0x444d4449u, 188},  // IDMD mouse device
      {0x44474449u, 188},  // IDGD gamepad device
  };
  for (int i = 0; i < 16; ++i) {
    for (const Record& record : kRecords) {
      const uint32_t magic = record.magic;
      size_t pos = stream.size();
      sizes.push_back(record.size);
      stream.resize(pos + sizes.back());
      memcpy(stream.data() + pos, &magic, 4);
      for (size_t j = pos + 4; j < stream.size(); ++j) stream[j] = static_cast<uint8_t>(j);
    }
  }
  for (size_t chunk = 1; chunk <= 513; ++chunk) {
    PanelReader reader;
    size_t sent = 0, seen = 0;
    bool interrupt = true;
    auto read = [&](uint8_t* dst, size_t cap) -> int {
      interrupt = !interrupt;
      if (!interrupt) {
        errno = EINTR;
        return -1;
      }
      size_t n = std::min({chunk, cap, stream.size() - sent});
      memcpy(dst, stream.data() + sent, n);
      sent += n;
      return static_cast<int>(n);
    };
    for (size_t size : sizes) {
      const uint8_t* pkt = reader.next(read);
      if (!pkt || memcmp(pkt, stream.data() + seen, size)) return 1;
      seen += size;
    }
    if (reader.next(read)) return 1;
  }
  // A single receive holds a timestamp, touch and sensor, then a
  // truncated motion record. No extra read until all three are delivered.
  for (int tail = 0; tail < 48; ++tail) {
    PanelReader reader;
    int calls = 0;
    auto read = [&](uint8_t* dst, size_t cap) {
      if (++calls > 1 || cap < 60u + tail) return 0;
      memcpy(dst, stream.data(), 60 + tail);
      return 60 + tail;
    };
    for (int i = 0; i < 3; ++i)
      if (!reader.next(read) || calls != 1) return 1;
    if (reader.next(read) || calls != 2) return 1;
  }
  puts("panelreadtest: all ok");
  return 0;
}
