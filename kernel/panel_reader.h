// SPDX-License-Identifier: GPL-3.0-or-later

// The panel link's input reader, from MapleDroid-Next 40ae255 (bywanfeng, cherry-picked from
// c439f53). One reader per connection: take whatever is already queued, but never wait for
// another packet once this one is complete. A timestamp, a touch and a sensor sample written
// together used to take three recv calls; now one read delivers all of them.
#pragma once
#include <cerrno>
#include <cstdint>
#include <cstring>

namespace idroid::hostlink {

constexpr uint32_t kDeviceMotionMagic = 0x4d444449;  // 'IDDM'
constexpr uint32_t kKeyboardMagic = 0x424b4449;      // 'IDKB'
constexpr uint32_t kGamepadMagic = 0x50474449;       // 'IDGP'
constexpr uint32_t kGamepadDeviceMagic = 0x44474449; // 'IDGD'
constexpr uint32_t kMouseDeviceMagic = 0x444d4449;   // 'IDMD'
constexpr uint32_t kMouseMagic = 0x524d4449;         // 'IDMR'
constexpr uint32_t kPadTouchMagic = 0x54474449;      // 'IDGT'
// An external device's record: the 20-byte header, then DeviceInfo's uuid and name.
constexpr size_t kDeviceRecordSize = 20 + 40 + 128;

// Every record is 20 bytes but these.
constexpr size_t record_size(uint32_t magic) {
  switch (magic) {
    case kDeviceMotionMagic: return 48;  // magic + 10 floats + padding
    case kMouseMagic:
    case kGamepadMagic: return 32;
    case kPadTouchMagic: return 24;
    case kKeyboardMagic:
    case kMouseDeviceMagic:
    case kGamepadDeviceMagic: return kDeviceRecordSize;
    default: return 20;
  }
}

// One reader per connection. Take whatever is already queued, but never
// wait for another packet once this one is complete. See hostlink.h.
class PanelReader {
 public:
  template <typename Read>
  const uint8_t* next(Read read) {
    for (;;) {
      if (end_ - start_ >= 20) {
        const uint8_t* packet = data_ + start_;
        uint32_t magic;
        memcpy(&magic, packet, sizeof magic);
        const size_t size = record_size(magic);
        if (end_ - start_ >= size) {
          start_ += size;
          return packet;
        }
      }
      if (start_) {
        end_ -= start_;
        if (end_) memmove(data_, data_ + start_, end_);
        start_ = 0;
      }
      auto n = read(data_ + end_, sizeof data_ - end_);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) return nullptr;
      end_ += static_cast<size_t>(n);
    }
  }

 private:
  uint8_t data_[512];
  size_t start_ = 0, end_ = 0;
};

}  // namespace idroid::hostlink
