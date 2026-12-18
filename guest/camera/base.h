// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <CoreFoundation/CoreFoundation.h>

// CMBaseObject layout observed at the iPhone14,7 capture provider boundary.
extern int CMDerivedObjectCreate(CFAllocatorRef, const void *, const void *,
                                 CFTypeRef *);
extern void *CMBaseObjectGetDerivedStorage(CFTypeRef);

typedef int (*CopyProperty)(CFTypeRef, CFStringRef, CFAllocatorRef,
                            CFTypeRef *);
typedef int (*SetProperty)(CFTypeRef, CFStringRef, CFTypeRef);
struct Base {
  uintptr_t version;
  size_t storage;
  void *equal;
  int (*invalidate)(CFTypeRef);
  void (*finalize)(CFTypeRef);
  void *description;
  CopyProperty copy;
  SetProperty set;
  void *barrier, *protocols;
};
struct Table {
  const void *reserved;
  const struct Base *base;
  const void *methods;
};
