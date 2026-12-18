// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>

namespace idroid::trap {
// NetworkLink writes one network-v4 record per IPv4 address. The low bit is
// the original default-route flag. Bits 1..4 and the high 24 bits (ifindex)
// follow tiann/iDroid #1685. Only a matching record can describe this path.
struct NetworkRoute {
  uint32_t addr = 0, mask = 0, gateway = 0;  // network byte order
  uint32_t flags = 0;  // host byte order
  bool published = false;
  bool operator==(const NetworkRoute&) const = default;

  // NECP follows the effective UDP route, not full IPv4 prefix coverage.
  // A working default VPN may deliberately exclude multicast/reserved ranges.
  // Saved metadata alone can never bring the path up.
  bool routed() const { return addr != 0; }
  bool expensive() const { return (flags & 0x60) == 0x60; }  // cost known and metered
  // Keep the Wi-Fi control plane while cellular carries the data path.
  int32_t media(bool wifi_bridge) const {
    return wifi_bridge && functional_type() != 5 ? 0x80 : 0x20;
  }
  uint32_t functional_type() const {  // IFRTYPE_FUNCTIONAL_* in XNU bsd/net/if.h
    if (!(flags & 4)) return 0;
    switch (flags & (2 | 8 | 16)) {
      case 2: return 3;   // Wi-Fi
      case 8: return 5;   // cellular
      case 16: return 2;  // wired
      default: return 0;  // VPN or ambiguous transport
    }
  }
};
NetworkRoute network_route();
}  // namespace idroid::trap
