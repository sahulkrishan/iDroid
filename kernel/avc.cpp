// SPDX-License-Identifier: GPL-3.0-or-later

// VideoToolbox decoders for the simulated iPhone and Mac. The callbacks below run on guest threads
// with guest TLS. Keep this translation unit freestanding: no host system calls,
// C++ runtime initialization, or host allocator. Ikernel provides the device fd.
//
// ABI sources: the CoreMedia, CoreVideo and VideoToolbox SDK interfaces and the
// CMBaseObject / VTVideoDecoder SPI declarations published by WebKit (r268805).
// On this arm64e cache CMBaseClassVersion is pointer-aligned. The emulator only
// selects this implementation for the cache and registration in kernel/avc.h.
#include "avc.h"
#include "log.h"

namespace idroid::avc {
namespace {
using Ref = void*;
using Size = unsigned long;
struct Dimensions {
  int width, height;
};
struct Table;
struct Video;
constexpr int kBadData = -12909, kUnsupported = -12910, kFailed = -12911;
constexpr unsigned kMaxBytes = 4 * 1024 * 1024, kCapacity = 64, k420v = 0x34323076;
constexpr unsigned kDoNotOutput = 2, kAsynchronous = 1, kDropped = 2;

using Factory = int (*)(unsigned, Ref, Ref*);
constexpr unsigned kX420 = 0x78343230;  // 10-bit video-range bi-planar YCbCr
constexpr bool packet_codec(unsigned codec) { return codec == kVp9 || codec == kAv1; }

template <class F>
F symbol(const char* name) {
  auto resolve = reinterpret_cast<Ref (*)(Ref, const char*)>(active.resolve);
  return reinterpret_cast<F>(resolve(reinterpret_cast<Ref>(-2), name));  // RTLD_DEFAULT
}

// Resolve once at creation. A missing interface leaves the original factory in charge.
struct Api {
  int (*open)(const char*, int);
  long (*send)(int, const void*, Size, int);
  long (*read)(int, void*, Size);
  int (*close)(int);
  int (*shutdown)(int, int);
  Ref (*malloc)(Size);
  void (*free)(Ref);
  Ref (*CFRetain)(Ref);
  void (*CFRelease)(Ref);
  Ref (*CFNumberCreate)(Ref, long, const void*);
  Ref (*CFDictionaryCreate)(Ref, Ref*, Ref*, long, Ref, Ref);
  Ref kCFTypeDictionaryKeyCallBacks, kCFTypeDictionaryValueCallBacks;
  Ref *kCVPixelBufferWidthKey, *kCVPixelBufferHeightKey, *kCVPixelBufferPixelFormatTypeKey;
  Ref* kCVPixelBufferIOSurfacePropertiesKey;
  int (*CMDerivedObjectCreate)(Ref, const Table*, Ref, Ref*);
  Video* (*CMBaseObjectGetDerivedStorage)(Ref);
  Dimensions (*CMVideoFormatDescriptionGetDimensions)(Ref);
  int (*getParameterSet)(Ref, Size, const uint8_t**, Size*, Size*, int*);
  Ref (*CMSampleBufferGetDataBuffer)(Ref);
  Size (*CMBlockBufferGetDataLength)(Ref);
  int (*CMBlockBufferCopyDataBytes)(Ref, Size, Size, void*);
  Ref (*VTVideoDecoderGetClassID)();
  int (*VTDecoderSessionSetPixelBufferAttributes)(Ref, Ref);
  Ref (*VTDecoderSessionGetPixelBufferPool)(Ref);
  int (*VTDecoderSessionEmitDecodedFrame)(Ref, Ref, int, unsigned, Ref);
  int (*CVPixelBufferPoolCreatePixelBuffer)(Ref, Ref, Ref*);
  unsigned (*CVPixelBufferGetPixelFormatType)(Ref);
  Size (*CVPixelBufferGetPlaneCount)(Ref);
  int (*CVPixelBufferLockBaseAddress)(Ref, Size);
  uint8_t* (*CVPixelBufferGetBaseAddressOfPlane)(Ref, Size);
  Size (*CVPixelBufferGetBytesPerRowOfPlane)(Ref, Size);
  Size (*CVPixelBufferGetHeightOfPlane)(Ref, Size);
  int (*CVPixelBufferUnlockBaseAddress)(Ref, Size);
  Ref (*CVPixelBufferGetIOSurface)(Ref);
  unsigned (*IOSurfaceGetID)(Ref);
  // Darwin arm64 passes the variadic ioctl argument on the stack. Place
  // it there as well as in x2 for the non-variadic syscall entry point.
  int (*ioctl)(int, Size, Ref, Ref, Ref, Ref, Ref, Ref, Ref);

  bool load(unsigned codec) {
#define RESOLVE(fn) \
  if (!(fn = symbol<decltype(fn)>(#fn))) return false
    RESOLVE(open);
    RESOLVE(send);
    RESOLVE(read);
    RESOLVE(close);
    RESOLVE(shutdown);
    RESOLVE(malloc);
    RESOLVE(free);
    RESOLVE(CFRetain);
    RESOLVE(CFRelease);
    RESOLVE(CFNumberCreate);
    RESOLVE(CFDictionaryCreate);
    RESOLVE(kCFTypeDictionaryKeyCallBacks);
    RESOLVE(kCFTypeDictionaryValueCallBacks);
    RESOLVE(kCVPixelBufferWidthKey);
    RESOLVE(kCVPixelBufferHeightKey);
    RESOLVE(kCVPixelBufferPixelFormatTypeKey);
    RESOLVE(kCVPixelBufferIOSurfacePropertiesKey);
    RESOLVE(CMDerivedObjectCreate);
    RESOLVE(CMBaseObjectGetDerivedStorage);
    RESOLVE(CMVideoFormatDescriptionGetDimensions);
    if (!packet_codec(codec)) {
      getParameterSet =
          symbol<decltype(getParameterSet)>(codec == kHevc ? "CMVideoFormatDescriptionGetHEVCParameterSetAtIndex"
                                                          : "CMVideoFormatDescriptionGetH264ParameterSetAtIndex");
      if (!getParameterSet) return false;
    }
    RESOLVE(CMSampleBufferGetDataBuffer);
    RESOLVE(CMBlockBufferGetDataLength);
    RESOLVE(CMBlockBufferCopyDataBytes);
    RESOLVE(VTVideoDecoderGetClassID);
    RESOLVE(VTDecoderSessionSetPixelBufferAttributes);
    RESOLVE(VTDecoderSessionGetPixelBufferPool);
    RESOLVE(VTDecoderSessionEmitDecodedFrame);
    RESOLVE(CVPixelBufferPoolCreatePixelBuffer);
    RESOLVE(CVPixelBufferGetPixelFormatType);
    RESOLVE(CVPixelBufferGetPlaneCount);
    RESOLVE(CVPixelBufferLockBaseAddress);
    RESOLVE(CVPixelBufferGetBaseAddressOfPlane);
    RESOLVE(CVPixelBufferGetBytesPerRowOfPlane);
    RESOLVE(CVPixelBufferGetHeightOfPlane);
    RESOLVE(CVPixelBufferUnlockBaseAddress);
    if (active.mac) {
      CVPixelBufferGetIOSurface = symbol<decltype(CVPixelBufferGetIOSurface)>("CVPixelBufferGetIOSurface");
      IOSurfaceGetID = symbol<decltype(IOSurfaceGetID)>("IOSurfaceGetID");
      ioctl = symbol<decltype(ioctl)>("ioctl");
    }
#undef RESOLVE
    return true;
  }

  int connect(unsigned codec) const {
    const char* path = codec == kVp9 ? kVp9Device : codec == kAv1 ? kAv1Device : codec == kHevc ? kHevcDevice : kDevice;
    return open(path, 2);  // O_RDWR
  }
};

struct Pending {
  Ref frame;
  unsigned tag, flags;
};

struct Video {
  Api api;
  Ref session, format;
  int fd;
  unsigned codec;
  bool stopped, changingFd, primeIsCra, skipRasl, surfaces;
  unsigned pixelFormat, rowBytes, temporalLimit;
  unsigned width, height, submitted, delivered;
  static constexpr Size kChunkRows = 32;
  uint8_t *bytes, *scratch, *prime;
  Size capacity, primingBytes;
  Pending pending[kCapacity];

  bool writeAll(const void* data, Size left) {
    auto p = static_cast<const uint8_t*>(data);
    while (left) {
      // ikernel's send path suppresses SIGPIPE on a disconnected session.
      long n = api.send(fd, p, left, 0);
      if (n <= 0) return false;
      left -= n;
      p += n;
    }
    return true;
  }
  bool readAll(void* data, Size left) {
    auto p = static_cast<uint8_t*>(data);
    while (left) {
      long n = api.read(fd, p, left);
      if (n <= 0) return false;
      left -= n;
      p += n;
    }
    return true;
  }
  bool put(uint32_t v) {
    v = __builtin_bswap32(v);
    return writeAll(&v, 4);
  }
  bool get(uint32_t& v) {
    if (!readAll(&v, 4)) return false;
    v = __builtin_bswap32(v);
    return true;
  }
  // Decode and drain own the fd. Invalidation can run concurrently, but must
  // never close a descriptor under a blocked reader or shut down a reused fd.
  bool cancelled() const { return __atomic_load_n(&stopped, __ATOMIC_ACQUIRE); }
  void lockFd() {
    while (__atomic_test_and_set(&changingFd, __ATOMIC_ACQUIRE)) asm volatile("yield");
  }
  void unlockFd() { __atomic_clear(&changingFd, __ATOMIC_RELEASE); }
  void stop() {
    __atomic_store_n(&stopped, true, __ATOMIC_RELEASE);
    lockFd();
    if (fd >= 0) api.shutdown(fd, 2);  // SHUT_RDWR, wake a blocked transfer
    unlockFd();
  }
  void close() {
    lockFd();
    int old = fd;
    fd = -1;
    unlockFd();
    if (old >= 0) api.close(old);
  }
  bool reconnect() {
    int next = api.connect(codec);
    if (next < 0) return false;
    lockFd();
    bool accept = !cancelled();
    if (accept) fd = next;
    unlockFd();
    if (!accept) api.close(next);
    return accept;
  }

  // AV1 and VP9 use the sample description record, not NAL parameter
  // sets. An elementary stream may carry its configuration in-band.
  bool sendRecord() {
    auto extension = symbol<Ref (*)(Ref, Ref)>("CMFormatDescriptionGetExtension");
    auto atoms = symbol<Ref*>("kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms");
    auto string = symbol<Ref (*)(Ref, const char*, uint32_t)>("CFStringCreateWithCString");
    auto value = symbol<Ref (*)(Ref, Ref)>("CFDictionaryGetValue");
    auto length = symbol<Size (*)(Ref)>("CFDataGetLength");
    auto data = symbol<const uint8_t* (*)(Ref)>("CFDataGetBytePtr");
    auto type = symbol<Size (*)(Ref)>("CFGetTypeID");
    auto dictType = symbol<Size (*)()>("CFDictionaryGetTypeID");
    auto dataType = symbol<Size (*)()>("CFDataGetTypeID");
    if (!extension || !atoms || !*atoms || !string || !value || !length || !data || !type || !dictType || !dataType)
      return false;
    Ref dict = extension(format, *atoms);
    if (!dict) return put(0);
    if (type(dict) != dictType()) return false;
    Ref key = string(nullptr, codec == kVp9 ? "vpcC" : "av1C", 0x08000100u);
    if (!key) return false;
    Ref record = value(dict, key);
    api.CFRelease(key);
    if (!record) return put(0);
    if (type(record) != dataType()) return false;
    Size n = length(record);
    return n <= 65535 && put(n) && (!n || (data(record) && writeAll(data(record), n)));
  }

  bool sendParameters() {
    bool hevc = codec == kHevc;
    const Size sets = hevc ? 3 : 2;  // VPS (HEVC only), SPS, PPS
    const uint8_t* params[3]{};
    Size sizes[3]{}, count = 1;
    for (Size i = 0; i < count; i++) {
      const uint8_t* data = nullptr;
      Size size = 0;
      int length = 0;
      if (api.getParameterSet(format, i, &data, &size, &count, &length) || length != 4 || count < sets ||
          count > (hevc ? 16 : 2) || size < 2 || size > 65535 || !data)
        return false;
      Size slot = i;
      if (hevc) {
        // hvcC may include prefix/suffix SEI alongside the decoder parameter sets.
        unsigned type = (data[0] >> 1) & 63;
        if (type == 39 || type == 40) continue;
        if (type < 32 || type > 34) return false;
        slot = type - 32;
      }
      if (params[slot]) return false;
      params[slot] = data;
      sizes[slot] = size;
    }
    for (Size i = 0; i < sets; i++)
      if (!params[i] || !put(sizes[i]) || !writeAll(params[i], sizes[i])) return false;
    return true;
  }

  bool configure() {
    auto dim = api.CMVideoFormatDescriptionGetDimensions(format);
    if (dim.width <= 0 || dim.height <= 0 || dim.width > 4096 || dim.height > 4096 ||
        dim.width * dim.height > 4096 * 2304 || ((dim.width | dim.height) & 1))
      return false;
    unsigned oldWidth = width, oldHeight = height;
    width = dim.width;
    height = dim.height;
    bool aerial = codec == kHevc && active.aerial;
    unsigned magic = aerial ? 0x49485632 : codec == kHevc ? 0x49485631 : codec == kVp9 ? 0x49565039
                     : codec == kAv1 ? 0x49414f31 : 0x49415631;
    surfaces = active.mac && api.CVPixelBufferGetIOSurface && api.IOSurfaceGetID && api.ioctl;
    if (surfaces) magic |= 0x80000000u;
    if (!put(magic) || !put(width) || !put(height)) return false;
    if (aerial && (!put(active.panel_width) || !put(active.panel_height))) return false;
    if (!(packet_codec(codec) ? sendRecord() : sendParameters())) return false;
    uint32_t status;
    if (!get(status) || (status != 0 && !(codec != kAvc && status == 10))) return false;
    if (aerial) {
      uint32_t limit, w, h;
      if (status != 0 || !get(limit) || !limit || limit > 7 || (temporalLimit && temporalLimit != limit) ||
          !get(w) || !get(h) || !w || !h || ((w | h) & 1) || w > width || h > height ||
          w * height != h * width || (oldWidth && (w != oldWidth || h != oldHeight)))
        return false;
      temporalLimit = limit;
      width = w;
      height = h;
    }
    // 重建会话时不能改变既有像素池的位深。P010 与 x420 的有效位均在高 10 位。
    unsigned next = status == 10 ? kX420 : k420v;
    if (pixelFormat && pixelFormat != next) return false;
    pixelFormat = next;
    rowBytes = width * (pixelFormat == kX420 ? 2 : 1);
    if (!scratch) scratch = static_cast<uint8_t*>(api.malloc(rowBytes * kChunkRows));
    return scratch != nullptr;
  }

  int attributes() {
    Ref keys[] = {*api.kCVPixelBufferWidthKey, *api.kCVPixelBufferHeightKey,
                  *api.kCVPixelBufferPixelFormatTypeKey, *api.kCVPixelBufferIOSurfacePropertiesKey};
    Ref values[] = {api.CFNumberCreate(nullptr, 3, &width), api.CFNumberCreate(nullptr, 3, &height),
                    api.CFNumberCreate(nullptr, 3, &pixelFormat),
                    // 相册取首帧时，CoreVideo 会向副本追加 IOSurface 属性，需保留键和值。
                    api.CFDictionaryCreate(nullptr, nullptr, nullptr, 0, api.kCFTypeDictionaryKeyCallBacks,
                                           api.kCFTypeDictionaryValueCallBacks)};
    Ref attrs = nullptr;
    if (values[0] && values[1] && values[2] && values[3])
      attrs = api.CFDictionaryCreate(nullptr, keys, values, 4, api.kCFTypeDictionaryKeyCallBacks,
                                     api.kCFTypeDictionaryValueCallBacks);
    for (auto v : values)
      if (v) api.CFRelease(v);
    if (!attrs) return kFailed;
    int rc = api.VTDecoderSessionSetPixelBufferAttributes(session, attrs);
    api.CFRelease(attrs);
    return rc;
  }

  // A single UHD P010 frame occupies nearly 24 MiB. Read tightly packed
  // planes straight into the locked pool buffer. For padded or discarded
  // pictures, a small batch of rows is enough.
  bool readRows(uint8_t* dst, Size stride, Size rows) {
    if (dst && stride == rowBytes) return readAll(dst, rows * rowBytes);
    while (rows) {
      Size n = rows < kChunkRows ? rows : kChunkRows;
      if (!readAll(scratch, n * rowBytes)) return false;
      if (dst) {
        for (Size i = 0; i < n; i++) __builtin_memcpy(dst + i * stride, scratch + i * rowBytes, rowBytes);
        dst += n * stride;
      }
      rows -= n;
    }
    return true;
  }

  int readImage(Ref buffer) {
    if (api.CVPixelBufferGetPixelFormatType(buffer) != pixelFormat ||
        api.CVPixelBufferGetPlaneCount(buffer) != 2 || api.CVPixelBufferLockBaseAddress(buffer, 0))
      return kFailed;
    int rc = 0;
    if (surfaces) {
      Ref surface = api.CVPixelBufferGetIOSurface(buffer);
      int transfer = -1;
      auto y = reinterpret_cast<uint64_t>(api.CVPixelBufferGetBaseAddressOfPlane(buffer, 0));
      auto uv = reinterpret_cast<uint64_t>(api.CVPixelBufferGetBaseAddressOfPlane(buffer, 1));
      if (surface && y && uv && api.CVPixelBufferGetBytesPerRowOfPlane(buffer, 0) == rowBytes &&
          api.CVPixelBufferGetBytesPerRowOfPlane(buffer, 1) == rowBytes &&
          api.CVPixelBufferGetHeightOfPlane(buffer, 0) >= height &&
          api.CVPixelBufferGetHeightOfPlane(buffer, 1) >= height / 2) {
        VideoSurface range{y, uv, api.IOSurfaceGetID(surface), rowBytes * height};
        transfer = api.ioctl(fd, kVideoSurface, &range, nullptr, nullptr, nullptr, nullptr, nullptr, &range);
      }
      if (transfer >= 0) {
        // The ioctl owns the entire transfer, including cancellation. Only
        // a failure before sending the mode byte can use the socket fallback.
        if (transfer != 0 || cancelled()) rc = kFailed;
        if (api.CVPixelBufferUnlockBaseAddress(buffer, 0)) rc = kFailed;
        return rc;
      }
      uint8_t fallback = 0;
      if (!writeAll(&fallback, 1)) rc = kFailed;
    }
    // 管道使用紧凑 NV12 或 P010，两平面按客体返回的行距分别写入。
    for (int p = 0; !rc && p < 2; p++) {
      auto dst = api.CVPixelBufferGetBaseAddressOfPlane(buffer, p);
      Size stride = api.CVPixelBufferGetBytesPerRowOfPlane(buffer, p);
      Size rows = p ? height / 2 : height;
      if (!dst || stride < rowBytes || api.CVPixelBufferGetHeightOfPlane(buffer, p) < rows ||
          !readRows(dst, stride, rows)) {
        rc = kFailed;
        break;
      }
    }
    if (api.CVPixelBufferUnlockBaseAddress(buffer, 0)) rc = kFailed;
    return rc;
  }

  int emit(Pending p) {
    Ref buffer = nullptr;
    int rc = 0;
    if (!p.frame || (p.flags & kDoNotOutput)) {
      if (surfaces) {
        uint8_t discard = 2;
        if (!writeAll(&discard, 1)) rc = kFailed;
      } else if (!readRows(nullptr, 0, height * 3 / 2)) rc = kFailed;
      if (!p.frame) return rc;  // reference frame replayed after a preview drain
    } else {
      Ref pool = api.VTDecoderSessionGetPixelBufferPool(session);
      if (!pool || api.CVPixelBufferPoolCreatePixelBuffer(nullptr, pool, &buffer) || !buffer)
        rc = kFailed;
      else
        rc = readImage(buffer);
    }
    int sent = api.VTDecoderSessionEmitDecodedFrame(session, p.frame, rc, buffer && !rc ? 0u : kDropped,
                                                    rc ? nullptr : buffer);
    if (buffer) api.CFRelease(buffer);
    return rc ? rc : sent;
  }

  int receive() {
    uint32_t tag;
    while (get(tag)) {
      if (!tag) return 0;
      Pending p = pending[tag % kCapacity];
      if (p.tag != tag) return kFailed;
      pending[tag % kCapacity] = {};
      ++delivered;
      if (int rc = emit(p)) return rc;
    }
    return kFailed;
  }

  // The reply stream has no resynchronization marker. Complete previously
  // accepted tokens once and never reuse this session after a partial transfer.
  int fail(int rc, unsigned current = 0) {
    stop();
    for (auto& slot : pending) {
      Pending p = slot;
      slot = {};
      if (p.frame && p.tag != current)
        api.VTDecoderSessionEmitDecodedFrame(session, p.frame, rc, kDropped, nullptr);
    }
    return rc;
  }

  int submit(Ref frame, unsigned flags, const uint8_t* data, Size n, unsigned* info) {
    unsigned tag = ++submitted;
    Pending& p = pending[tag % kCapacity];
    if (p.tag || !tag) return fail(kFailed);
    p = {frame, tag, flags};
    if (!put(n) || !put(tag) || !writeAll(data, n)) return fail(kFailed, tag);
    if (int rc = receive()) {
      bool emitted = p.tag != tag;
      fail(rc, tag);
      return emitted ? 0 : rc;
    }
    if (info && p.tag == tag) *info = kAsynchronous;
    return 0;
  }
};

// VideoToolbox owns the object and the frame tokens. A token must follow its
// input sample even when MediaCodec returns images in presentation order.
Video* video(Ref obj) {
  auto storage = symbol<Video* (*)(Ref)>("CMBaseObjectGetDerivedStorage");
  return storage(obj);
}
int invalidate(Ref obj) {
  Video& v = *video(obj);
  v.stop();
  return 0;
}
void finalize(Ref obj) {
  Video& v = *video(obj);
  v.close();
  v.api.free(v.scratch);
  v.api.free(v.bytes);
  v.api.free(v.prime);
  if (v.format) v.api.CFRelease(v.format);
}

int start(Ref obj, Ref session, Ref format) {
  Video& v = *video(obj);
  if (v.cancelled() || v.format) return kUnsupported;
  v.session = session;
  v.format = v.api.CFRetain(format);
  if (!v.configure()) return v.fail(kUnsupported);
  int rc = v.attributes();
  return rc ? v.fail(rc) : 0;
}

enum class Picture { Other, Idr, Cra, Rasl };

// Only the four-byte lengths advertised in the format description are accepted.
bool annexB(uint8_t* bytes, Size n, bool hevc, Picture& picture, unsigned& temporal) {
  bool seenVcl = false;
  for (Size pos = 0; pos < n;) {
    if (n - pos < 4) return false;
    uint32_t size;
    __builtin_memcpy(&size, bytes + pos, 4);
    size = __builtin_bswap32(size);
    if (!size || size > n - pos - 4) return false;
    if (hevc) {
      if (size < 2 || (bytes[pos + 4] & 0x80) || !(bytes[pos + 5] & 7)) return false;
      unsigned type = (bytes[pos + 4] >> 1) & 63;
      // AUD and SEI can precede the first slice. Classify the picture once.
      if (type < 32 && !seenVcl) {
        seenVcl = true;
        temporal = bytes[pos + 5] & 7;  // nuh_temporal_id_plus1
        if (type == 19 || type == 20) picture = Picture::Idr;
        if (type == 21) picture = Picture::Cra;
        if (type == 8 || type == 9) picture = Picture::Rasl;
      }
    } else if ((bytes[pos + 4] & 31) == 5) {
      picture = Picture::Idr;
    }
    uint32_t prefix = 0x01000000;
    __builtin_memcpy(bytes + pos, &prefix, 4);
    pos += 4 + size;
  }
  return true;
}

// CoreMedia's per-sample NotSync flag defaults to false. Consult it only
// at a packet-stream boundary, not on every frame. If a player supplies
// no attachments after draining a one-frame preview, keep replaying its
// saved reference so that an unmarked inter frame can follow it.
bool packetSync(Ref sample, bool havePreview) {
  auto attachments = symbol<Ref (*)(Ref, uint8_t)>("CMSampleBufferGetSampleAttachmentsArray");
  if (!attachments) return false;
  Ref array = attachments(sample, false);
  if (!array) return !havePreview;
  auto count = symbol<long (*)(Ref)>("CFArrayGetCount");
  auto item = symbol<Ref (*)(Ref, long)>("CFArrayGetValueAtIndex");
  auto get = symbol<Ref (*)(Ref, Ref)>("CFDictionaryGetValue");
  auto cfFalse = symbol<Ref*>("kCFBooleanFalse");
  if (!count || !item || !get || !cfFalse || !*cfFalse || count(array) != 1) return false;
  Ref dict = item(array, 0);
  if (!dict) return false;
  for (auto name : {"kCMSampleAttachmentKey_NotSync", "kCMSampleAttachmentKey_PartialSync",
                    "kCMSampleAttachmentKey_DependsOnOthers"}) {
    auto key = symbol<Ref*>(name);
    if (!key || !*key) return false;
    Ref value = get(dict, *key);
    if (value && value != *cfFalse) return false;
  }
  return true;
}

int decode(Ref obj, Ref frame, Ref sample, unsigned flags, unsigned* info) {
  Video& v = *video(obj);
  if (info) *info = 0;
  if (v.cancelled() || !v.format) return kFailed;
  Ref block = v.api.CMSampleBufferGetDataBuffer(sample);
  if (!block) return kBadData;
  Size n = v.api.CMBlockBufferGetDataLength(block);
  if (!n || n > kMaxBytes) return kBadData;
  if (n > v.capacity) {
    auto data = static_cast<uint8_t*>(v.api.malloc(n));
    if (!data) return kFailed;
    v.api.free(v.bytes);
    v.bytes = data;
    v.capacity = n;
  }
  Picture picture = Picture::Other;
  unsigned temporal = 0;
  if (v.api.CMBlockBufferCopyDataBytes(block, 0, n, v.bytes) ||
      (!packet_codec(v.codec) && !annexB(v.bytes, n, v.codec == kHevc, picture, temporal)))
    return kBadData;
  if (v.temporalLimit && temporal > v.temporalLimit)
    return v.api.VTDecoderSessionEmitDecodedFrame(v.session, frame, 0, kDropped, nullptr);

  // AVPlayer drains the initial preview before continuing the same session.
  // Re-prime the new codec without emitting the preview twice.
  bool access = picture == Picture::Idr || picture == Picture::Cra;
  if (packet_codec(v.codec) && (!v.submitted || v.fd < 0)) access = packetSync(sample, v.prime != nullptr);
  if (v.fd < 0) {
    if (!access && !v.prime) return v.fail(kFailed);
    if (!v.reconnect() || !v.configure()) return v.fail(kFailed);
    v.submitted = v.delivered = 0;
    if (!access) {
      v.skipRasl = v.primeIsCra;
      if (v.submit(nullptr, 0, v.prime, v.primingBytes, nullptr)) return kFailed;
    }
  }
  // 从 CRA 随机接入时，前导 RASL 可能依赖跳转前的参考帧。只在新链上跳过，
  // 顺播通过同一个 CRA 时仍须输出这些帧。跳过的帧不占用 Android 的待回传标签。
  if (access) v.skipRasl = picture == Picture::Cra && v.submitted == 0;
  if (v.skipRasl && picture == Picture::Rasl)
    return v.api.VTDecoderSessionEmitDecodedFrame(v.session, frame, 0, kDropped, nullptr);
  v.api.free(v.prime);
  v.prime = nullptr;
  if (access) {
    v.primeIsCra = picture == Picture::Cra;
    v.prime = static_cast<uint8_t*>(v.api.malloc(n));
    if (!v.prime) return v.fail(kFailed);
    __builtin_memcpy(v.prime, v.bytes, n);
    v.primingBytes = n;
  }
  return v.submit(frame, flags, v.bytes, n, info);
}

int finish(Ref obj) {
  Video& v = *video(obj);
  // A drain with no delayed frames must preserve the active reference chain.
  if (v.cancelled()) return kFailed;
  if (v.fd < 0 || v.delivered == v.submitted) return 0;
  int rc = v.put(0) ? v.receive() : kFailed;
  v.close();
  if (rc || v.submitted != v.delivered) return v.fail(rc ? rc : kFailed);
  return 0;
}

struct Base {
  Size version, size;
  Ref equal;
  int (*invalidate)(Ref);
  void (*finalize)(Ref);
  Ref description, copy, set, barrier, protocols;
};
struct Decoder {
  Size version;
  decltype(&start) startSession;
  decltype(&decode) decodeFrame;
  Ref supported, properties, serializable, accepts;
  decltype(&finish) finishDelayedFrames;
  Ref reserved[3];
};
struct Table {
  Ref reserved;
  const Base* base;
  const Decoder* video;
};
constexpr Base base = {1,       sizeof(Video), nullptr, invalidate, finalize,
                       nullptr, nullptr,       nullptr, nullptr,    nullptr};
constexpr Decoder decoder = {3, start, decode, nullptr, nullptr, nullptr, nullptr, finish, {}};
constexpr Table table = {nullptr, &base, &decoder};
}  // namespace

static int create_decoder(unsigned type, Ref allocator, Ref* out, unsigned codec) {
  auto original = reinterpret_cast<Factory>(codec == kHevc ? active.hevc_factory : active.factory);
  auto fallback = [&]() -> int { return original ? original(type, allocator, out) : kUnsupported; };
  Api api{};
  if (!api.load(codec)) return fallback();
  int fd = api.connect(codec);
  if (fd < 0) return fallback();
  int rc = api.CMDerivedObjectCreate(allocator, &table, api.VTVideoDecoderGetClassID(), out);
  if (rc) {
    api.close(fd);
    return rc;
  }
  Video* v = api.CMBaseObjectGetDerivedStorage(*out);
  *v = {};
  v->api = api;
  v->codec = codec;
  v->fd = fd;
  return 0;
}

int create(unsigned type, Ref allocator, Ref* out) { return create_decoder(type, allocator, out, kAvc); }
int create_hevc(unsigned type, Ref allocator, Ref* out) { return create_decoder(type, allocator, out, kHevc); }
static int create_vp9(unsigned type, Ref allocator, Ref* out) { return create_decoder(type, allocator, out, kVp9); }
static int create_av1(unsigned type, Ref allocator, Ref* out) { return create_decoder(type, allocator, out, kAv1); }

namespace {
void log_line(const char* msg, Size len) {
#ifdef __aarch64__
  register long x0 asm("x0") = kLogFd;
  register long x1 asm("x1") = reinterpret_cast<long>(msg);
  register long x2 asm("x2") = static_cast<long>(len);
  register long x8 asm("x8") = 64;  // Linux aarch64 __NR_write
  asm volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x8) : "memory");
#else
  (void)msg;
  (void)len;
#endif
}

bool register_rated_decoder(unsigned codec, Factory factory) {
  auto cfStr = symbol<Ref (*)(Ref, const char*, uint32_t)>("CFStringCreateWithCString");
  auto cfNum = symbol<Ref (*)(Ref, long, const void*)>("CFNumberCreate");
  auto cfDict = symbol<Ref (*)(Ref, Ref*, Ref*, long, Ref, Ref)>("CFDictionaryCreate");
  auto cfRel = symbol<void (*)(Ref)>("CFRelease");
  auto keyCb = symbol<Ref>("kCFTypeDictionaryKeyCallBacks");
  auto valCb = symbol<Ref>("kCFTypeDictionaryValueCallBacks");
  auto cfTrue = symbol<Ref*>("kCFBooleanTrue");
  if (!cfStr || !cfNum || !cfDict || !cfRel || !keyCb || !valCb || !cfTrue || !*cfTrue) return false;

  constexpr uint32_t kUtf8 = 0x08000100u;
  int32_t rating = 500;  // above AppleH264SW (200), VCPHEVC (default), and AppleVideoDecoder (400)
  Ref kRating = cfStr(nullptr, "VTRating", kUtf8);
  Ref kHw = cfStr(nullptr, "VTIsHardwareAccelerated", kUtf8);
  Ref kSandbox = cfStr(nullptr, "VTAllowSandboxedDecode", kUtf8);
  Ref vRating = cfNum(nullptr, 3 /*kCFNumberSInt32Type*/, &rating);
  Ref info = nullptr;
  if (kRating && kHw && kSandbox && vRating) {
    Ref keys[] = {kRating, kHw, kSandbox};
    Ref vals[] = {vRating, *cfTrue, *cfTrue};
    info = cfDict(nullptr, keys, vals, 3, keyCb, valCb);
  }
  if (kRating) cfRel(kRating);
  if (kHw) cfRel(kHw);
  if (kSandbox) cfRel(kSandbox);
  if (vRating) cfRel(vRating);
  if (!info) return false;

  auto reg = reinterpret_cast<int (*)(unsigned, Ref, Factory)>(active.registration);
  const bool ok = reg(codec, info, factory) == 0;
  cfRel(info);
  return ok;
}

void register_mac_decoders() {
  // macOS otherwise filters out VP9 before consulting our decoder factory.
  if (active.mac_codecs & kVp9) {
    auto enable = symbol<void (*)(unsigned)>("VTRegisterSupplementalVideoDecoderIfAvailable");
    if (enable) enable(0x76703039u /*vp09*/);
  }
  if ((active.mac_codecs & kAvc) && register_rated_decoder(0x61766331u /*avc1*/, create)) {
    registered.fetch_or(kAvc, std::memory_order_release);
    static constexpr char msg[] = "ikernel: registered Android AVC decoder for macOS\n";
    log_line(msg, sizeof(msg) - 1);
  }
  if ((active.mac_codecs & kHevc) && register_rated_decoder(0x68766331u /*hvc1*/, create_hevc)) {
    registered.fetch_or(kHevc, std::memory_order_release);
    static constexpr char msg[] = "ikernel: registered Android HEVC decoder for macOS\n";
    log_line(msg, sizeof(msg) - 1);
  }
  if ((active.mac_codecs & kVp9) && register_rated_decoder(0x76703039u /*vp09*/, create_vp9)) {
    registered.fetch_or(kVp9, std::memory_order_release);
    static constexpr char msg[] = "ikernel: registered Android VP9 decoder for macOS\n";
    log_line(msg, sizeof(msg) - 1);
  }
  if ((active.mac_codecs & kAv1) && register_rated_decoder(0x61763031u /*av01*/, create_av1)) {
    registered.fetch_or(kAv1, std::memory_order_release);
    static constexpr char msg[] = "ikernel: registered Android AV1 decoder for macOS\n";
    log_line(msg, sizeof(msg) - 1);
  }
}
}  // namespace

int register_ios_hevc(unsigned type, Ref info, void* original_factory) {
  auto reg = reinterpret_cast<int (*)(unsigned, Ref, Factory)>(active.registration);
  // Keep Apple's built-in VCPHEVCDecoder registered so ImageIO/CMPhoto HEIC still
  // images (including monochrome alpha channels and decoder property queries) fall
  // back to it instead of failing when create_hevc declines them.
  int rc = reg(type, info, reinterpret_cast<Factory>(original_factory));
  if (rc != 0) return rc;
  if (register_rated_decoder(0x68766331u /*hvc1*/, create_hevc)) {
    if (!(registered.fetch_or(kHevc, std::memory_order_release) & kHevc)) {
      static constexpr char kMsg[] = "ikernel: registered Android HEVC decoder\n";
      log_line(kMsg, sizeof(kMsg) - 1);
    }
  }
  return rc;
}

int mac_create_session(void* a0, void* a1, void* a2, void* a3, void* a4, void* a5, void* a6) {
  int expected = 0;
  if (mac_reg_state.compare_exchange_strong(expected, 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
    register_mac_decoders();
    mac_reg_state.store(2, std::memory_order_release);
  } else {
    while (mac_reg_state.load(std::memory_order_acquire) != 2) asm volatile("yield");
  }
  auto real_create =
      reinterpret_cast<int (*)(void*, void*, void*, void*, void*, void*, void*)>(active.create_session);
  return real_create(a0, a1, a2, a3, a4, a5, a6);
}
}  // namespace idroid::avc
