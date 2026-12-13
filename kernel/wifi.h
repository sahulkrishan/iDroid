// SPDX-License-Identifier: GPL-3.0-or-later

// Host Wi-Fi bridge for iOS's en0 control plane (IO80211 / Apple80211 ioctls, BSD
// interface queries, and PF_SYSTEM kernel events). Android's live Wi-Fi state arrives
// over the wifi link (hostlink.h) into shared memory so every guest process (wifid,
// configd, Preferences, apps) observes one consistent interface.
#pragma once
#include <cstdint>

#include "trap.h"

namespace idroid::wifi {

// Wire record from Android's WifiLink (after the 4-byte 'IDWF' magic).
struct Report {
  uint32_t powered;     // 1 when host Wi-Fi radio is enabled
  uint32_t associated;  // 1 when host Wi-Fi is connected to an AP
  int32_t rssi;         // dBm (e.g. -55)
  uint32_t frequency;   // MHz (e.g. 2437, 5180)
  uint32_t link_speed;  // Mbps (e.g. 866)
  uint32_t ipv4_addr;   // network byte order, 0 if none
  uint32_t ipv4_mask;   // network byte order, 0 if none
  uint32_t ipv4_gw;     // network byte order, 0 if none
  uint32_t ssid_len;    // 0..32
  uint8_t ssid[32];     // UTF-8 SSID bytes (not NUL-terminated)
  uint8_t bssid[6];     // AP MAC address
  uint8_t reserved[10];
};
static_assert(sizeof(Report) == 84);

// Allocates the shared Wi-Fi state in the arena (before the first fork).
void init();

// Waits briefly for the host's first Wi-Fi report; returns false if none arrived.
bool wait_for_report();

// Publishes a new host Wi-Fi state from the wifi link thread, waking any watchers.
void report(const Report& r);

// Reads the current Wi-Fi state (falling back to a host IPv4 route probe when no
// wifi link is connected).
void current(Report* out);

// MAC address exposed on en0 (both IOKit IOMACAddress and NET_RT_IFLIST).
inline constexpr uint8_t kEn0Mac[6] = {0x02, 0xd2, 0x7a, 0x00, 0x00, 0x01};

// Handles BSD 'i' interface ioctls (SIOCGIFFLAGS, SIOCGIFMEDIA, SIOCGIFTYPE,
// SIOCGA80211, SIOCSA80211, ...). Returns true if the ioctl was handled.
bool handle_ioctl(int fd, uint32_t cmd, uint64_t arg, trap::Sys* out);

// PF_SYSTEM SYSPROTO_EVENT socket support so wifid and configd receive 802.11 and
// data-link kernel events on state changes and scan completions.
int open_kev_socket();
bool set_kev_filter(int fd, uint64_t arg, trap::Sys* out);

// PF_ROUTE (AF_ROUTE) socket support: accepts route writes and echoes RTF_DONE
// replies back to the caller so configd IPMonitor never blocks or fails.
int open_route_socket();
bool handle_route_write(int fd, uint64_t buf, size_t len, trap::Sys* out);

void on_fd_closed(int fd);

void before_fork();
void after_fork(bool child);

}  // namespace idroid::wifi
