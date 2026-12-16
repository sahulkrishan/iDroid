// SPDX-License-Identifier: GPL-3.0-or-later

// IOSurface sizes are in pixels. Each element of a tiled plane can cover multiple pixels.
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceRef.h>
#import <CoreVideo/CVPixelBuffer.h>
#import <stdio.h>

int main(void) {
  @autoreleasepool {
    NSDictionary *plane = @{
      (id)kIOSurfacePlaneWidth: @35, (id)kIOSurfacePlaneHeight: @33,
      (id)kIOSurfacePlaneElementWidth: @16, (id)kIOSurfacePlaneElementHeight: @16,
      (id)kIOSurfacePlaneBytesPerElement: @2048
    };
    NSDictionary *description = @{
      (id)kIOSurfaceWidth: @35, (id)kIOSurfaceHeight: @33,
      (id)kIOSurfacePlaneInfo: @[plane]
    };
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)description);
    if (!surface) return 1;
    size_t stride = IOSurfaceGetBytesPerRowOfPlane(surface, 0);
    size_t allocation = IOSurfaceGetAllocSize(surface);
    size_t rows = 3, minimum = 3 * 2048;
    BOOL valid = stride == minimum && allocation >= rows * stride && allocation < rows * stride + 16384;
    CFRelease(surface);
    if (!valid) {
      printf("unexpected tiled surface stride %zu allocation %zu\n", stride, allocation);
      return 1;
    }
    NSDictionary *formats = @{@(kCVPixelFormatType_64RGBAHalf): @8,
                              @(kCVPixelFormatType_128RGBAFloat): @16,
                              @(kCVPixelFormatType_TwoComponent32Float): @8,
                              @(kCVPixelFormatType_OneComponent16Half): @2};
    for (NSNumber *format in formats) {
      NSDictionary *desc = @{(id)kIOSurfaceWidth: @64, (id)kIOSurfaceHeight: @32,
                             (id)kIOSurfacePixelFormat: format};
      surface = IOSurfaceCreate((__bridge CFDictionaryRef)desc);
      if (!surface) return 1;
      size_t bytes = [formats[format] unsignedLongValue];
      BOOL correct = IOSurfaceGetBytesPerElement(surface) == bytes &&
                     IOSurfaceGetBytesPerRow(surface) >= bytes * 64 &&
                     IOSurfaceGetAllocSize(surface) >= 32 * IOSurfaceGetBytesPerRow(surface);
      CFRelease(surface);
      if (!correct) { printf("unexpected pixel layout %08x\n", format.unsignedIntValue); return 1; }
    }
    NSDictionary *fdesc = @{(id)kIOSurfaceWidth: @(1170.0), (id)kIOSurfaceHeight: @(2532.0),
                            (id)kIOSurfaceBytesPerElement: @4,
                            (id)kIOSurfacePixelFormat: @(kCVPixelFormatType_32BGRA)};
    surface = IOSurfaceCreate((__bridge CFDictionaryRef)fdesc);
    if (!surface) { puts("float double IOSurfaceCreate failed"); return 1; }
    if (IOSurfaceGetWidth(surface) != 1170 || IOSurfaceGetHeight(surface) != 2532) {
      printf("unexpected float dimensions %zux%zu\n",
             IOSurfaceGetWidth(surface), IOSurfaceGetHeight(surface));
      return 1;
    }
    CFRelease(surface);

    NSDictionary *f32desc = @{(id)kIOSurfaceWidth: @(64.0f), (id)kIOSurfaceHeight: @(32.0f),
                              (id)kIOSurfaceBytesPerElement: @4,
                              (id)kIOSurfacePixelFormat: @(kCVPixelFormatType_32BGRA)};
    surface = IOSurfaceCreate((__bridge CFDictionaryRef)f32desc);
    if (!surface) { puts("float32 IOSurfaceCreate failed"); return 1; }
    if (IOSurfaceGetWidth(surface) != 64 || IOSurfaceGetHeight(surface) != 32) {
      printf("unexpected float32 dimensions %zux%zu\n",
             IOSurfaceGetWidth(surface), IOSurfaceGetHeight(surface));
      return 1;
    }
    CFRelease(surface);
    puts("done");
    return 0;
  }
}
