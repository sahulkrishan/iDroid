// SPDX-License-Identifier: GPL-3.0-or-later
// Check the built-in virtual panel through the guest framebuffer framework.
#include <CoreFoundation/CFNumber.h>
#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <mach/mach_time.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char** argv) {
  void* lib = dlopen("/System/Library/PrivateFrameworks/IOMobileFramebuffer.framework/IOMobileFramebuffer", RTLD_LAZY);
  if (!lib) return 1;
  int (*open_panel)(io_service_t, task_t, unsigned, void**) = dlsym(lib, "IOMobileFramebufferOpen");
  int (*is_main)(void*, bool*) = dlsym(lib, "IOMobileFramebufferIsMainDisplay");
  if (!open_panel || !is_main) return 2;
  io_service_t svc = IOServiceGetMatchingService(0, IOServiceMatching("IOMobileFramebufferShim"));
  void* screen = NULL;
  if (!svc || open_panel(svc, mach_task_self(), 0, &screen) || !screen) return 3;
  // Query what a real guest client sees, including OSSerialize/CF type conversion.
  CFTypeRef refresh = IORegistryEntryCreateCFProperty(svc, CFSTR("IOMFBDisplayRefresh"), NULL, 0);
  IOObjectRelease(svc);
  if (!refresh || CFGetTypeID(refresh) != CFDictionaryGetTypeID()) return 5;
  const int hz = argc > 1 ? atoi(argv[1]) : 60;
  if (hz < 10 || hz > 240) return 6;
  const CFStringRef keys[] = {CFSTR("displayMinRefreshInterval"), CFSTR("displayMaxRefreshInterval"),
                             CFSTR("displayMinRefreshIntervalMachTime"), CFSTR("displayMaxRefreshIntervalMachTime"),
                             CFSTR("displayRefreshStep"), CFSTR("displayRefreshStepMachTime")};
  mach_timebase_info_data_t tb;
  if (mach_timebase_info(&tb) || !tb.numer || !tb.denom) return 7;
  const int64_t ticks = (1000000000ull * tb.denom / tb.numer) / hz;
  const int64_t expected[] = {(1ull << 32) / hz, (1ull << 32) / hz, ticks, ticks, 0, 0};
  for (unsigned i = 0; i < sizeof keys / sizeof keys[0]; ++i) {
    CFTypeRef field = CFDictionaryGetValue((CFDictionaryRef)refresh, keys[i]);
    int64_t value = -1;
    if (!field || CFGetTypeID(field) != CFNumberGetTypeID() ||
        !CFNumberGetValue((CFNumberRef)field, kCFNumberSInt64Type, &value) || value != expected[i]) return 8;
  }
  CFRelease(refresh);
  printf("display refresh: %d Hz, %lld guest ticks\n", hz, (long long)ticks);
  bool primary = false;
  int result = is_main(screen, &primary);
  printf("main display: result=%d primary=%d\n", result, (int)primary);
  if (result || !primary) return 4;
  puts("done");
  return 0;
}
