// SPDX-License-Identifier: GPL-3.0-or-later

// An isolated panel, real IOService callbacks and the firmware's queue decoder.
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IODataQueueClient.h>
#include <arpa/inet.h>
#include <errno.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "hidmouse:%d: %s failed\n", __LINE__, #x); exit(1); } } while (0)
typedef struct __IOHIDEvent* Event;
Event IOHIDEventCreateWithBytesInternal(CFAllocatorRef, const uint8_t*, CFIndex);
CFIndex IOHIDEventGetIntegerValue(Event, uint32_t);
double IOHIDEventGetFloatValue(Event, uint32_t);
uint64_t IOHIDEventGetTimeStamp(Event);
uint64_t IOHIDEventGetSenderID(Event);
uint32_t IOHIDEventGetType(Event);
CFArrayRef IOHIDEventGetChildren(Event);

struct Device {
  char tag[4];
  uint32_t slot, vendor, product, flags;
  char uuid[40], name[128];
};
struct Mouse {
  io_service_t service;
  io_connect_t connection;
  IODataQueueMemory* queue;
  uint64_t sender, time;
  unsigned buttons;
};

static int panel(struct sockaddr_in* addr) {
  for (int i = 0; i < 100; ++i) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(fd >= 0);
    struct timeval timeout = {.tv_sec = 2};
    CHECK(!setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout));
    if (!connect(fd, (struct sockaddr*)addr, sizeof *addr)) return fd;
    CHECK(errno == ECONNREFUSED);
    close(fd);
    usleep(10000);
  }
  exit(1);
}

static void report(int fd, unsigned slot, uint64_t ns, unsigned buttons, float dx, float dy, float sx, float sy) {
  struct {
    char time[4];
    uint32_t lo, hi, pad[2];
    char tag[4];
    uint32_t slot, buttons;
    float dx, dy, sx, sy;
    uint32_t reserved;
  } packet = {"IDTM", ns, ns >> 32, {0}, "IDMR", slot, buttons, dx, dy, sx, sy, 0};
  CHECK(write(fd, &packet, sizeof packet) == sizeof packet);
}

static io_service_t attached;
static int terminations;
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
static void property(io_service_t s, CFStringRef key, const char* value) {
  CFTypeRef v = IORegistryEntryCreateCFProperty(s, key, NULL, 0);
  char text[128];
  CHECK(v && CFGetTypeID(v) == CFStringGetTypeID() && CFStringGetCString(v, text, sizeof text, kCFStringEncodingUTF8));
  CHECK(!strcmp(text, value));
  CFRelease(v);
}
static void capabilities(struct Mouse* m, int buttons, int wheels) {
  CFTypeRef count = IORegistryEntryCreateCFProperty(m->service, CFSTR("HIDPointerButtonCount"), NULL, 0);
  int value;
  CHECK(count && CFNumberGetValue(count, kCFNumberIntType, &value) && value == buttons);
  CFRelease(count);
  CFStringRef names[] = {CFSTR("RelativePointer"), CFSTR("Scroll")};
  for (int i = 0; i < 2; ++i) {
    CFDictionaryRef group = IORegistryEntryCreateCFProperty(m->service, names[i], NULL, 0);
    CHECK(group);
    CFArrayRef elements = CFDictionaryGetValue(group, CFSTR("Elements"));
    CHECK(elements && CFArrayGetCount(elements) == (i ? wheels : buttons + 2));
    CFRelease(group);
  }
}

static struct Mouse open_mouse(const struct Device* dev) {
  wait_callback();
  struct Mouse m = {.service = attached};
  attached = 0;
  CHECK(m.service && !IORegistryEntryGetRegistryEntryID(m.service, &m.sender));
  property(m.service, CFSTR("PhysicalDeviceUniqueID"), dev->uuid);
  property(m.service, CFSTR("Product"), dev->name);
  property(m.service, CFSTR("Transport"), dev->flags & 4 ? "Bluetooth" : "USB");
  io_connect_t conn;
  CHECK(!IOServiceOpen(m.service, mach_task_self(), 0x65737563, &conn));
  m.connection = conn;
  mach_vm_address_t addr = 0;
  mach_vm_size_t size = 0;
  CHECK(!IOConnectMapMemory64(conn, 0, mach_task_self(), &addr, &size, kIOMapAnywhere));
  m.queue = (IODataQueueMemory*)addr;
  mach_port_t notify = IODataQueueAllocateNotificationPort();
  CHECK(notify && !IOConnectSetNotificationPort(conn, 0, notify, 0));
  return m;
}

static struct Mouse attach(int fd, const struct Device* dev) {
  CHECK(write(fd, dev, sizeof *dev) == sizeof *dev);
  return open_mouse(dev);
}

static void expect(struct Mouse* m, unsigned type, unsigned buttons, double x, double y) {
  for (int i = 0; i < 200 && !IODataQueueDataAvailable(m->queue); ++i) usleep(5000);
  uint8_t bytes[1024];
  uint32_t size = sizeof bytes;
  CHECK(!IODataQueueDequeue(m->queue, bytes, &size));
  Event e = IOHIDEventCreateWithBytesInternal(NULL, bytes, size);
  CHECK(e && IOHIDEventGetType(e) == type && IOHIDEventGetSenderID(e) == m->sender);
  CHECK(IOHIDEventGetTimeStamp(e) && IOHIDEventGetTimeStamp(e) >= m->time);
  m->time = IOHIDEventGetTimeStamp(e);
  CHECK(IOHIDEventGetFloatValue(e, type << 16) == x && IOHIDEventGetFloatValue(e, (type << 16) + 1) == y);
  if (type == 17) {
    CHECK(IOHIDEventGetIntegerValue(e, 0x110003) == buttons);
    CFArrayRef children = IOHIDEventGetChildren(e);
    unsigned changed = buttons ^ m->buttons;
    CHECK((children ? CFArrayGetCount(children) : 0) == __builtin_popcount(changed));
    for (int i = 0; changed; ++i) {
      Event b = (Event)CFArrayGetValueAtIndex(children, i);
      CHECK(IOHIDEventGetType(b) == 2 && IOHIDEventGetIntegerValue(b, 0x20000) == buttons);
      unsigned number = IOHIDEventGetIntegerValue(b, 0x20001);
      CHECK(number >= 1 && number <= 8);
      unsigned bit = 1u << (number - 1);
      CHECK((changed & bit) && IOHIDEventGetIntegerValue(b, 0x20004) == !!(buttons & bit));
      changed &= ~bit;
    }
    m->buttons = buttons;
  }
  CFRelease(e);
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
  IONotificationPortRef portRef = IONotificationPortCreate(0);
  CFRunLoopAddSource(CFRunLoopGetCurrent(), IONotificationPortGetRunLoopSource(portRef), kCFRunLoopDefaultMode);
  CFMutableDictionaryRef match = IOServiceMatching("IOHIDEventService");
  int page = 1;
  CFNumberRef p = CFNumberCreate(NULL, kCFNumberIntType, &page);
  CFDictionarySetValue(match, CFSTR("PrimaryUsagePage"), p);
  CFRelease(p);
  int usage = 2;
  CFNumberRef n = CFNumberCreate(NULL, kCFNumberIntType, &usage);
  CFDictionarySetValue(match, CFSTR("PrimaryUsage"), n);
  CFRelease(n);
  io_iterator_t it;
  CHECK(!IOServiceAddMatchingNotification(portRef, "IOServiceFirstMatch", match, matched, &attached, &it));
  CHECK(!IOIteratorNext(it));
  int fd = panel(&addr);
  const struct Device first = {"IDMD", 0, 0x1234, 0xabcd, 9, "3e2f395d-b569-450a-840a-465b60b126f5", "Composite Keyboard"};
  const struct Device second = {"IDMD", 1, 0x1234, 0xabcd, 0x525, "a0315c79-9652-4529-bf1b-fd73527fd4f0", "Composite Keyboard"};
  struct Mouse a = attach(fd, &first), b = attach(fd, &second);
  CHECK(a.sender != b.sender && a.queue != b.queue);
  io_connect_t other;
  CHECK(!IOServiceOpen(a.service, mach_task_self(), 0x65737563, &other));
  mach_vm_address_t duplicate = 0;
  mach_vm_size_t length = 0;
  CHECK(IOConnectMapMemory64(other, 0, mach_task_self(), &duplicate, &length, kIOMapAnywhere) == kIOReturnExclusiveAccess);
  CHECK(IOConnectSetNotificationPort(other, 0, IODataQueueAllocateNotificationPort(), 0) == kIOReturnExclusiveAccess);
  CHECK(!IOServiceClose(other));
  IONotificationPortRef delayed = IONotificationPortCreate(0);
  io_iterator_t terminated;
  CHECK(!IOServiceAddMatchingNotification(delayed, "IOServiceTerminate", IOServiceNameMatching("mouse"),
                                          matched, &attached, &terminated));
  CHECK(!IOIteratorNext(terminated));
  capabilities(&a, 8, 2);
  capabilities(&b, 5, 1);
  io_object_t notifier;
  CHECK(!IOServiceAddInterestNotification(portRef, a.service, "IOGeneralInterest", interest, &terminations, &notifier));
  // Guest uptime starts at ikernel boot, not at Android boot. Stamp a batch on
  // the panel server's clock, just as Android's MotionEvents are stamped.
  const char sample[20] = "IDTS";
  CHECK(write(fd, sample, sizeof sample) == sizeof sample);
  uint32_t header[4];
  CHECK(recv(fd, header, sizeof header, MSG_WAITALL) == sizeof header && !memcmp(header, "IDPW", 4));
  CHECK(recv(fd, header, sizeof header, MSG_WAITALL) == sizeof header && !memcmp(header, "IDTS", 4));
  uint64_t ns = ((uint64_t)header[2] << 32 | header[1]) - 100000000;
  report(fd, 0, ns, 255, 1.25f, -2.5f, 0, 0);
  report(fd, 0, ns, 255, 0, 0, 0, 0);  // duplicate button action
  report(fd, 1, ns, 1, 0, 0, 0, 0);
  report(fd, 0, ns + 20000000, 10, -.375f, .25f, .125f, -.0625f);
  report(fd, 0, ns, 10, 0, 0, -.5f, 1.f / 120);
  expect(&a, 17, 255, 1.25, -2.5);
  expect(&b, 17, 1, 0, 0);
  uint64_t start = a.time;
  expect(&a, 17, 10, -.375, .25);
  mach_timebase_info_data_t tb;
  mach_timebase_info(&tb);
  uint64_t delta = (a.time - start) * tb.numer / tb.denom;
  CHECK(delta > 19000000 && delta < 21000000);
  uint64_t last = a.time;
  expect(&a, 6, 0, -.125, -.0625);
  CHECK(a.time == last);
  expect(&a, 6, 0, .5, 546.0 / 65536);
  CHECK(a.time == last);
  const struct Device gone = {.tag = "IDMD"};
  CHECK(write(fd, &gone, sizeof gone) == sizeof gone);
  expect(&a, 17, 0, 0, 0);
  wait_callback();
  CHECK(terminations == 1 && !IOServiceGetMatchingService(0, IOServiceNameMatching("mouse")));
  CHECK(!IODataQueueDataAvailable(b.queue));
  struct Mouse previous = a;
  // A composite receiver activates on its first actual pointer sample. Even
  // a click released before the service opens must reach the new client.
  CHECK(write(fd, &first, sizeof first) == sizeof first);
  report(fd, 0, 0, 1, 2, -3, 0, 0);
  report(fd, 0, 0, 0, 0, 0, 1, -1);
  CHECK(write(fd, sample, sizeof sample) == sizeof sample);
  CHECK(recv(fd, header, sizeof header, MSG_WAITALL) == sizeof header && !memcmp(header, "IDTS", 4));
  a = open_mouse(&first);
  CHECK(a.queue != previous.queue);
  // Drain the termination only after the same physical mouse has reconnected.
  io_service_t old = IOIteratorNext(terminated);
  uint64_t oldID;
  CHECK(old && !IORegistryEntryGetRegistryEntryID(old, &oldID));
  CHECK(oldID == previous.sender && oldID != a.sender);
  CHECK(IOServiceOpen(old, mach_task_self(), 0x65737563, &other) == kIOReturnNoDevice);
  CHECK(!IOIteratorNext(terminated));
  IOObjectRelease(old);
  IOObjectRelease(terminated);
  IONotificationPortDestroy(delayed);
  expect(&a, 17, 1, 2, -3);
  expect(&a, 17, 0, 0, 0);
  expect(&a, 6, 0, -1, -1);
  CHECK(!IOServiceClose(previous.connection));  // delayed teardown must not affect the new mouse
  // A stalled EventService must not lose either the drag distance or the
  // final button-up, even after the burst buffer also starts coalescing.
  for (int i = 0; i < 2000; ++i) report(fd, 0, 0, 1, 1, -2, 0, 0);
  report(fd, 0, 0, 0, 0, 0, 0, 0);
  CHECK(write(fd, sample, sizeof sample) == sizeof sample);
  CHECK(recv(fd, header, sizeof header, MSG_WAITALL) == sizeof header && !memcmp(header, "IDTS", 4));
  double distance = 0;
  while (distance < 2000) {
    for (int i = 0; i < 200 && !IODataQueueDataAvailable(a.queue); ++i) usleep(5000);
    uint8_t bytes[1024];
    uint32_t length = sizeof bytes;
    CHECK(!IODataQueueDequeue(a.queue, bytes, &length));
    Event e = IOHIDEventCreateWithBytesInternal(NULL, bytes, length);
    CHECK(e && IOHIDEventGetType(e) == 17 && IOHIDEventGetIntegerValue(e, 0x110003) == 1);
    double dx = IOHIDEventGetFloatValue(e, 0x110000);
    CHECK(dx > 0 && IOHIDEventGetFloatValue(e, 0x110001) == -2 * dx);
    distance += dx;
    CFRelease(e);
  }
  CHECK(distance == 2000);
  a.buttons = 1;
  expect(&a, 17, 0, 0, 0);
  report(fd, 0, 0, 16, 0, 0, 0, 0);
  expect(&a, 17, 16, 0, 0);
  int replacement = panel(&addr);
  CHECK(write(replacement, &second, sizeof second) == sizeof second);
  expect(&b, 17, 0, 0, 0);
  report(fd, 1, 0, 3, 0, 0, 0, 0); // superseded connection
  close(fd);
  expect(&a, 17, 0, 0, 0);
  report(replacement, 1, 0, 8, 3, -4, 0, 0);
  expect(&b, 17, 8, 3, -4);
  close(replacement);
  expect(&b, 17, 0, 0, 0);
  puts("done");
  return 0;
}
