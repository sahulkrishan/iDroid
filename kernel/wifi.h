// SPDX-License-Identifier: GPL-3.0-or-later

// Host Wi-Fi bridge for iOS's en0 control plane (Apple80211 ioctls and Darwin
// PF_SYSTEM SYSPROTO_EVENT delivery). The Android app streams live Wi-Fi state
// and nearby scan tables over --wifi-socket and triggers fresh scans on guest
// scan requests; ikernel keeps the latest snapshot in the shared arena so
// wifid, configd, and SpringBoard observe the same state.
#pragma once
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>

#include "trap.h"

namespace idroid::wifi {

inline constexpr uint32_t kReportMagic = 0x46574449;   // 'IDWF'
inline constexpr uint32_t kScanMagic = 0x53574449;     // 'IDWS'
inline constexpr uint32_t kCommandMagic = 0x43574449;  // 'IDWC'

inline constexpr size_t kMaxScanResults = 64;
inline constexpr size_t kMaxScanIeBytes = 512;

// Host-reported Wi-Fi security classification carried in Report::security and ScanEntry::security.
enum Security : uint8_t {
  kSecUnknown = 0,
  kSecOpen = 1,
  kSecWep = 2,
  kSecWpa2Psk = 3,
  kSecWpa3Sae = 4,
  kSecEap = 5,
};

// Fixed-size payload following the 4-byte 'IDWF' magic on the Wi-Fi host link.
// All fields are little-endian except ipv4_addr / ipv4_mask / ipv4_gw (network byte order).
struct Report {
  uint32_t powered;     // 1 = Wi-Fi radio on, 0 = off
  uint32_t associated;  // 1 = connected to an AP, 0 = idle
  int32_t rssi;         // dBm (e.g. -55), 0 if unknown
  uint32_t frequency;   // MHz (e.g. 2437, 5180), 0 if unknown
  uint32_t link_speed;  // Mbps (e.g. 866), 0 if unknown
  uint32_t ipv4_addr;   // network byte order, 0 if none
  uint32_t ipv4_mask;   // network byte order, 0 if none
  uint32_t ipv4_gw;     // network byte order, 0 if none
  uint32_t ssid_len;    // 0..32
  uint8_t ssid[32];     // UTF-8 SSID bytes
  uint8_t bssid[6];     // AP MAC address
  uint8_t security;     // Security enum value (0 = unknown)
  uint8_t reserved0;    // padding for 4-byte alignment
  uint32_t reserved[2]; // must be 0
};
static_assert(sizeof(Report) == 84);

// One nearby AP in an 'IDWS' scan batch (u32 'IDWS', u32 scan_seq, u32 count, ScanEntry[count]).
struct ScanEntry {
  int32_t rssi;
  uint32_t frequency;
  uint16_t capability;    // 802.11 capability info (0 = synthesize from security)
  uint8_t security;       // Security enum value
  uint8_t ssid_len;       // 0..32
  uint8_t ssid[32];
  uint8_t bssid[6];
  uint16_t ie_len;        // 0..kMaxScanIeBytes (0 = synthesize minimal IEs)
  uint8_t ies[kMaxScanIeBytes];
};
static_assert(sizeof(ScanEntry) == 564);

enum CommandOp : uint32_t {
  kCmdNone = 0,
  kCmdScan = 1,
};

// Fixed-size server-to-client control command sent over --wifi-socket.
struct Command {
  uint32_t magic;  // kCommandMagic ('IDWC')
  uint32_t seq;    // monotonic command sequence (> 0)
  uint32_t op;     // CommandOp
  uint32_t arg;    // reserved (0)
};
static_assert(sizeof(Command) == 16);

// Allocates shared arena state; call once before the first fork.
void init();

// Marks the Wi-Fi bridge active (called when --wifi-socket is given, before iokit::init()).
void enable();
bool enabled();

// Tracks whether the Android WifiLink client is currently attached to --wifi-socket.
void set_client_connected(bool connected);

// Waits briefly for the host's first Wi-Fi report after the listener starts.
bool wait_for_report();
bool wait_for_report_until(std::chrono::steady_clock::time_point deadline);

// Updates the shared Wi-Fi state and emits Darwin kernel events on transitions.
void report(const Report& r);

// Replaces the shared nearby-AP scan table and delivers KEV_IEEE80211 SCAN_DONE.
void report_scans(uint32_t scan_seq, const ScanEntry* entries, size_t count);

// Command queue hooks used by hostlink::serve_wifi to forward SIOCSA80211 requests.
std::atomic<uint32_t>* cmd_generation();
uint32_t latest_command_seq();
void wake_cmd_watchers();
bool next_command(uint32_t after_seq, Command* out, uint32_t* new_cursor);

// Copies the latest Wi-Fi snapshot (returns a sensible fallback if no report arrived yet).
void current(Report* out);
bool powered();
bool associated();

// Fork hooks for per-process kernel-event socket state.
void before_fork();
void after_fork(bool child);

// Opens a PF_SYSTEM / SYSPROTO_EVENT socketpair delivering Apple80211 + network events.
int open_kev_socket();
bool set_kev_filter(int fd, uint64_t arg, trap::Sys* out);
void on_fd_closed(int fd);
bool is_internal_fd(int fd);

// Handles Apple80211 ioctls (SIOCGA80211 / SIOCSA80211) and interface write acks.
// Returns true if handled.
bool handle_ioctl(int fd, uint32_t cmd, uint64_t arg, trap::Sys* out);

}  // namespace idroid::wifi
