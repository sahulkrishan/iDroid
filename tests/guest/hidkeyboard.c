// SPDX-License-Identifier: GPL-3.0-or-later

// Drive the isolated panel from inside the guest and read the same queues as backboardd.
// scripts/run.sh /usr/local/bin/hidkeyboard supplies the private loopback port.
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IODataQueueClient.h>
#include <arpa/inet.h>
#include <errno.h>
#include <mach/mach.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "hidkeyboard:%d: %s failed\n", __LINE__, #x); exit(1); } } while (0)

struct Device {
  char magic[4];
  uint32_t slot, vendor, product, flags;
  char uuid[40], name[128];
};

struct Keyboard {
  io_service_t service;
  io_connect_t conn;
  IODataQueueMemory* queue;
  mach_port_t port;
  uint64_t sender, last;
};

static int number(io_service_t service, CFStringRef key) {
  CFTypeRef p = IORegistryEntryCreateCFProperty(service, key, NULL, 0);
  int n;
  CHECK(p && CFGetTypeID(p) == CFNumberGetTypeID() && CFNumberGetValue(p, kCFNumberIntType, &n));
  CFRelease(p);
  return n;
}

static void registry(struct Keyboard* k, const struct Device* device) {
  CFTypeRef p = IORegistryEntryCreateCFProperty(k->service, CFSTR("KeyboardEnabled"), NULL, 0);
  CHECK(p && CFEqual(p, device ? kCFBooleanTrue : kCFBooleanFalse));
  CFRelease(p);
  if (!device) return;
  CHECK(number(k->service, CFSTR("VendorID")) == device->vendor);
  CHECK(number(k->service, CFSTR("ProductID")) == device->product);
  p = IORegistryEntryCreateCFProperty(k->service, CFSTR("PhysicalDeviceUniqueID"), NULL, 0);
  char uuid[sizeof device->uuid];
  CHECK(p && CFStringGetCString(p, uuid, sizeof uuid, kCFStringEncodingUTF8) && !strcmp(uuid, device->uuid));
  CFRelease(p);
  p = IORegistryEntryCreateCFProperty(k->service, CFSTR("SupportsGlobeKey"), NULL, 0);
  CHECK(p && CFEqual(p, device->flags & 2 ? kCFBooleanTrue : kCFBooleanFalse));
  CFRelease(p);
  p = IORegistryEntryCreateCFProperty(k->service, CFSTR("Product"), NULL, 0);
  char name[sizeof device->name];
  CHECK(p && CFGetTypeID(p) == CFStringGetTypeID() && CFStringGetCString(p, name, sizeof name, kCFStringEncodingUTF8));
  CHECK(strcmp(name, device->name) == 0);
  CFRelease(p);
}

static IONotificationPortRef notifications;
static unsigned matches, removals;
static void matched(void* ref, io_iterator_t it) {
  io_service_t service;
  while ((service = IOIteratorNext(it))) {
    ++matches;
    IOObjectRelease(service);
  }
}
static void removed(void* ref, io_service_t service, natural_t message, void* arg) {
  CHECK(message == 0xe0000010);
  ++removals;
}
static void wait_for(unsigned added, unsigned gone) {
  for (int i = 0; i < 4 && (matches < added || removals < gone); ++i)
    CHECK(CFRunLoopRunInMode(kCFRunLoopDefaultMode, 2, true) == kCFRunLoopRunHandledSource);
  CHECK(matches == added && removals == gone);
}
static CFMutableDictionaryRef keyboards(void) {
  CFMutableDictionaryRef match = IOServiceMatching("IOHIDEventService");
  int page = 1, usage = 6;
  CFNumberRef p = CFNumberCreate(NULL, kCFNumberIntType, &page), u = CFNumberCreate(NULL, kCFNumberIntType, &usage);
  CFDictionarySetValue(match, CFSTR("PrimaryUsagePage"), p);
  CFDictionarySetValue(match, CFSTR("PrimaryUsage"), u);
  CFRelease(p);
  CFRelease(u);
  return match;
}

static struct Keyboard open_service(const char* name, unsigned page, unsigned usage) {
  struct Keyboard k = {0};
  k.service = IOServiceGetMatchingService(0, IOServiceNameMatching(name));
  CHECK(k.service && IOObjectConformsTo(k.service, "IOHIDEventDriver"));
  CHECK(number(k.service, CFSTR("PrimaryUsagePage")) == page && number(k.service, CFSTR("PrimaryUsage")) == usage);
  CHECK(!IORegistryEntryGetRegistryEntryID(k.service, &k.sender));
  io_object_t interest;
  CHECK(!IOServiceAddInterestNotification(notifications, k.service, "IOGeneralInterest", removed, NULL, &interest));
  CHECK(!IOServiceOpen(k.service, mach_task_self(), 0x65737563 /* esuc */, &k.conn));
  mach_vm_address_t addr = 0;
  mach_vm_size_t size = 0;
  CHECK(!IOConnectMapMemory64(k.conn, 0, mach_task_self(), &addr, &size, kIOMapAnywhere));
  k.queue = (IODataQueueMemory*)addr;
  CHECK(k.queue && size >= sizeof *k.queue && k.queue->queueSize <= size - DATA_QUEUE_MEMORY_HEADER_SIZE);
  k.port = IODataQueueAllocateNotificationPort();
  CHECK(k.port && !IOConnectSetNotificationPort(k.conn, 0, k.port, 0));
  return k;
}

static struct Keyboard open_keyboard(const char* name) {
  return open_service(name, 1, 6);
}

static void expect(struct Keyboard* k, unsigned page, unsigned usage, unsigned down) {
  // Require the first empty-to-nonempty notification even if the data is already there.
  // Later a notification may cover several events, or one we have already dequeued.
  if (!k->last || !IODataQueueDataAvailable(k->queue)) {
    do {
      struct { mach_msg_header_t h; mach_msg_max_trailer_t trailer; } msg;
      CHECK(!mach_msg(&msg.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof msg, k->port, 2000, MACH_PORT_NULL));
    } while (!IODataQueueDataAvailable(k->queue));
  }
  struct {
    uint64_t timestamp, sender;
    uint32_t options, attribute_length, event_count;  // 28-byte queue header
    uint32_t size, type, event_options;
    uint8_t depth, reserved[3];
    uint16_t page, usage;
    uint32_t down, flags, press_count;
  } __attribute__((packed)) e;
  uint32_t n = sizeof e;
  CHECK(!IODataQueueDequeue(k->queue, &e, &n) && n == sizeof e);
  CHECK(e.sender == k->sender && e.timestamp && e.timestamp >= k->last);
  CHECK(e.attribute_length == 0 && e.event_count == 1 && e.size == 32 && e.type == 3);
  CHECK(e.page == page && e.usage == usage && e.down == down);
  k->last = e.timestamp;
}

static void receive(int fd, uint32_t words[4]) {
  for (size_t have = 0; have < 16;) {
    ssize_t n = read(fd, (char*)words + have, 16 - have);
    CHECK(n > 0);
    have += n;
  }
}

static int panel(struct sockaddr_in* addr) {
  // The first HID open starts the listener on another thread.
  for (int i = 0; i < 100; ++i) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(fd >= 0);
    struct timeval limit = {.tv_sec = 2};
    CHECK(!setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit));
    CHECK(!setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof limit));
    if (!connect(fd, (struct sockaddr*)addr, sizeof *addr)) {
      uint32_t words[4];
      receive(fd, words);
      CHECK(!memcmp(words, "IDPW", 4));
      return fd;
    }
    CHECK(errno == ECONNREFUSED);
    close(fd);
    usleep(10000);
  }
  fprintf(stderr, "hidkeyboard: panel did not start\n");
  exit(1);
}

static void key(int fd, unsigned slot, unsigned page, unsigned usage, unsigned down) {
  uint64_t ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  struct {
    char time_tag[4];
    uint32_t low, high, reserved[2];
    char key_tag[4];
    uint32_t slot, page, usage, down;
  } msg = {"IDTM", (uint32_t)ns, ns >> 32, {0}, "IDKK", slot, page, usage, down};
  CHECK(write(fd, &msg, sizeof msg) == sizeof msg);
}

static void barrier(int fd) {
  const char packet[20] = "IDTS";
  uint32_t reply[4];
  CHECK(write(fd, packet, sizeof packet) == sizeof packet);
  receive(fd, reply);
  CHECK(!memcmp(reply, "IDTS", 4));
}

static void led(int fd, struct Keyboard* k, unsigned slot, unsigned usage, unsigned on, unsigned mask) {
  uint64_t input[] = {8, usage, on};
  CHECK(!IOConnectCallScalarMethod(k->conn, 3, input, 3, NULL, NULL));
  uint32_t words[4];
  // A newly attached device can first get its initial all-off state.
  for (int i = 0; i < 3; ++i) {
    receive(fd, words);
    CHECK(!memcmp(words, "IDKL", 4));
    if (words[2] || !mask) break;
  }
  CHECK(words[1] == slot && words[2] == mask);
}

int main(int argc, char** argv) {
  // Optional second run: --keyboard 7 ... /usr/local/bin/hidkeyboard boot
  int boot = argc == 3 && !strcmp(argv[1], "boot");
  CHECK(argc == 2 || boot);
  int port = atoi(argv[argc - 1]);
  CHECK(port >= 40000 && port < 60000);
  struct sockaddr_in addr = {.sin_len = sizeof addr, .sin_family = AF_INET, .sin_port = htons(port),
                             .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  // Before opening a service, refuse a port already owned by another panel.
  int probe = socket(AF_INET, SOCK_STREAM, 0);
  CHECK(probe >= 0 && !bind(probe, (struct sockaddr*)&addr, sizeof addr));
  close(probe);
  io_service_t screen = IOServiceGetMatchingService(0, IOServiceNameMatching("touchscreen"));
  io_connect_t conn;
  CHECK(screen && !IOServiceOpen(screen, mach_task_self(), 0x65737563, &conn));
  notifications = IONotificationPortCreate(0);
  CHECK(notifications);
  CFRunLoopAddSource(CFRunLoopGetCurrent(), IONotificationPortGetRunLoopSource(notifications), kCFRunLoopDefaultMode);
  int fd = panel(&addr);
  if (boot) {
    // A keyboard disappeared between kernel launch and the initial panel inventory.
    struct Keyboard old = open_keyboard("keyboard7");
    expect(&old, 7, 0x66, 1);
    const struct Device empty = {.magic = "IDKB", .slot = 7};
    CHECK(write(fd, &empty, sizeof empty) == sizeof empty);
    expect(&old, 7, 0x66, 0);
    wait_for(0, 1);
    removals = 0;
    CHECK(!IOServiceClose(old.conn));
  }
  CHECK(!IOServiceGetMatchingService(0, keyboards()));
  io_iterator_t it;
  CHECK(!IOServiceAddMatchingNotification(notifications, "IOServiceFirstMatch", keyboards(), matched, NULL, &it));
  CHECK(!IOIteratorNext(it));
  const struct Device first = {"IDKB", 0, 0x1234, 0x5678, 0x20a03, "81223fcc-28f4-487e-a5e5-d884cd140687", "Clavier été"};
  const struct Device second = {"IDKB", 1, 0x2345, 0x6789, 5, "3194d743-607f-40ba-aa98-da8fe29c8289", "Wireless Keys"};
  CHECK(write(fd, &first, sizeof first) == sizeof first);
  key(fd, 0, 7, 5, 1);
  key(fd, 0, 7, 5, 0);
  key(fd, 0, 7, 4, 1);
  barrier(fd);  // the entire tap precedes the queue and notification port
  wait_for(1, 0);
  struct Keyboard a = open_keyboard("keyboard");
  expect(&a, 7, 0x66, 1);
  expect(&a, 7, 5, 1);
  expect(&a, 7, 5, 0);
  expect(&a, 7, 4, 1);
  key(fd, 0, 7, 4, 0);
  expect(&a, 7, 4, 0);
  registry(&a, &first);
  CHECK(!IOServiceGetMatchingService(0, IOServiceNameMatching("keyboard1")));
  CHECK(write(fd, &second, sizeof second) == sizeof second);
  wait_for(2, 0);
  struct Keyboard b = open_keyboard("keyboard1");
  CHECK(a.sender != b.sender && a.queue != b.queue);
  expect(&b, 7, 0x66, 1);
  registry(&b, &second);
  registry(&a, &first);

  CHECK(number(a.service, CFSTR("HIDKeyboardSupportedModifiers")) == 0x92000a); // Fn, left Shift and Command
  const unsigned codes[] = {0xff0003, 0x0c00cd, 0x070090};
  for (size_t i = 0; i < sizeof codes / sizeof codes[0]; ++i) {
    unsigned code = codes[i];
    key(fd, 0, code >> 16, code & 0xffff, 1);
    key(fd, 0, code >> 16, code & 0xffff, 0);
    expect(&a, code >> 16, code & 0xffff, 1);
    expect(&a, code >> 16, code & 0xffff, 0);
  }

  // Stop consuming for longer than one full ring. Without another incoming
  // event the last release must still wake the reader and arrive in order.
  key(fd, 0, 7, 0xe1, 1);
  for (int i = 0; i < 1100; ++i) key(fd, 0, 7, 6, !(i & 1));
  key(fd, 0, 7, 0xe1, 0);
  barrier(fd);
  expect(&a, 7, 0xe1, 1);
  for (int i = 0; i < 1100; ++i) expect(&a, 7, 6, !(i & 1));
  expect(&a, 7, 0xe1, 0);

  // Command-C: neither a repeated down nor a stray up is another HID transition.
  key(fd, 0, 7, 0xe3, 1);
  struct Device changed = first;
  changed.flags ^= 2;
  CHECK(write(fd, &changed, sizeof changed) == sizeof changed);
  barrier(fd);
  registry(&a, &changed);
  key(fd, 0, 7, 6, 1);
  key(fd, 0, 7, 6, 1);
  key(fd, 0, 7, 6, 0);
  key(fd, 0, 7, 6, 0);
  key(fd, 0, 7, 0xe3, 0);
  expect(&a, 7, 0xe3, 1);
  expect(&a, 7, 6, 1);
  expect(&a, 7, 6, 0);
  expect(&a, 7, 0xe3, 0);
  key(fd, 0, 0x0c, 0x29d, 1);  // keyboard layout select
  key(fd, 0, 0x0c, 0x29d, 0);
  expect(&a, 0x0c, 0x29d, 1);
  expect(&a, 0x0c, 0x29d, 0);

  led(fd, &b, 1, 2, 1, 2);  // Caps Lock
  led(fd, &b, 1, 1, 1, 3);  // Num Lock, keeping Caps Lock
  led(fd, &a, 0, 3, 1, 4);  // Scroll Lock on the other keyboard
  led(fd, &b, 1, 2, 0, 1);

  // Both hold Shift. Losing one must release only its key, before disabling it.
  key(fd, 0, 7, 0xe1, 1);
  key(fd, 1, 7, 0xe1, 1);
  expect(&a, 7, 0xe1, 1);
  expect(&b, 7, 0xe1, 1);
  const struct Device gone = {.magic = "IDKB", .slot = 0};
  CHECK(write(fd, &gone, sizeof gone) == sizeof gone);
  expect(&a, 7, 0xe1, 0);
  expect(&a, 7, 0x66, 0);
  wait_for(2, 1);
  CHECK(!IOServiceGetMatchingService(0, IOServiceNameMatching("keyboard")));
  registry(&a, NULL);
  registry(&b, &second);
  key(fd, 1, 7, 4, 1);
  key(fd, 1, 7, 4, 0);
  expect(&b, 7, 4, 1);
  expect(&b, 7, 4, 0);
  // Replugging reuses a slot but not its event queue. Delayed close and LED
  // requests from the previous client must leave the new keyboard alone.
  CHECK(write(fd, &first, sizeof first) == sizeof first);
  wait_for(3, 1);
  struct Keyboard c = open_keyboard("keyboard");
  CHECK(c.queue != a.queue);
  registry(&a, NULL);
  CHECK(c.sender != a.sender);
  expect(&c, 7, 0x66, 1);
  uint64_t stale[] = {8, 1, 1};
  CHECK(!IOConnectCallScalarMethod(a.conn, 3, stale, 3, NULL, NULL));
  CHECK(!IOServiceClose(a.conn));
  led(fd, &c, 0, 2, 1, 2);
  key(fd, 0, 7, 5, 1);
  expect(&c, 7, 5, 1);
  // A new link can claim a slot before the previous link finishes disconnecting.
  int replacement = panel(&addr);
  CHECK(write(replacement, &second, sizeof second) == sizeof second);
  expect(&b, 7, 0xe1, 0);
  expect(&b, 7, 0x66, 0);
  expect(&b, 7, 0x66, 1);
  // Slot zero is still owned by fd. Its Caps Lock must never reach replacement.
  led(replacement, &b, 1, 3, 1, 4);
  led(fd, &c, 0, 1, 1, 3);
  close(fd);
  expect(&c, 7, 5, 0);
  expect(&c, 7, 0x66, 0);
  wait_for(3, 2);
  registry(&b, &second);
  key(replacement, 1, 7, 0xe1, 1);
  expect(&b, 7, 0xe1, 1);
  close(replacement);
  expect(&b, 7, 0xe1, 0);
  expect(&b, 7, 0x66, 0);
  wait_for(3, 3);
  registry(&b, NULL);
  CHECK(!IOServiceGetMatchingService(0, keyboards()));
  CHECK(!IODataQueueDataAvailable(c.queue) && !IODataQueueDataAvailable(b.queue));
  struct Keyboard buttons = open_service("buttons", 12, 1);
  int fallback = panel(&addr);
  const uint32_t enter[][5] = {{0x594b4449, 7, 0x28, 1, 0}, {0x594b4449, 7, 0x28, 0, 0}};
  CHECK(write(fallback, enter, sizeof enter) == sizeof enter);
  expect(&buttons, 7, 0x28, 1);
  expect(&buttons, 7, 0x28, 0);
  close(fallback);
  puts("done");
  return 0;
}
