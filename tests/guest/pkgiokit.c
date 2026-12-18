// SPDX-License-Identifier: GPL-3.0-or-later

// An IOKit service of a package (kernel/iokit_package.h), from both ends in the guest: a
// child is the package's daemon on its Unix socket, and this process the client that
// matches the service, opens it and calls its methods through IOKitLib.
//
// Not one of scripts/test-guest.sh's: it needs the service published, which takes a
// manifest and a boot option. With build/guest/pkgiokit in the root and this manifest as
// /var/jb/Library/idroid/IOKitServices/dev.idroid.test.plist
//
//   <plist version="1.0"><dict>
//     <key>IOClass</key><string>dev_idroid_test_PackageService</string>
//     <key>Socket</key><string>/var/jb/tmp/pkgiokit.sock</string>
//     <key>Properties</key><dict><key>Answer</key><integer>42</integer></dict>
//   </dict></plist>
//
// run `fwprep job -root ROOT -packages` and then `ikernel --sileo ... /usr/local/bin/pkgiokit`.
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#define CLASS "dev_idroid_test_PackageService"
#define SOCKET "/var/jb/tmp/pkgiokit.sock"
#define MAGIC 0x534b4449u

struct header { uint32_t magic, kind, pid, code, scalars, bytes, scalars_wanted, bytes_wanted; };
struct answer { uint32_t magic; int32_t result; uint32_t scalars, bytes; };

static int all(int fd, void *p, size_t n, int out) {
  char *c = p;
  while (n) {
    ssize_t r = out ? write(fd, c, n) : read(fd, c, n);
    if (r <= 0) return 0;
    c += r;
    n -= (size_t)r;
  }
  return 1;
}

// The daemon: refuses clients of type 7; method 1 answers the scalars' sum and the
// structure turned around, method 2 with kIOReturnNotPermitted. Ends with its one client,
// with a status that says whether it was asked what was expected by the process expected.
static void daemon_serve(int listener, pid_t client) {
  int status = 0;
  for (int clients = 0; clients < 2; ++clients) {
    int fd = accept(listener, NULL, NULL);
    if (fd < 0) _exit(10);
    int opened = 0;
    static uint64_t scalars[16];
    static char bytes[1 << 16], turned[1 << 16];
    for (;;) {
      struct header h;
      if (!all(fd, &h, sizeof h, 0)) break;  // the client is gone
      if (h.magic != MAGIC || h.scalars > 16 || h.bytes > sizeof bytes || !all(fd, scalars, 8 * h.scalars, 0) ||
          !all(fd, bytes, h.bytes, 0)) _exit(11);
      if (h.pid != (uint32_t)client) status = 12;
      struct answer a = {MAGIC, 0, 0, 0};
      uint64_t sum = 0;
      if (h.kind == 1) {
        if (opened || h.bytes != strlen(CLASS) || memcmp(bytes, CLASS, h.bytes)) status = 13;
        opened = 1;
        if (h.code == 7) a.result = (int32_t)0xe00002c1;  // kIOReturnNotPrivileged
      } else if (h.kind == 2 && opened && h.code == 1) {
        for (uint32_t i = 0; i < h.scalars; ++i) sum += scalars[i];
        a.scalars = h.scalars_wanted ? 1 : 0;
        a.bytes = h.bytes < h.bytes_wanted ? h.bytes : h.bytes_wanted;
        for (uint32_t i = 0; i < a.bytes; ++i) turned[i] = bytes[h.bytes - 1 - i];
      } else if (h.kind == 2 && opened && h.code == 2) {
        a.result = (int32_t)0xe00002e2;  // kIOReturnNotPermitted
      } else {
        status = 14;
      }
      if (!all(fd, &a, sizeof a, 1) || (a.scalars && !all(fd, &sum, 8, 1)) || !all(fd, turned, a.bytes, 1)) break;
    }
    close(fd);
  }
  _exit(status);
}

static pid_t g_daemon;

static int fail(const char *what, long got) {
  printf("FAILED %s: %#lx\n", what, got);
  if (g_daemon > 0) kill(g_daemon, SIGKILL);  // or it would wait for a client that does not come
  unlink(SOCKET);
  return 1;
}

int main(void) {
  unlink(SOCKET);
  int listener = socket(AF_UNIX, SOCK_STREAM, 0);
  struct sockaddr_un un = {.sun_family = AF_UNIX};
  strlcpy(un.sun_path, SOCKET, sizeof un.sun_path);
  if (listener < 0 || bind(listener, (struct sockaddr *)&un, sizeof un) || listen(listener, 4)) return fail("the daemon's socket", 0);
  pid_t parent = getpid();
  pid_t child = fork();
  if (child == 0) daemon_serve(listener, parent);
  g_daemon = child;
  close(listener);

  io_service_t service = IOServiceGetMatchingService(0, IOServiceMatching(CLASS));
  if (!service) {
    return fail("no such service (is it published? see this file's head)", 0);
  }
  // Its properties are the manifest's.
  int32_t answer = 0;
  CFTypeRef number = IORegistryEntryCreateCFProperty(service, CFSTR("Answer"), NULL, 0);
  if (!number || CFGetTypeID(number) != CFNumberGetTypeID() || !CFNumberGetValue(number, kCFNumberSInt32Type, &answer) ||
      answer != 42)
    return fail("the manifest's property", answer);
  CFTypeRef client_class = IORegistryEntryCreateCFProperty(service, CFSTR("IOUserClientClass"), NULL, 0);
  if (!client_class || CFGetTypeID(client_class) != CFStringGetTypeID() ||
      !CFEqual(client_class, CFSTR(CLASS "UserClient")))
    return fail("IOUserClientClass", 0);

  // A client the daemon refuses gets the daemon's reason.
  io_connect_t refused = MACH_PORT_NULL;
  kern_return_t kr = IOServiceOpen(service, mach_task_self(), 7, &refused);
  if (kr != (kern_return_t)0xe00002c1) return fail("a refused client", kr);

  io_connect_t conn = MACH_PORT_NULL;
  kr = IOServiceOpen(service, mach_task_self(), 0, &conn);
  if (kr || !conn) return fail("IOServiceOpen", kr);

  // Scalars and a structure, in and out.
  const uint64_t in[3] = {30, 10, 2};
  uint64_t out[1] = {0};
  uint32_t nout = 1;
  char text[16] = {0};
  size_t size = sizeof text;
  kr = IOConnectCallMethod(conn, 1, in, 3, "abcdef", 6, out, &nout, text, &size);
  if (kr) return fail("IOConnectCallMethod", kr);
  if (nout != 1 || out[0] != 42) return fail("the scalar", (long)out[0]);
  if (size != 6 || memcmp(text, "fedcba", 6)) return fail("the structure", (long)size);

  // A structure larger than a message carries in line, both ways.
  static char big[20000], back[20000];
  for (size_t i = 0; i < sizeof big; ++i) big[i] = (char)('a' + i % 26);
  size = sizeof back;
  kr = IOConnectCallMethod(conn, 1, NULL, 0, big, sizeof big, NULL, NULL, back, &size);
  if (kr) return fail("a large structure", kr);
  if (size != sizeof big) return fail("a large structure's size", (long)size);
  for (size_t i = 0; i < sizeof big; ++i)
    if (back[i] != big[sizeof big - 1 - i]) return fail("a large structure's bytes", (long)i);

  // The daemon's own error is the client's.
  kr = IOConnectCallMethod(conn, 2, NULL, 0, NULL, 0, NULL, NULL, NULL, NULL);
  if (kr != (kern_return_t)0xe00002e2) return fail("the daemon's error", kr);

  // Closing is the end the daemon sees: it has served its two clients and says how.
  IOServiceClose(conn);
  int status = 0;
  if (waitpid(child, &status, 0) != child) return fail("the daemon's end", 0);
  g_daemon = 0;
  if (!WIFEXITED(status) || WEXITSTATUS(status)) return fail("what the daemon was asked", status);

  // Without its daemon the service is there and cannot be opened.
  kr = IOServiceOpen(service, mach_task_self(), 0, &conn);
  if (kr != (kern_return_t)0xe00002d8) return fail("open without the daemon", kr);  // kIOReturnNotReady

  unlink(SOCKET);
  puts("done");
  return 0;
}
