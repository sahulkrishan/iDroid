// SPDX-License-Identifier: GPL-3.0-or-later

// Where the phone is (Android's LocationManager), sent from the app over the battery link
// (hostlink.h) as a 48-byte 'IDLC' record. ikernel keeps the latest fix in the shared
// arena (like kernel/battery.h) so every guest process sees the same one, and
// guest/location (idroid-location) reads it via sysctl("net.idroid.location") (or blocks
// without polling on sysctl("net.idroid.location.wait")) and gives it to locationd as a
// simulated location. Only a program whose signature carries kReaderEntitlement may read
// it: the raw fix bypasses CoreLocation's authorization, so an app must ask locationd,
// which answers as the user allowed.
#pragma once
#include <cstdint>

namespace idroid { struct ThreadHost; }

namespace idroid::sensors {

// A location fix (36 bytes), as the battery link carries it after its magic ('IDLC'), with
// its time after it (Report).
struct __attribute__((packed)) Fix {
  double latitude, longitude;  // degrees, WGS 84
  float altitude;              // metres above the WGS 84 ellipsoid; NaN: not known
  float horizontal_accuracy;   // metres (68%); > 0
  float vertical_accuracy;     // metres; < 0: not known
  float speed;                 // m/s; < 0: not known
  float course;                // degrees from true north; < 0: not known
};
static_assert(sizeof(Fix) == 36);

// The battery link's record after its magic: the fix and when Android made it
// (Location.getElapsedRealtimeNanos, CLOCK_BOOTTIME: the clock of the kernel ikernel runs
// on too), so that a last known fix replayed later reads its true age.
struct __attribute__((packed)) Report {
  Fix fix;
  int64_t boottime_ns;
};
static_assert(sizeof(Report) == 44);

// The entitlement that lets a program read net.idroid.location (guest/location's).
inline constexpr char kReaderEntitlement[] = "dev.idroid.location.read";

// The shared state: made once, before the first fork.
void init();

// Records a fix from the battery link's thread. Invalid fixes are dropped, and so is one
// made before the fix kept already. Wakes any futex waiter immediately.
void report_location(const Report& r);

// The last fix, its count and its age (since Android made the fix, never negative); false
// before the first.
bool location(Fix* out, uint32_t* generation, int64_t* age_ms);

// Wait for a newer fix or this reader's interruption. A finite timeout
// retains its original deadline across unrelated readers' signal wakes.
bool wait_location(uint32_t seen_generation, int timeout_ms, Fix* out, uint32_t* generation,
                   int64_t* age_ms, ThreadHost* th = nullptr);

}  // namespace idroid::sensors
