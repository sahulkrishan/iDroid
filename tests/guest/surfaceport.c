// SPDX-License-Identifier: GPL-3.0-or-later

// A send right keeps the pixels alive after the creator releases the surface,
// and surface key-value attachments persist across processes.
#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurfaceRef.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

static int child_check(IOSurfaceID id) {
  IOSurfaceRef s = IOSurfaceLookup(id);
  if (!s) { puts("child IOSurfaceLookup failed"); return 10; }
  CFTypeRef v = IOSurfaceCopyValue(s, CFSTR("ParentKey"));
  if (!v || CFGetTypeID(v) != CFStringGetTypeID() || !CFEqual(v, CFSTR("ParentVal"))) {
    puts("child ParentKey mismatch");
    if (v) CFRelease(v);
    CFRelease(s);
    return 11;
  }
  CFRelease(v);
  IOSurfaceSetValue(s, CFSTR("ChildKey"), CFSTR("ChildVal"));
  IOSurfaceRemoveValue(s, CFSTR("ParentKey"));
  CFRelease(s);
  return 0;
}

int main(int argc, char** argv) {
  if (argc == 3 && strcmp(argv[1], "--child") == 0) {
    return child_check((IOSurfaceID)strtoul(argv[2], NULL, 10));
  }
  if (argc == 3 && strcmp(argv[1], "--pixels") == 0) {
    // Occupy the low slots closed by CLOEXEC_DEFAULT before the child's
    // first global-ID lookup. A stale descriptor now names /dev/null.
    int occupied[64];
    for (int i = 0; i < 64; ++i)
      if ((occupied[i] = open("/dev/null", O_RDONLY)) < 0) return 15;
    IOSurfaceRef s = IOSurfaceLookup((IOSurfaceID)strtoul(argv[2], NULL, 10));
    if (!s) return 12;
    if (IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL)) return 13;
    int result = memcmp(IOSurfaceGetBaseAddress(s), "parent", 6) ? 14 : 0;
    IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
    CFRelease(s);
    for (int i = 0; i < 64; ++i)
      if (close(occupied[i])) return 16;
    return result;
  }

  int bytes = 4096;
  CFNumberRef size = CFNumberCreate(NULL, kCFNumberIntType, &bytes);
  const void* keys[] = {kIOSurfaceAllocSize, kIOSurfaceIsGlobal};
  const void* vals[] = {size, kCFBooleanTrue};
  CFDictionaryRef props = CFDictionaryCreate(NULL, keys, vals, 2, &kCFTypeDictionaryKeyCallBacks,
                                             &kCFTypeDictionaryValueCallBacks);
  IOSurfaceRef surface = IOSurfaceCreate(props);
  CFRelease(props);
  CFRelease(size);
  if (!surface) { puts("create failed"); return 1; }
  IOSurfaceID id = IOSurfaceGetID(surface);

  // Verify cross-process IOSurface attachment persistence (set_value/get_value/remove_value)
  // via posix_spawn so the child gets a fresh IOSurfaceRootUserClient Mach connection.
  IOSurfaceSetValue(surface, CFSTR("ParentKey"), CFSTR("ParentVal"));
  char id_buf[32];
  snprintf(id_buf, sizeof id_buf, "%u", (unsigned)id);
  char* child_argv[] = {argv[0], (char*)"--child", id_buf, NULL};
  pid_t child = 0;
  int err = posix_spawn(&child, argv[0], NULL, NULL, child_argv, environ);
  if (err != 0) {
    printf("posix_spawn failed: %d\n", err);
    return 1;
  }
  int status = 0;
  if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    printf("child attachment check failed: status=%d\n", status);
    return 1;
  }
  CFTypeRef removed = IOSurfaceCopyValue(surface, CFSTR("ParentKey"));
  if (removed) { CFRelease(removed); puts("removed key still present"); return 1; }
  CFTypeRef child_val = IOSurfaceCopyValue(surface, CFSTR("ChildKey"));
  if (!child_val || CFGetTypeID(child_val) != CFStringGetTypeID() || !CFEqual(child_val, CFSTR("ChildVal"))) {
    puts("child key missing or wrong");
    return 1;
  }
  CFRelease(child_val);

  // GUI apps such as Terminal spawn children with CLOEXEC_DEFAULT. The GPU's
  // shared surface RAM must still be available after closing guest descriptors.
  if (IOSurfaceLock(surface, 0, NULL)) return 1;
  memcpy(IOSurfaceGetBaseAddress(surface), "parent", 6);
  IOSurfaceUnlock(surface, 0, NULL);
  posix_spawnattr_t attr;
  if (posix_spawnattr_init(&attr) || posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT)) return 1;
  child_argv[1] = (char*)"--pixels";
  err = posix_spawn(&child, argv[0], NULL, &attr, child_argv, environ);
  posix_spawnattr_destroy(&attr);
  if (err || waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    printf("CLOEXEC_DEFAULT surface check failed: spawn=%d status=%d\n", err, status);
    return 1;
  }

  // Verify IOSurfaceSetValues when two keys share the same CFStringRef (OSSerializeBinary ref).
  CFStringRef shared = CFSTR("SharedAttachmentVal");
  const void* skeys[] = {CFSTR("SharedA"), CFSTR("SharedB")};
  const void* svals[] = {shared, shared};
  CFDictionaryRef sdict = CFDictionaryCreate(NULL, skeys, svals, 2, &kCFTypeDictionaryKeyCallBacks,
                                             &kCFTypeDictionaryValueCallBacks);
  IOSurfaceSetValues(surface, sdict);
  CFRelease(sdict);
  IOSurfaceRemoveValue(surface, CFSTR("SharedA"));
  CFTypeRef sb = IOSurfaceCopyValue(surface, CFSTR("SharedB"));
  if (!sb || CFGetTypeID(sb) != CFStringGetTypeID() || !CFEqual(sb, shared)) {
    puts("shared ref key missing or corrupted after removing first key");
    return 1;
  }
  CFRelease(sb);

  mach_port_t port = IOSurfaceCreateMachPort(surface);
  CFRelease(surface);
  surface = IOSurfaceLookupFromMachPort(port);
  if (!surface || IOSurfaceGetID(surface) != id) { puts("lookup failed"); return 1; }
  CFRelease(surface);
  if (mach_port_deallocate(mach_task_self(), port)) return 1;
  if (IOSurfaceLookup(id)) { puts("surface still alive after last send right"); return 1; }
  puts("done");
  return 0;
}
