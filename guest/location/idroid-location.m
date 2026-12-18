// SPDX-License-Identifier: GPL-3.0-or-later

// Where the phone is, for iOS's Location Services. The Android app reads Android's
// LocationManager (app/src/.../LocationLink.java) and sends each fix to ikernel over the
// battery link (kernel/hostlink.h); ikernel keeps the last one (kernel/sensors.h) and gives it
// to this daemon through sysctl("net.idroid.location"). The daemon hands each new fix to
// locationd as its simulated location (CoreLocation's CLSimulationManager). Simulation
// overrides an external GPS receiver, so we stop it while one is connected and let
// locationd handle the receiver itself. Apps still ask locationd for their locations.
//
// Location Services start switched off on a root whose Setup Assistant was skipped, and
// locationd then gives no client any location, a simulated one included: the first time this
// daemon has a fix it switches them on (+[CLLocationManager setLocationServicesEnabled:], with
// com.apple.locationd.authorizeapplications), once per root (kEnabledMark), so that a user
// who switches them off in Settings later is not overruled.
//
// It blocks in ikernel on sysctl("net.idroid.location.wait") until a newer fix arrives
// (0% idle CPU), falling back to polling net.idroid.location once a second on older
// kernels that do not expose the wait sysctl. The first fix it simulates must be
// recent (kMaxFirstAgeMs): Android's last known fix, or one the app kept from before this
// boot, may be from somewhere the phone has since left, and is not where it is now. A fix
// stays simulated while no newer one comes, except while a receiver is connected.
// Coordinates go to no log.
#import <CoreLocation/CoreLocation.h>
#import <ExternalAccessory/ExternalAccessory.h>
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include "host-fix.h"

// CoreLocation's private simulation interface (iOS 9 to 27): see the runtime headers of
// CLSimulationManager.
@interface CLSimulationManager : NSObject
- (void)clearSimulatedLocations;
- (void)appendSimulatedLocation:(CLLocation*)location;
- (void)flush;
- (void)startLocationSimulation;
- (void)stopLocationSimulation;
@end

@interface CLLocationManager (Private)
+ (void)setLocationServicesEnabled:(BOOL)enabled;
@end

// EAAccessory's location capability, from the iOS 27.2.1 Objective-C runtime.
@interface EAAccessory (Location)
- (BOOL)supportsLocation;
@end

static const char kEnabledMark[] = "/private/var/db/idroid-location-enabled";

// kernel/bsd_sysctl.cpp's net.idroid.location.
struct __attribute__((packed)) Fix {
  double latitude, longitude;
  float altitude, horizontal_accuracy, vertical_accuracy, speed, course;
};
struct __attribute__((packed)) Value {
  uint32_t generation, zero;
  int64_t age_ms;
  struct Fix fix;
};
_Static_assert(sizeof(struct Value) == 52, "net.idroid.location's layout");

static BOOL read_fix(struct Value* v) {
  size_t len = sizeof *v;
  return sysctlbyname("net.idroid.location", v, &len, NULL, 0) == 0 && len == sizeof *v;
}

static BOOL wait_fix(uint32_t seen_gen, int32_t timeout_ms, struct Value* v) {
  memset(v, 0, sizeof *v);
  uint32_t req[2] = {seen_gen, (uint32_t)timeout_ms};
  size_t len = sizeof *v;
  if (sysctlbyname("net.idroid.location.wait", v, &len, req, sizeof req) != 0) return NO;
  if (len != sizeof *v || v->generation == 0) {
    // Older kernels treat unknown sysctlbyname writes as dynamic no-ops (leaving v untouched).
    errno = ENOTSUP;
    return NO;
  }
  return YES;
}

static void enable_once(void) {
  if (access(kEnabledMark, F_OK) == 0) return;
  if (![CLLocationManager locationServicesEnabled] &&
      [CLLocationManager respondsToSelector:@selector(setLocationServicesEnabled:)]) {
    [CLLocationManager setLocationServicesEnabled:YES];
    NSLog(@"idroid-location: Location Services switched on (%s)",
          [CLLocationManager locationServicesEnabled] ? "they are" : "they still read off");
  }
  int fd = open(kEnabledMark, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
  if (fd >= 0) close(fd);
}

static CLLocation* location_of(const struct Value* v) {
  const struct Fix* f = &v->fix;
  CLLocationCoordinate2D c = CLLocationCoordinate2DMake(f->latitude, f->longitude);
  const BOOL has_altitude = isfinite(f->altitude);
  NSDate* when = [NSDate dateWithTimeIntervalSinceNow:-(double)(v->age_ms > 0 ? v->age_ms : 0) / 1000.0];
  return [[CLLocation alloc] initWithCoordinate:c
                                       altitude:has_altitude ? f->altitude : 0
                             horizontalAccuracy:f->horizontal_accuracy
                               verticalAccuracy:has_altitude && f->vertical_accuracy > 0 ? f->vertical_accuracy : -1
                                         course:f->course >= 0 ? f->course : -1
                                          speed:f->speed >= 0 ? f->speed : -1
                                      timestamp:when];
}

// Only the main thread changes the simulation. A disconnect can arrive even when
// the host has no new fix and the reader is asleep in ikernel.
static CLSimulationManager* simulation;
static struct HostFixState host;
static BOOL receiver;
static NSTimer* resume_timer;

static void send_fix(const struct Value* v, BOOL resuming) {
  BOOL first = !host.sent;
  struct HostFixAction action = host_fix(&host, v->generation, v->age_ms, receiver || resume_timer, resuming);
  if (action.initialize) enable_once();
  if (!action.simulate) {
    if (first && v->generation && v->age_ms > kMaxFirstAgeMs)
      NSLog(@"idroid-location: the host's fix is %lld s old: waiting for a newer one", (long long)(v->age_ms / 1000));
    return;
  }
  if (first) {
    [simulation stopLocationSimulation];
    NSLog(@"idroid-location: the first fix (accuracy %.0f m): simulating it", v->fix.horizontal_accuracy);
  }
  [simulation clearSimulatedLocations];
  [simulation appendSimulatedLocation:location_of(v)];
  [simulation flush];
  [simulation startLocationSimulation];
}

static void update_receivers(NSArray<EAAccessory*>* accessories) {
  BOOL present = NO;
  for (EAAccessory* accessory in accessories) {
    if ([accessory respondsToSelector:@selector(supportsLocation)] && accessory.supportsLocation) {
      present = YES;
      break;
    }
  }
  if (receiver == present) return;
  receiver = present;
  if (present) {
    BOOL simulating = host.sent && !resume_timer;
    [resume_timer invalidate];
    resume_timer = nil;
    if (simulating) {
      [simulation stopLocationSimulation];
      [simulation clearSimulatedLocations];
    }
    NSLog(@"idroid-location: GPS accessory connected");
  } else {
    // Allow a receiver to re-establish its link without a host fix in between.
    // Restore the same fix we would still be simulating if Android hasn't sent
    // another one. Read it again for its actual age, keeping the first-fix check
    // if no fix was accepted in this boot.
    resume_timer = [NSTimer scheduledTimerWithTimeInterval:2 repeats:NO block:^(NSTimer* timer) {
      if (timer != resume_timer) return;
      resume_timer = nil;
      struct Value v;
      if (read_fix(&v)) send_fix(&v, YES);
    }];
  }
}

static void watch_fixes(void) {
  uint32_t wait_gen = 0;
  BOOL said_waiting = NO;
  BOOL use_wait = YES;
  for (;;) {
    @autoreleasepool {
      struct Value v;
      errno = 0;
      if (use_wait ? wait_fix(wait_gen, -1, &v) : read_fix(&v)) {
        if (wait_gen != v.generation) {
          wait_gen = v.generation;
          dispatch_sync(dispatch_get_main_queue(), ^{ send_fix(&v, NO); });
        }
      } else {
        if (use_wait && errno != EAGAIN && errno != EINTR) use_wait = NO;
        if (!wait_gen && !said_waiting && errno != EAGAIN && errno != EINTR && errno != ENOTSUP) {
          if (errno == ENOENT) NSLog(@"idroid-location: no fix from the host yet");
          else NSLog(@"idroid-location: cannot read the host's fix: %s", strerror(errno));
          said_waiting = YES;
        }
      }
    }
    if (!use_wait) sleep(1);
  }
}

int main(void) {
  @autoreleasepool {
    if (!dlopen("/System/Library/Frameworks/CoreLocation.framework/CoreLocation", RTLD_NOW)) {
      NSLog(@"idroid-location: no CoreLocation");
      return 0;  // (launchd starts it again only after a failure: this is no failure of its)
    }
    Class manager_class = NSClassFromString(@"CLSimulationManager");
    if (!manager_class || ![manager_class instancesRespondToSelector:@selector(appendSimulatedLocation:)]) {
      NSLog(@"idroid-location: this CoreLocation has no CLSimulationManager");
      return 0;
    }
    simulation = [manager_class new];
    EAAccessoryManager* manager = EAAccessoryManager.sharedAccessoryManager;
    for (NSString* name in @[EAAccessoryDidConnectNotification, EAAccessoryDidDisconnectNotification]) {
      [NSNotificationCenter.defaultCenter addObserverForName:name object:nil queue:NSOperationQueue.mainQueue
                                                 usingBlock:^(__unused NSNotification* note) {
        update_receivers(manager.connectedAccessories);
      }];
    }
    [manager registerForLocalNotifications];
    update_receivers(manager.connectedAccessories);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ watch_fixes(); });
    [NSRunLoop.mainRunLoop run];
    return 1;  // An unexpected exit should restart the bridge.
  }
}
