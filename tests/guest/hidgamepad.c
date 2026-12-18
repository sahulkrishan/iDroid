// SPDX-License-Identifier: GPL-3.0-or-later

// A private panel on loopback, and real IOHIDEventService clients in the guest.
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IODataQueueClient.h>
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <mach/mach.h>
#include <math.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "hidgamepad:%d: %s failed\n", __LINE__, #x); exit(1); } } while (0)

struct Device {
  char tag[4];
  uint32_t slot, vendor, product, flags;
  char uuid[40], name[128];
};
struct Pad {
  io_service_t service;
  io_connect_t connection;
  IODataQueueMemory* queue;
  mach_port_t notify;
  uint64_t sender, time;
};
struct Header {
  char tag[4];
  uint32_t a, b, slot;
};

static struct Header receive(int fd, const char* tag) {
  struct Header h;
  for (int i = 0; i < 9; ++i) {
    CHECK(recv(fd, &h, sizeof h, MSG_WAITALL) == sizeof h);
    if (!memcmp(h.tag, tag, 4)) return h;
    // A device change may explicitly clear lights and motors.
    CHECK((!memcmp(h.tag, "IDGL", 4) || !memcmp(h.tag, "IDGV", 4)) && !h.a && !h.b);
  }
  exit(1);
}

static int panel(struct sockaddr_in* addr) {
  for (int i = 0; i < 100; ++i) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(fd >= 0);
    struct timeval limit = {.tv_sec = 2};
    CHECK(!setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit));
    CHECK(!setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof limit));
    if (!connect(fd, (struct sockaddr*)addr, sizeof *addr)) {
      receive(fd, "IDPW");
      return fd;
    }
    CHECK(errno == ECONNREFUSED);
    close(fd);
    usleep(10000);
  }
  fprintf(stderr, "hidgamepad: panel did not start\n");
  exit(1);
}

// The panel reader handles the preceding packets before answering IDTS.
static void barrier(int fd) {
  const char sample[20] = "IDTS";
  CHECK(write(fd, sample, sizeof sample) == sizeof sample);
  receive(fd, "IDTS");
}
static void device(int fd, const struct Device* dev) {
  CHECK(write(fd, dev, sizeof *dev) == sizeof *dev);
}
static const float sticks[6] = {-.75f, .25f, .875f, -.5f, .125f, .625f}, rest[6] = {0};
enum { Menu = 1 << 16, Options = 1 << 17, Home = 1 << 18, Share = 1 << 19 };
static void report(int fd, unsigned slot, unsigned buttons, const float axes[6]) {
  struct {
    char tag[4];
    uint32_t buttons;
    float axes[6];
  } packet = {"IDGP", slot << 24 | buttons};
  memcpy(packet.axes, axes, sizeof packet.axes);
  CHECK(write(fd, &packet, sizeof packet) == sizeof packet);
}

static IONotificationPortRef notifications;
static io_service_t attached;
static unsigned terminations;
static void matched(void* ref, io_iterator_t it) {
  CHECK(ref == &attached && !attached);
  attached = IOIteratorNext(it);
  CHECK(attached && !IOIteratorNext(it));
}
static void interest(void* ref, io_service_t service, natural_t message, void* arg) {
  CHECK(ref == &terminations && message == 0xe0000010);
  ++terminations;
}
static void wait_callback(void) {
  CHECK(CFRunLoopRunInMode(kCFRunLoopDefaultMode, 2, true) == kCFRunLoopRunHandledSource);
}
static void listen_for_pads(void) {
  notifications = IONotificationPortCreate(0);
  CHECK(notifications);
  CFRunLoopAddSource(CFRunLoopGetCurrent(), IONotificationPortGetRunLoopSource(notifications), kCFRunLoopDefaultMode);
  CFMutableDictionaryRef match = IOServiceMatching("IOHIDEventService");
  int page = 1, usage = 5;
  CFNumberRef p = CFNumberCreate(NULL, kCFNumberIntType, &page), u = CFNumberCreate(NULL, kCFNumberIntType, &usage);
  CFDictionarySetValue(match, CFSTR("PrimaryUsagePage"), p);
  CFDictionarySetValue(match, CFSTR("PrimaryUsage"), u);
  CFRelease(p);
  CFRelease(u);
  io_iterator_t it;
  CHECK(!IOServiceAddMatchingNotification(notifications, "IOServiceFirstMatch", match, matched, &attached, &it));
  CHECK(!IOIteratorNext(it));  // no --gamepad at boot
}
static int number(io_service_t s, CFStringRef key) {
  CFTypeRef v = IORegistryEntryCreateCFProperty(s, key, NULL, 0);
  int value;
  CHECK(v && CFGetTypeID(v) == CFNumberGetTypeID() && CFNumberGetValue(v, kCFNumberIntType, &value));
  CFRelease(v);
  return value;
}
static void property(io_service_t s, CFStringRef key, const char* expected) {
  CFTypeRef v = IORegistryEntryCreateCFProperty(s, key, NULL, 0);
  char text[128];
  CHECK(v && CFGetTypeID(v) == CFStringGetTypeID() && CFStringGetCString(v, text, sizeof text, kCFStringEncodingUTF8));
  CHECK(!strcmp(text, expected));
  CFRelease(v);
}
static struct Pad open_pad(const struct Device* dev, const char* name, const char* category) {
  if (!attached) wait_callback();
  struct Pad pad = {.service = attached};
  attached = 0;
  io_service_t s = pad.service;
  CHECK(s && IOObjectConformsTo(s, "IOHIDEventDriver") && !IORegistryEntryGetRegistryEntryID(s, &pad.sender));
  io_service_t named = IOServiceGetMatchingService(0, IOServiceNameMatching(name));
  uint64_t id;
  CHECK(named && !IORegistryEntryGetRegistryEntryID(named, &id) && id == pad.sender);
  IOObjectRelease(named);
  CHECK(number(s, CFSTR("VendorID")) == dev->vendor && number(s, CFSTR("ProductID")) == dev->product);
  property(s, CFSTR("PhysicalDeviceUniqueID"), dev->uuid);
  property(s, CFSTR("Product"), dev->name);
  property(s, CFSTR("GameControllerCategory"), category);
  property(s, CFSTR("Transport"), dev->flags & 4 ? "Bluetooth" : dev->flags & 8 ? "USB" : "Virtual");
  io_object_t notifier;
  CHECK(!IOServiceAddInterestNotification(notifications, s, "IOGeneralInterest", interest, &terminations, &notifier));
  CHECK(!IOServiceOpen(s, mach_task_self(), 0x65737563, &pad.connection));
  mach_vm_address_t addr = 0;
  mach_vm_size_t size = 0;
  CHECK(!IOConnectMapMemory64(pad.connection, 0, mach_task_self(), &addr, &size, kIOMapAnywhere));
  pad.queue = (IODataQueueMemory*)addr;
  CHECK(pad.queue && size >= sizeof *pad.queue && pad.queue->queueSize <= size - DATA_QUEUE_MEMORY_HEADER_SIZE);
  pad.notify = IODataQueueAllocateNotificationPort();
  CHECK(pad.notify && !IOConnectSetNotificationPort(pad.connection, 0, pad.notify, 0));
  return pad;
}

// The queue's 28-byte header and either extended game controller data (16.16)
// or a keyboard event on the controller's consumer collection.
struct Event {
  uint64_t timestamp, sender;
  uint32_t options, attribute_length, count;
  uint32_t size, type, event_options, depth;
  union {
    struct {
      uint32_t profile;
      int32_t dpad[4], face[4], sticks[4], l1, l2, r1, r2;
      uint32_t clicks;
      int32_t extra[6];
    } pad;
    struct {
      uint16_t page, usage;
      uint32_t down, flags, presses;
    } key;
  };
} __attribute__((packed));

static struct Event next(struct Pad* p, unsigned type) {
  // In particular the state buffered before open must wake the new reader.
  if (!p->time) {
    struct { mach_msg_header_t h; mach_msg_max_trailer_t trailer; } msg;
    CHECK(!mach_msg(&msg.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof msg, p->notify, 2000, MACH_PORT_NULL));
  }
  for (int i = 0; i < 200 && !IODataQueueDataAvailable(p->queue); ++i) usleep(5000);
  struct Event e;
  uint32_t size = sizeof e;
  CHECK(!IODataQueueDequeue(p->queue, &e, &size) && size == 28 + (type == 35 ? 112 : 32));
  CHECK(e.size == size - 28 && e.count == 1 && !e.attribute_length && e.type == type);
  CHECK(e.sender == p->sender && e.timestamp && e.timestamp >= p->time);
  p->time = e.timestamp;
  return e;
}
static void state(struct Pad* p, unsigned buttons, const float axes[6]) {
  struct Event e = next(p, 35);
  CHECK(e.pad.profile == 1 && e.pad.clicks == ((buttons >> 8) & 3));
  const unsigned xyab[] = {2, 3, 0, 1};
  for (unsigned i = 0; i < 4; ++i) {
    CHECK(e.pad.dpad[i] == ((buttons >> (12 + i)) & 1) * 65536);
    CHECK(e.pad.face[i] == ((buttons >> xyab[i]) & 1) * 65536);
    CHECK(e.pad.sticks[i] == axes[i] * 65536);
  }
  CHECK(e.pad.l1 == ((buttons >> 4) & 1) * 65536 && e.pad.r1 == ((buttons >> 5) & 1) * 65536);
  CHECK(e.pad.l2 == axes[4] * 65536 && e.pad.r2 == axes[5] * 65536);
}
static void key(struct Pad* p, unsigned usage, unsigned down) {
  struct Event e = next(p, 3);
  CHECK(e.key.page == 0x0c && e.key.usage == usage && e.key.down == down);
}

static kern_return_t output(struct Pad* p, CFStringRef key, int value) {
  CFNumberRef n = CFNumberCreate(NULL, kCFNumberIntType, &value);
  // The firmware exports the setter used by GamepadOutput, but the SDK marks it macOS-only.
  kern_return_t (*set)(io_registry_entry_t, CFStringRef, CFTypeRef) = dlsym(RTLD_DEFAULT, "IORegistryEntrySetCFProperty");
  CHECK(set);
  kern_return_t result = set(p->service, key, n);
  CFRelease(n);
  return result;
}
static void light(struct Pad* p, unsigned player) {
  uint64_t args[] = {8, 0x4f + player, 1};
  CHECK(!IOConnectCallScalarMethod(p->connection, 3, args, 3, NULL, NULL));
}
static void feedback(int fd, const char* tag, unsigned slot, unsigned value, unsigned pulse) {
  struct Header h = receive(fd, tag);
  CHECK(h.slot == slot && h.a == value && h.b == pulse);
}

typedef struct __IOHIDEvent* HID;
HID IOHIDEventCreateWithBytesInternal(CFAllocatorRef, const uint8_t*, CFIndex);
uint32_t IOHIDEventGetType(HID);
uint64_t IOHIDEventGetSenderID(HID);
CFIndex IOHIDEventGetIntegerValue(HID, uint32_t);
double IOHIDEventGetFloatValue(HID, uint32_t);
CFArrayRef IOHIDEventGetChildren(HID);

static HID collection(struct Pad* p, unsigned type, unsigned childType) {
  for (int i = 0; i < 200 && !IODataQueueDataAvailable(p->queue); ++i) usleep(5000);
  uint8_t bytes[512];
  uint32_t size = sizeof bytes;
  CHECK(!IODataQueueDequeue(p->queue, bytes, &size));
  HID e = IOHIDEventCreateWithBytesInternal(NULL, bytes, size);
  CHECK(e && IOHIDEventGetSenderID(e) == p->sender && IOHIDEventGetType(e) == type);
  CFArrayRef children = IOHIDEventGetChildren(e);
  CHECK(children && CFArrayGetCount(children) == 1);
  HID child = (HID)CFArrayGetValueAtIndex(children, 0);
  CHECK(IOHIDEventGetType(child) == childType && IOHIDEventGetSenderID(child) == p->sender);
  HID vendor = type == 1 ? e : child;
  CHECK(IOHIDEventGetIntegerValue(vendor, 0x10000) == 0xff00);
  CHECK(IOHIDEventGetIntegerValue(vendor, 0x10001) == (type == 1 ? 0x3b : 0x43));
  return e;
}

static void sensor(int fd, unsigned sensor, float x) {
  struct { char tag[4]; uint32_t index; float xyz[3]; } data = {"IDGS", 1 << 24 | sensor, {x, -.5f, 1}};
  CHECK(write(fd, &data, sizeof data) == sizeof data);
}
static void motion(struct Pad* p, unsigned type) {
  HID e = collection(p, 1, type);
  HID child = (HID)CFArrayGetValueAtIndex(IOHIDEventGetChildren(e), 0);
  CHECK(IOHIDEventGetFloatValue(child, type << 16) == .25);
  CHECK(IOHIDEventGetFloatValue(child, (type << 16) + 1) == -.5);
  CHECK(IOHIDEventGetFloatValue(child, (type << 16) + 2) == 1);
  CFRelease(e);
}
static void touch(int fd, unsigned mask) {
  struct { char tag[4]; uint32_t state; float xy[4]; } data = {"IDGT", 1 << 24 | mask, {-.5f, .75f, 1, -.25f}};
  CHECK(write(fd, &data, sizeof data) == sizeof data);
}

// Decode through the firmware's GameController adapter, not a copy of the encoder.
static void extended(struct Pad* p, unsigned contacts, unsigned paddles, int held) {
  HID e = collection(p, 35, 1);
  Class cls = objc_getClass("_GCGamepadEventHID");
  CHECK(cls);
  id obj = ((id (*)(Class, SEL))objc_msgSend)(cls, sel_registerName("alloc"));
  obj = ((id (*)(id, SEL, HID))objc_msgSend)(obj, sel_registerName("initWithHIDEvent:"), e);
  CHECK(obj);
  SEL value = sel_registerName("floatValueForElement:");
  float (*field)(id, SEL, long long) = (void*)objc_msgSend;
  CHECK(field(obj, value, 4) == held && field(obj, value, 12) == held * .75f);
  CHECK(field(obj, value, 18) == held * .125f && field(obj, value, 19) == held * .625f);
  if (paddles) {
    for (int i = 0; i < 4; ++i) {
      CHECK(field(obj, value, 25 + i) == ((paddles >> i) & 1));
      CHECK(field(obj, value, 43 + i) == ((paddles >> i) & 1));
    }
  } else {
    CHECK(field(obj, value, 25) == (contacts & 1 ? .75f : 0));
    CHECK(field(obj, value, 27) == (contacts & 1 ? .5f : 0));
    CHECK(field(obj, value, 30) == (contacts & 2 ? .25f : 0));
    CHECK(field(obj, value, 32) == (contacts & 2 ? 1 : 0));
    CHECK(field(obj, value, 33) == !!(contacts & 4));
  }
  ((void (*)(id, SEL))objc_msgSend)(obj, sel_registerName("release"));
  CFRelease(e);
}

static void advanced(int fd) {
  CHECK(dlopen("/System/Library/Frameworks/GameController.framework/GameController", RTLD_NOW));
  struct Device dev = {"IDGD", 1, 0x054c, 0x0ce6, 1 | 2 | 16 | 128 | 256,
                       "4c794ad7-4dc9-4e7c-9c04-8fcfbcd48ec1", "Wireless Controller"};
  device(fd, &dev);
  struct Pad ps = open_pad(&dev, "gamepad1", "ps5");
  CHECK(number(ps.service, CFSTR("iDroidGamepadFlags")) == dev.flags);
  CHECK(number(ps.service, CFSTR("iDroidGamepadMotion")) == 1);
  CHECK(!output(&ps, CFSTR("iDroidGamepadColor"), 0x30abef));
  feedback(fd, "IDGC", 1, 0x30abef, 0);
  CHECK(number(ps.service, CFSTR("iDroidGamepadColor")) == 0x30abef);
  CHECK(!output(&ps, CFSTR("iDroidGamepadMotion"), 0));
  feedback(fd, "IDGE", 1, 0, 0);
  sensor(fd, 1, 1);
  barrier(fd);
  CHECK(!IODataQueueDataAvailable(ps.queue) && !number(ps.service, CFSTR("iDroidGamepadMotion")));
  CHECK(!output(&ps, CFSTR("iDroidGamepadMotion"), 1));
  feedback(fd, "IDGE", 1, 1, 0);
  sensor(fd, 2, NAN);
  sensor(fd, 3, 1);
  sensor(fd, 1, .25f);
  sensor(fd, 2, .25f);
  motion(&ps, 13);
  motion(&ps, 20);
  report(fd, 1, 1, sticks);
  extended(&ps, 0, 0, 1);
  touch(fd, 7);
  extended(&ps, 7, 0, 1);
  touch(fd, 2);
  extended(&ps, 2, 0, 1);
  dev.product = 0x09cc;
  device(fd, &dev);
  extended(&ps, 0, 0, 0);
  wait_callback();
  struct Pad ds4 = open_pad(&dev, "gamepad1", "ps4");
  CHECK(!output(&ps, CFSTR("iDroidGamepadColor"), 0x123456));
  CHECK(!output(&ps, CFSTR("iDroidGamepadMotion"), 0));
  barrier(fd);
  CHECK(number(ds4.service, CFSTR("iDroidGamepadColor")) == 0);
  CHECK(number(ds4.service, CFSTR("iDroidGamepadMotion")) == 1);
  dev.vendor = 0x045e;
  dev.product = 0x0b22;
  dev.flags = 1 | 32;
  device(fd, &dev);
  wait_callback();
  struct Pad elite = open_pad(&dev, "gamepad1", "xbox");
  sensor(fd, 1, 1);
  touch(fd, 7);
  CHECK(!output(&elite, CFSTR("iDroidGamepadColor"), 0x112233));
  barrier(fd);
  CHECK(!IODataQueueDataAvailable(elite.queue));
  for (unsigned i = 1; i <= 8; i <<= 1) {
    report(fd, 1, i << 20, rest);
    extended(&elite, 0, i, 0);
  }
  dev.vendor = 0x057e;
  dev.product = 0x200e;
  dev.flags = 1 | 64;
  device(fd, &dev);
  extended(&elite, 0, 0, 0);
  wait_callback();
  struct Pad pair = open_pad(&dev, "gamepad1", "switch");
  property(pair.service, CFSTR("JoyConControllerType"), "Pro Controller");
  device(fd, &(struct Device){.tag = "IDGD", .slot = 1});
  wait_callback();
  CHECK(terminations == 4);
}

int main(int argc, char** argv) {
  CHECK(argc == 2);
  int port = atoi(argv[1]);
  CHECK(port >= 40000 && port < 60000);
  struct sockaddr_in addr = {.sin_len = sizeof addr, .sin_family = AF_INET, .sin_port = htons(port),
                             .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  int probe = socket(AF_INET, SOCK_STREAM, 0);
  CHECK(probe >= 0 && !bind(probe, (struct sockaddr*)&addr, sizeof addr));
  close(probe);
  io_service_t screen = IOServiceGetMatchingService(0, IOServiceNameMatching("touchscreen"));
  io_connect_t conn;
  CHECK(screen && !IOServiceOpen(screen, mach_task_self(), 0x65737563, &conn));
  listen_for_pads();
  int fd = panel(&addr);
  struct Device first = {"IDGD", 0, 0x045e, 0x0b13, 5 | (79 << 16),
                         "fac6134c-769e-4959-b969-03dce91d547b", "Xbox Wireless Controller"};
  const struct Device second = {"IDGD", 3, 0x045e, 0x0b13, 5,
                                "ae577881-a3dd-424e-8be8-96c6b4ad505b", "Xbox Wireless Controller"};
  io_iterator_t cancelled;
  CHECK(!IOServiceAddMatchingNotification(notifications, "IOServiceFirstMatch", IOServiceNameMatching("gamepad"),
                                          matched, &attached, &cancelled));
  CHECK(!IOIteratorNext(cancelled));
  device(fd, &first);
  barrier(fd);
  CHECK(!IOObjectRelease(cancelled));  // leave the first match unread through subsequent hotplugs
  report(fd, 0, 1 | Share, rest);
  report(fd, 0, 0, rest);
  report(fd, 0, 0x9115 | Menu, sticks);
  barrier(fd);  // no queue or notification port yet
  struct Pad a = open_pad(&first, "gamepad", "xbox");
  CHECK(number(a.service, CFSTR("BatteryLevel")) == 78);
  state(&a, 1, rest);
  key(&a, 0xb2, 1);
  state(&a, 0, rest);
  key(&a, 0xb2, 0);
  state(&a, 0x9115, sticks);
  uint64_t stamp = a.time;
  key(&a, 0x204, 1);
  CHECK(a.time == stamp);
  device(fd, &second);
  struct Pad b = open_pad(&second, "gamepad3", "xbox");
  CHECK(a.sender != b.sender && a.queue != b.queue);
  report(fd, 3, 0x622a | Options, rest);
  state(&b, 0x622a, rest);
  key(&b, 0x209, 1);
  const float trigger[6] = {0, 0, 0, 0, 0, 1};
  report(fd, 3, 0x622a | Options, trigger);
  state(&b, 0x622a, trigger);

  // Refreshing a battery, repeating a report or changing only consumer keys
  // must not publish a new pad or synthesize a second stick sample.
  first.flags = 5 | (1 << 16);
  device(fd, &first);
  report(fd, 0, 0x9115 | Menu, sticks);
  report(fd, 0, 0x9115 | Home, sticks);
  key(&a, 0x204, 0);
  key(&a, 0x223, 1);
  CHECK(number(a.service, CFSTR("BatteryLevel")) == 0);
  CHECK(!IODataQueueDataAvailable(b.queue));

  CHECK(!output(&a, CFSTR("LEDMode"), 8));
  feedback(fd, "IDGL", 0, 4, 0);
  CHECK(!output(&a, CFSTR("LEDMode"), 9));
  feedback(fd, "IDGL", 0, 8, 0);
  light(&b, 3);
  feedback(fd, "IDGL", 3, 8, 0);
  CHECK(!output(&a, CFSTR("iDroidGamepadMotor"), 0x156));
  feedback(fd, "IDGV", 0, 0x5600, 0);
  CHECK(!output(&b, CFSTR("iDroidGamepadMotor"), 0x3ab));
  feedback(fd, "IDGV", 3, 0xab000000, 0);
  CHECK(!output(&b, CFSTR("iDroidGamepadMotor"), 0x10267));
  feedback(fd, "IDGV", 3, 0xab000000, 0x267);
  CHECK(!output(&b, CFSTR("iDroidGamepadMotor"), 0xff00));
  feedback(fd, "IDGV", 3, 0, 0);
  // Consecutive transient writes on different channels must both survive,
  // including when the panel writer wakes only after the second command.
  CHECK(!output(&b, CFSTR("iDroidGamepadMotor"), 0x10083));
  CHECK(!output(&b, CFSTR("iDroidGamepadMotor"), 0x101c1));
  feedback(fd, "IDGV", 3, 0, 0x83);
  feedback(fd, "IDGV", 3, 0, 0x1c1);
  CHECK(!output(&b, CFSTR("iDroidGamepadMotor"), 0x2ad));
  CHECK(!output(&b, CFSTR("iDroidGamepadMotor"), 0x200));
  struct Header tap = receive(fd, "IDGV");
  CHECK(tap.slot == 3);
  if (tap.a) {
    CHECK(tap.a == 0xad0000 && !tap.b);
    feedback(fd, "IDGV", 3, 0, 0);
  } else CHECK(tap.b == 0x2ad);
  CHECK(!output(&b, CFSTR("LEDMode"), 0));
  feedback(fd, "IDGL", 3, 0, 0);

  // Direct replacement, without an intervening detach. The old client still
  // owns its unread neutral report; the next inherits neither rumble nor LEDs.
  const struct Device other = {"IDGD", 0x80000100, 0x1234, 0xabcd, 9,
                               "03db43cb-2a56-447c-a2e4-55f0e732f88b", "USB Controller"};
  device(fd, &other);
  state(&a, 0, rest);
  key(&a, 0x223, 0);
  barrier(fd);
  wait_callback();
  CHECK(terminations == 1);
  struct Pad c = open_pad(&other, "gamepad", "mfi");
  CHECK(c.queue != a.queue);
  // The old filter can still have its entry and queue after replacement.
  CHECK(!output(&a, CFSTR("iDroidGamepadMotor"), 0x2aa));
  CHECK(!output(&a, CFSTR("LEDMode"), 9));
  light(&a, 2);
  CHECK(!IOServiceClose(a.connection));
  barrier(fd);
  for (int i = 0; i < 500; ++i) report(fd, 0, i & 1 ? 0 : 1, i & 1 ? rest : sticks);
  barrier(fd);
  for (int i = 0; i < 500; ++i) state(&c, i & 1 ? 0 : 1, i & 1 ? rest : sticks);
  report(fd, 0, 1 | Share, rest);
  state(&c, 1, rest);
  key(&c, 0xb2, 1);
  light(&c, 1);
  feedback(fd, "IDGL", other.slot, 2, 0);
  CHECK(!output(&c, CFSTR("iDroidGamepadMotor"), 0x41));
  feedback(fd, "IDGV", other.slot, 0x41, 0);

  // Another connection takes over the same controller. Neither stale reports
  // nor an old detach can change the new owner's state or receive its output.
  int replacement = panel(&addr);
  device(replacement, &second);
  state(&b, 0, rest);
  key(&b, 0x209, 0);
  report(replacement, 3, 8 | Home, sticks);
  state(&b, 8, sticks);
  key(&b, 0x223, 1);
  report(fd, 3, 2, rest);
  device(fd, &(struct Device){.tag = "IDGD", .slot = 3});
  barrier(fd);
  CHECK(!IODataQueueDataAvailable(b.queue));
  CHECK(!output(&b, CFSTR("iDroidGamepadMotor"), 0x24a));
  feedback(replacement, "IDGV", 3, 0x4a0000, 0);
  CHECK(!output(&b, CFSTR("LEDMode"), 6));
  feedback(replacement, "IDGL", 3, 1, 0);
  barrier(fd);

  device(fd, &(struct Device){.tag = "IDGD"});
  state(&c, 0, rest);
  key(&c, 0xb2, 0);
  wait_callback();
  CHECK(terminations == 2 && !IOServiceGetMatchingService(0, IOServiceNameMatching("gamepad")));
  // Even if a late motor command is accepted after detach it must not play.
  output(&c, CFSTR("iDroidGamepadMotor"), 0xee);
  barrier(fd);
  close(fd);
  report(replacement, 3, 4 | Home, sticks);
  state(&b, 4, sticks);
  close(replacement);
  state(&b, 0, rest);
  key(&b, 0x223, 0);
  wait_callback();
  CHECK(terminations == 3 && !IOServiceGetMatchingService(0, IOServiceNameMatching("gamepad3")));
  CHECK(!IODataQueueDataAvailable(b.queue) && !IODataQueueDataAvailable(c.queue));
  int extra = panel(&addr);
  terminations = 0;
  advanced(extra);
  close(extra);
  puts("done");
  return 0;
}
