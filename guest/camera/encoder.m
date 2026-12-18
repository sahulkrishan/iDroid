// SPDX-License-Identifier: GPL-3.0-or-later
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <sys/socket.h>
#include <unistd.h>

#include "base.h"

// VideoToolbox's local encoder interface, observed with a registered encoder
// and VTCompressionSession on iPhone14,7 (24B156). Only cameracaptured loads this ISP.
static const void *(*encoderClass)(void);
static OSStatus (*setAttributes)(void *, CFDictionaryRef);
static OSStatus (*emit)(void *, void *, OSStatus, VTEncodeInfoFlags, CMSampleBufferRef);

static atomic_uint configuring;

bool cameraEncoderStarting(void) {
  return atomic_load_explicit(&configuring, memory_order_relaxed) != 0;
}

struct Encoder {
  int socket;
  int width, height;
  void *session;
  CMVideoFormatDescriptionRef format;
  uint8_t *pixels;
  dispatch_queue_t queue;
  dispatch_semaphore_t slots;
  atomic_int failure;
};

static bool transfer(int fd, void *bytes, size_t count, bool sendFrame) {
  uint8_t *p = bytes;
  while (count) {
    // ikernel suppresses SIGPIPE on send when the Android codec disconnects.
    ssize_t n = sendFrame ? send(fd, p, count, 0) : read(fd, p, count);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    p += n;
    count -= n;
  }
  return true;
}

// Replies carry no frame identifiers. After a partial transfer the next reply
// can no longer be paired with a source timestamp.
static OSStatus failSession(struct Encoder *e, OSStatus status) {
  int first = 0;
  if (!atomic_compare_exchange_strong(&e->failure, &first, status)) return first;
  shutdown(e->socket, SHUT_RDWR);
  return status;
}

static int invalidate(CFTypeRef object) {
  struct Encoder *e = CMBaseObjectGetDerivedStorage(object);
  if (e->queue) dispatch_sync(e->queue, ^{});
  if (e->socket >= 0) close(e->socket);
  e->socket = -1;
  return 0;
}

static void finalize(CFTypeRef object) {
  struct Encoder *e = CMBaseObjectGetDerivedStorage(object);
  invalidate(object);
  if (e->format) CFRelease(e->format);
  if (e->slots) dispatch_release(e->slots);
  if (e->queue) dispatch_release(e->queue);
  free(e->pixels);
}

static bool configure(struct Encoder *e) {
  int fd = open("/dev/idroid-camera-encoder", O_RDWR | O_CLOEXEC);
  if (fd < 0) return false;
  e->socket = fd;
  struct timeval timeout = {2, 0};
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  uint32_t words[] = {htonl(e->width), htonl(e->height)};
  if (!transfer(fd, words, sizeof(words), true) || !transfer(fd, words, sizeof(words), false))
    return false;
  size_t sizes[] = {ntohl(words[0]), ntohl(words[1])};
  if (!sizes[0] || !sizes[1] || sizes[0] > UINT16_MAX || sizes[1] > UINT16_MAX) return false;
  NSMutableData *config = [NSMutableData dataWithLength:sizes[0] + sizes[1]];
  if (!transfer(fd, config.mutableBytes, config.length, false)) return false;
  const uint8_t *params[] = {config.bytes, (const uint8_t *)config.bytes + sizes[0]};
  return CMVideoFormatDescriptionCreateFromH264ParameterSets(NULL, 2, params, sizes, 4, &e->format) == 0;
}

static int start(CFTypeRef object, void *session, CMVideoDimensions size) {
  struct Encoder *e = CMBaseObjectGetDerivedStorage(object);
  e->width = size.width;
  e->height = size.height;
  e->session = session;
  // Decline before accepting any source frames so VT can try its software encoder.
  atomic_fetch_add_explicit(&configuring, 1, memory_order_relaxed);
  bool ready = configure(e);
  atomic_fetch_sub_explicit(&configuring, 1, memory_order_relaxed);
  if (!ready) return kVTVideoEncoderNotAvailableNowErr;
  e->pixels = malloc(1 + (size_t)e->width * e->height * 3 / 2);
  if (!e->pixels) return kVTAllocationFailedErr;
  e->queue = dispatch_queue_create("dev.idroid.camera.avc", DISPATCH_QUEUE_SERIAL);
  // Accept a full capture pool while the first encoded replies are pending.
  e->slots = dispatch_semaphore_create(6);
  NSDictionary *attributes = @{
    (id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
    (id)kCVPixelBufferWidthKey : @(size.width),
    (id)kCVPixelBufferHeightKey : @(size.height),
    (id)kCVPixelBufferIOSurfacePropertiesKey : @{}
  };
  return setAttributes(session, (CFDictionaryRef)attributes);
}

static bool sendPixel(struct Encoder *e, CVPixelBufferRef pixel, bool sync) {
  if (CVPixelBufferGetPixelFormatType(pixel) != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
      CVPixelBufferGetWidth(pixel) != e->width || CVPixelBufferGetHeight(pixel) != e->height ||
      CVPixelBufferLockBaseAddress(pixel, kCVPixelBufferLock_ReadOnly)) return false;
  e->pixels[0] = sync;
  uint8_t *p = e->pixels + 1;
  for (int i = 0; i < 2; ++i) {
    const uint8_t *src = CVPixelBufferGetBaseAddressOfPlane(pixel, i);
    size_t stride = CVPixelBufferGetBytesPerRowOfPlane(pixel, i);
    size_t rows = e->height >> i;
    for (size_t y = 0; y < rows; ++y) {
      memcpy(p, src + y * stride, e->width);
      p += e->width;
    }
  }
  CVPixelBufferUnlockBaseAddress(pixel, kCVPixelBufferLock_ReadOnly);
  return transfer(e->socket, e->pixels, p - e->pixels, true);
}

// Annex B can mix three- and four-byte start codes. MOV samples use four-byte lengths.
static size_t nextNAL(const uint8_t *p, size_t pos, size_t end) {
  while (pos + 3 <= end) {
    if (!p[pos] && !p[pos + 1] && (p[pos + 2] == 1 ||
        (!p[pos + 2] && pos + 3 < end && p[pos + 3] == 1))) return pos;
    ++pos;
  }
  return end;
}

static CMBlockBufferRef accessUnit(const uint8_t *p, size_t size) {
  CMBlockBufferRef block = NULL;
  if (CMBlockBufferCreateEmpty(NULL, 1, 0, &block)) return NULL;
  size_t offset = 0;
  while (offset < size) {
    if (nextNAL(p, offset, size) != offset) goto fail;
    size_t begin = offset + (p[offset + 2] == 1 ? 3 : 4);
    offset = nextNAL(p, begin, size);
    if (offset <= begin) goto fail;
    size_t count = offset - begin;
    uint32_t length = htonl(count);
    size_t at = CMBlockBufferGetDataLength(block);
    if (CMBlockBufferAppendMemoryBlock(block, NULL, count + 4, NULL, NULL, 0, count + 4, 0) ||
        CMBlockBufferReplaceDataBytes(&length, block, at, 4) ||
        CMBlockBufferReplaceDataBytes(p + begin, block, at + 4, count)) goto fail;
  }
  return block;
fail:
  CFRelease(block);
  return NULL;
}

static OSStatus receiveSample(struct Encoder *e, CMTime pts, CMTime duration,
                         CMSampleBufferRef *out) {
  uint32_t word;
  if (!transfer(e->socket, &word, sizeof(word), false))
    return kVTVideoEncoderMalfunctionErr;
  int32_t length = ntohl(word);
  size_t size = llabs(length);
  if (!size || size > 4 * 1024 * 1024) return kVTVideoEncoderMalfunctionErr;
  NSMutableData *bytes = [NSMutableData dataWithLength:size];
  if (!transfer(e->socket, bytes.mutableBytes, size, false)) return kVTVideoEncoderMalfunctionErr;
  CMBlockBufferRef block = accessUnit(bytes.bytes, size);
  if (!block) return kVTVideoEncoderMalfunctionErr;
  size_t count = CMBlockBufferGetDataLength(block);
  CMSampleTimingInfo timing = {duration, pts, kCMTimeInvalid};
  CMSampleBufferRef sample = NULL;
  OSStatus status = CMSampleBufferCreateReady(NULL, block, e->format, 1, 1, &timing, 1, &count, &sample);
  CFRelease(block);
  if (status) return status;
  if (length < 0) {
    CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sample, true);
    CFDictionarySetValue((CFMutableDictionaryRef)CFArrayGetValueAtIndex(attachments, 0),
                         kCMSampleAttachmentKey_NotSync, kCFBooleanTrue);
  }
  *out = sample;
  return 0;
}

static int encode(CFTypeRef object, void *source, CVPixelBufferRef pixel, CMTime pts, CMTime duration,
                  CFDictionaryRef options, VTEncodeInfoFlags *flags) {
  struct Encoder *e = CMBaseObjectGetDerivedStorage(object);
  bool sync = [((NSDictionary *)options)[(id)kVTEncodeFrameOptionKey_ForceKeyFrame] boolValue];
  // Don't stall upstream processing on a codec round trip. Bound the number
  // of outstanding replies and preserve submission order through flush.
  dispatch_semaphore_wait(e->slots, DISPATCH_TIME_FOREVER);
  OSStatus failure = atomic_load(&e->failure);
  if (!failure && !sendPixel(e, pixel, sync))
    failure = failSession(e, kVTVideoEncoderMalfunctionErr);
  if (failure) {
    dispatch_semaphore_signal(e->slots);
    return failure;
  }
  if (flags) *flags = kVTEncodeInfo_Asynchronous;
  dispatch_async(e->queue, ^{
    @autoreleasepool {
      CMSampleBufferRef sample = NULL;
      OSStatus status = atomic_load(&e->failure);
      if (!status) {
        status = receiveSample(e, pts, duration, &sample);
        if (status) status = failSession(e, status);
      }
      emit(e->session, source, status, kVTEncodeInfo_Asynchronous, sample);
      if (sample) CFRelease(sample);
      dispatch_semaphore_signal(e->slots);
    }
  });
  return 0;
}

static int complete(CFTypeRef object, CMTime until) {
  struct Encoder *e = CMBaseObjectGetDerivedStorage(object);
  dispatch_sync(e->queue, ^{});
  return atomic_load(&e->failure);
}

static int create(OSType type, CFAllocatorRef allocator, CFTypeRef *out) {
  static const struct Base base = {.version = 1, .storage = sizeof(struct Encoder),
                                  .invalidate = invalidate, .finalize = finalize};
  static const struct {
    uintptr_t version;
    typeof(start) *begin;
    typeof(encode) *frame;
    typeof(complete) *finish;
    void *supported, *properties, *serializable;
  } methods = {1, start, encode, complete, NULL, NULL, NULL};
  static const struct Table table = {NULL, &base, &methods};
  int rc = CMDerivedObjectCreate(allocator, &table, encoderClass(), out);
  if (!rc) {
    struct Encoder *e = CMBaseObjectGetDerivedStorage(*out);
    e->socket = -1;
    atomic_init(&e->failure, 0);
  }
  return rc;
}

__attribute__((constructor)) static void registerEncoder(void) {
  OSStatus (*reg)(OSType, CFDictionaryRef, typeof(create) *) = dlsym(RTLD_DEFAULT, "VTRegisterVideoEncoderWithInfo");
  encoderClass = dlsym(RTLD_DEFAULT, "VTVideoEncoderGetClassID");
  setAttributes = dlsym(RTLD_DEFAULT, "VTEncoderSessionSetPixelBufferAttributes");
  emit = dlsym(RTLD_DEFAULT, "VTEncoderSessionEmitEncodedFrame");
  if (!reg || !encoderClass || !setAttributes || !emit) return;
  @autoreleasepool {
    NSDictionary *info = @{@"VTRating": @500, @"VTIsHardwareAccelerated": @YES};
    reg(kCMVideoCodecType_H264, (CFDictionaryRef)info, create);
  }
}
