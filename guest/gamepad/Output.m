// SPDX-License-Identifier: GPL-3.0-or-later

// GameController sends haptics, light and sensor commands to the controller's HID driver.
// The phone's GamepadHIDServiceFilter checks in with gamecontrollerd as a filter (the 1
// of its registry ID's reply). This second filter checks in as the driver of the same
// service and passes commands to ikernel via its registry properties.
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>

extern unsigned IOHIDServiceGetService(id service);
extern CFTypeRef IORegistryEntryCreateCFProperty(unsigned entry, CFStringRef key, CFAllocatorRef allocator, unsigned options);
extern int IORegistryEntrySetCFProperty(unsigned entry, CFStringRef key, CFTypeRef value);
extern int IORegistryEntryGetRegistryEntryID(unsigned entry, uint64_t *id);

// Device capability bits in the panel link's IDGD flags.
enum { Accelerometer = 1u << 1, RGBLight = 1u << 4, Gyroscope = 1u << 7 };

static id property(unsigned entry, CFStringRef key) {
    return CFBridgingRelease(IORegistryEntryCreateCFProperty(entry, key, NULL, 0));
}

static unsigned level(double value) {
    return (unsigned)lround(fmin(1, fmax(0, value)) * 255);
}

@protocol Transient
- (double)intensity;
@end

@protocol DriverServer
- (void)driverCheckIn;
@end

// GameController's driver interface (GameControllerIO's _GCDriverClientInterface).
@interface IDroidGamepadDriver : NSObject {
    unsigned char levels[4];
    BOOL usesAmplitude;
}
@property unsigned entry;
@property uint64_t registryID;
@end

@implementation IDroidGamepadDriver
// A command: amplitude | motor << 8 (255: all stop) | 0x10000 for a pulse (hostlink.h).
// gamecontrollerd sends every motor's level at each step of a pattern, changed or not; only
// changes are passed on (each is a call into the kernel here and a message to the host).
- (void)output:(NSUInteger)motor intensity:(double)intensity pulse:(BOOL)pulse {
    unsigned strength = level(intensity);
    if (motor == 255) {
        for (int i = 0; i < 4; ++i) levels[i] = 0;
    } else if (!pulse && motor < 4) {
        if (levels[motor] == strength) return;
        levels[motor] = strength;
    }
    unsigned report = strength | (unsigned)(motor & 255) << 8 | (unsigned)pulse << 16;
    IORegistryEntrySetCFProperty(self.entry, CFSTR("iDroidGamepadMotor"), (__bridge CFNumberRef)@(report));
}
- (void)fetchDeviceRegistryIDWithReply:(void (^)(NSNumber *, long long))reply {
    usesAmplitude = [property(self.entry, CFSTR("GameControllerCategory")) isEqualToString:@"switch"];
    reply(@(self.registryID), 0);  // 0: the device's driver
}
- (void)enableHaptics {}  // Android starts the motors with the first level, not a separate enable.
// gamecontrollerd sends (intensity, 0) for Xbox and DualShock motors (type 0), but
// (sharpness, intensity) for Switch linear actuators (type 1). A zero amplitude there
// really means stop, even with nonzero sharpness.
- (void)setHapticMotor:(NSUInteger)motor frequency:(float)frequency amplitude:(float)amplitude {
    [self output:motor intensity:usesAmplitude ? amplitude : frequency pulse:NO];
}
- (void)enqueueTransient:(id<Transient>)event hapticMotor:(NSUInteger)motor {
    [self output:motor intensity:event.intensity pulse:YES];
}
- (void)endHaptics {
    [self output:255 intensity:0 pulse:NO];
}
- (void)invalidate { [self endHaptics]; }

// GameControllerIO exports the reply objects as XPC services. Their client interfaces
// have no callbacks; read back the registry state even after gamecontrollerd restarts.
- (void)connectToLightServiceWithClient:(id)client reply:(void (^)(id, NSError *))reply {
    unsigned flags = [property(self.entry, CFSTR("iDroidGamepadFlags")) unsignedIntValue];
    reply((flags & RGBLight) ? self : nil, nil);
}
- (void)readLightWithReply:(void (^)(float, float, float))reply {
    unsigned rgb = [property(self.entry, CFSTR("iDroidGamepadColor")) unsignedIntValue];
    reply((rgb >> 16) / 255.f, ((rgb >> 8) & 255) / 255.f, (rgb & 255) / 255.f);
}
- (void)updateLightWithRed:(float)red green:(float)green blue:(float)blue {
    unsigned rgb = level(red) << 16 | level(green) << 8 | level(blue);
    IORegistryEntrySetCFProperty(self.entry, CFSTR("iDroidGamepadColor"), (__bridge CFNumberRef)@(rgb));
}
- (void)connectToMotionServiceWithClient:(id)client reply:(void (^)(id, NSError *))reply {
    unsigned flags = [property(self.entry, CFSTR("iDroidGamepadFlags")) unsignedIntValue];
    reply((flags & (Accelerometer | Gyroscope)) ? self : nil, nil);
}
- (void)readSensorsActiveWithReply:(void (^)(BOOL))reply {
    reply([property(self.entry, CFSTR("iDroidGamepadMotion")) boolValue]);
}
- (void)updateSensorsActive:(BOOL)active {
    IORegistryEntrySetCFProperty(self.entry, CFSTR("iDroidGamepadMotion"), (__bridge CFNumberRef)@((unsigned)active));
}

// No Android adaptive trigger transport. Trigger rumble motors are ordinary haptic
// channels, not an implementation of programmable resistance or trigger status.
- (void)connectToAdaptiveTriggersServiceWithClient:(id)client reply:(void (^)(id, NSError *))reply { reply(nil, nil); }
- (void)connectToIdleServiceWithClient:(id)client reply:(void (^)(id, NSError *))reply { reply(nil, nil); }
- (void)connectToBatteryServiceWithClient:(id)client reply:(void (^)(id, NSError *))reply { reply(nil, nil); }
- (void)connectToNintendoJoyConFusionGestureServiceWithClient:(id)client reply:(void (^)(id, NSError *))reply { reply(nil, nil); }
- (void)connectToGameIntentServiceWithClient:(id)client reply:(void (^)(id, NSError *))reply { reply(nil, nil); }
- (void)connectToGenericDeviceDriverConfigurationServiceWithClient:(id)client reply:(void (^)(id, NSError *))reply { reply(nil, nil); }
@end

@interface IDroidGamepadOutput : NSObject
@property(copy) dispatch_block_t cancellation;
@property IDroidGamepadDriver *driver;
@property NSXPCConnection *connection;
@end

@implementation IDroidGamepadOutput
+ (void)load {
    // IOHIDServiceFilterCreateWithClass requires the system's HIDServiceFilter protocol.
    class_addProtocol(self, objc_getProtocol("HIDServiceFilter"));
}
+ (BOOL)matchService:(id)service options:(NSDictionary *)options score:(NSInteger *)score {
    *score = 1;
    return YES;
}
- (instancetype)initWithService:(id)service {
    self = [super init];
    _driver = [IDroidGamepadDriver new];
    _driver.entry = IOHIDServiceGetService(service);
    uint64_t registryID = 0;
    IORegistryEntryGetRegistryEntryID(_driver.entry, &registryID);
    _driver.registryID = registryID;
    return self;
}
- (void)setDispatchQueue:(dispatch_queue_t)queue {}
- (void)setCancelHandler:(dispatch_block_t)handler { self.cancellation = handler; }
- (void)cancel {
    [self.connection invalidate];
    [self.driver endHaptics];
    if (self.cancellation) self.cancellation();
}
- (id)filterEvent:(id)event { return event; }
- (id)filterEventMatching:(NSDictionary *)matching event:(id)event forClient:(id)client { return event; }
- (id)propertyForKey:(NSString *)key client:(id)client { return nil; }
- (BOOL)setProperty:(id)value forKey:(NSString *)key client:(id)client { return NO; }
- (void)activate {
    // As the phone's filter connects. GameControllerIO is loaded by that filter, in no fixed
    // order with this one.
    void *io = dlopen("/System/Library/PrivateFrameworks/GameControllerIO.framework/GameControllerIO", RTLD_NOW);
    NSXPCInterface *(*server)(void) = dlsym(io, "GCDriverServerInterface");
    NSXPCInterface *(*client)(void) = dlsym(io, "GCDriverClientInterface");
    if (!server || !client) return;
    [self.driver output:255 intensity:0 pulse:NO];
    // The SDK has the initializer for macOS only; iOS's daemons use it all the same.
    NSXPCConnection *c = ((NSXPCConnection * (*)(id, SEL, NSString *, NSUInteger))objc_msgSend)(
        [NSXPCConnection alloc], @selector(initWithMachServiceName:options:),
        @"com.apple.GameController.gamecontrollerd.driver", 0x1000 /* privileged */);
    c.remoteObjectInterface = server();
    c.exportedInterface = client();
    c.exportedObject = self.driver;
    __weak NSXPCConnection *weak = c;
    IDroidGamepadDriver *driver = self.driver;
    c.interruptionHandler = ^{  // gamecontrollerd started again: check in with it again
        [driver output:255 intensity:0 pulse:NO];
        [[weak remoteObjectProxy] driverCheckIn];
    };
    [c resume];
    [[c remoteObjectProxy] driverCheckIn];
    self.connection = c;
}
@end
