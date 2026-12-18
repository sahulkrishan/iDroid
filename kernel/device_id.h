// SPDX-License-Identifier: GPL-3.0-or-later

// Per-installation device identity persisted on the writable Data volume
// (/private/var/db/idroid/device-identity) and shared by every kernel consumer:
// IOKit / DeviceTree (serial, MLB, IOPlatformUUID, unique-chip-id, MAC addresses),
// gethostuuid(), and network interface link addresses (en0).
#pragma once

#include <cstddef>
#include <cstdint>

namespace idroid::device_id {

struct Data {
  char serial[33] = {};            // uppercase ASCII alphanumeric (12 chars when generated)
  char mlb[33] = {};               // uppercase ASCII alphanumeric (17 chars when generated)
  char uuid_str[37] = {};          // uppercase RFC 4122 UUID string
  uint8_t uuid_bytes[16] = {};     // raw 16-byte UUID for gethostuuid()
  uint64_t ecid = 0;               // non-zero 64-bit unique-chip-id
  uint8_t mac_wifi[6] = {};        // LAA unicast Wi-Fi / en0 MAC
  uint8_t mac_bt[6] = {};          // LAA unicast Bluetooth MAC
  uint8_t mac_eth[6] = {};         // LAA unicast Ethernet MAC
};

// Loads <root>/private/var/db/idroid/device-identity, generating and atomically persisting
// a fresh clean-room identity if absent or confirmed malformed (only when <root>/private/var
// exists). Filesystem read/write failures preserve any existing file and keep the legacy
// fallback inactive rather than activating an unpersisted temporary identity. Call once at
// startup before the first fork.
void init(bool* created = nullptr);

// Invalidates MobileGestalt's on-disk cache when the active persisted identity differs from
// the last identity applied to a normal boot (tracked beside root in device-identity.applied).
// Records the marker only after cache removal succeeds or the cache does not exist.
// Returns true if the marker was updated.
bool sync_mobilegestalt_cache(const char* root);

// Resets in-process cached state (for host unit tests that switch path::set_root).
void reset_for_test();

// True when a per-installation identity was loaded or created by init().
bool active();

// True when init() encountered an I/O/permission error reading an existing identity file.
// Consumers apply the same fallback values across IOKit and BSD so guest interfaces remain
// consistent while the unreadable file is preserved.
bool read_failed();

const Data& get();
const char* serial(bool is_mac = false, bool is_pad = false);
const char* mlb();
const char* uuid_str(bool is_mac = false);
const uint8_t* uuid_bytes(bool is_mac = false);
uint64_t ecid();
const uint8_t* mac_wifi();
const uint8_t* mac_bt();
const uint8_t* mac_eth();

// Pure parsing / formatting helpers exposed for host unit tests.
bool parse(const char* text, size_t len, Data* out);
bool format(const Data& id, char* out, size_t cap);
bool generate(Data* out);

}  // namespace idroid::device_id
