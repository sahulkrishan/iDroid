// SPDX-License-Identifier: GPL-3.0-or-later

#include "iosurface.h"

#include <mutex>
#include <new>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "gpu.h"
#include "ipc.h"
#include "log.h"
#include "memobj.h"
#include "path.h"
#include "shm.h"
#include "vm.h"

namespace idroid { extern char g_exe_path[1024]; }

namespace idroid::iosurface {
namespace {

constexpr int32_t kIOReturnBadArgument = static_cast<int32_t>(0xe00002c2);
constexpr int32_t kIOReturnNoMemory = static_cast<int32_t>(0xe00002bd);
constexpr int32_t kIOReturnNotFound = static_cast<int32_t>(0xe00002f0);
constexpr int32_t kIOReturnUnsupported = static_cast<int32_t>(0xe00002c7);

constexpr int kMaxSurfaces = 4096;
constexpr uint64_t kStatePage = vm::kPage;  // the shared state before the pixels
constexpr uint64_t kState2 = 0x2000;        // the second shared block (timestamps, ...)

// State every client reads through the pointer at reply + 8 (offsets from
// IOSurface.framework's accessors).
constexpr uint64_t kStRegistryId = 0x0, kStSeed = 0xc, kStUseCount = 0x18,
                   kStAttachSeed = 0x20, kStAttachSize = 0x28, kStDisplayable = 0x2d,
                   kStBulk = 0x34;  // the bulk attachments: kBulkAttachments bytes
// ikernel's own word at the state page's end, which no client reads: nonzero once the GPU was
// asked to work on the surface in place, so its CPU locks go to the GPU's host.
constexpr uint64_t kStOnGpu = kStatePage - 8;

struct Surface {
  bool used;
  uint32_t id;
  int32_t refs;  // client references in all processes (and one per port made for it)
  Props p;
  // In the surface RAM: its state page and pixels are the `ram_len` bytes from `ram_at`.
  bool in_ram;
  // No longer a surface (find passes it by): its part of the surface RAM is not given out
  // again until the GPU's host uses it no more.
  bool dying;
  bool on_gpu;  // the GPU was asked to work on it in place
  uint64_t ram_at, ram_len;
};

constexpr size_t kKvLockStripes = 64;
static_assert((kKvLockStripes & (kKvLockStripes - 1)) == 0);

// Space stripe locks 64 bytes apart so no two lock words share a cache line, without raising
// alignof(Table) past shm::alloc's 16-byte alignment. Never take a kv_locks stripe under g->lock.
struct KvStripe {
  shm::Lock lock;
  uint8_t pad[64 - sizeof(shm::Lock)];
};
static_assert(sizeof(KvStripe) == 64);

struct Table {
  shm::Lock lock;
  uint32_t next_id;
  Surface s[kMaxSurfaces];
  KvStripe kv_locks[kKvLockStripes];
};

Table* g;

// This process's mappings (g_local_lock: its threads make and drop them at the same time,
// the one that shows the display's swaps among them).
struct Local {
  uint32_t id;
  uint64_t addr, len;
  int refs;
  uint32_t busy;  // in-flight KV ops retaining this mapping across a concurrent detach
  bool in_ram;
  uint64_t ram_at;
};
struct OrphanMapping {
  uint64_t addr, len;
};
std::mutex g_local_lock;
std::vector<Local> g_local;
std::vector<OrphanMapping> g_fork_orphans;

void collect_fork_orphans_locked() {
  for (size_t i = g_local.size(); i > 0; --i) {
    Local& l = g_local[i - 1];
    l.busy = 0;
    if (l.refs <= 0) {
      g_fork_orphans.push_back({l.addr, l.len});
      g_local.erase(g_local.begin() + static_cast<long>(i - 1));
    }
  }
}

void file_of(uint32_t id, char* out, size_t cap) {
  snprintf(out, cap, "%s/ios-%u", path::shm_dir(), id);
}

void kv_file_of(uint32_t id, char* out, size_t cap) {
  snprintf(out, cap, "%s/ios-%u-kv", path::shm_dir(), id);
}

constexpr size_t kMaxKvStoreBytes = 4u << 20;

// Full OSSerializeBinary value tree so object references (type 12) can be resolved
// against the original stream before serializing standalone per-key attachment blobs.
struct OssVal {
  uint32_t type = 0;   // 1=dict, 2=array, 3=set, 4=number, 8=symbol, 9=string, 10=data, 11=bool
  uint32_t meta = 0;   // number bit-width or bool value
  size_t footprint = 0;
  int height = 0;
  uint64_t num = 0;
  std::vector<uint8_t> bytes;
  std::vector<OssVal> items;  // for dict: alternating key, val
};

// Bound both the expanded tree and the copies retained for later references.
// The in-memory representation includes vector headers as well as the wire data.
struct OssDecode {
  std::vector<OssVal> objects;
  size_t remaining = 4 * kMaxKvStoreBytes;

  bool reserve(size_t bytes) {
    if (bytes > remaining) return false;
    remaining -= bytes;
    return true;
  }
};

bool oss_decode_one(const uint8_t* buf, size_t len, size_t& off, int depth,
                    OssDecode& state, OssVal& out, bool* end_out) {
  if (depth > 16 || off > len || len - off < 4) return false;
  uint32_t hdr = 0;
  memcpy(&hdr, buf + off, 4);
  off += 4;
  *end_out = (hdr & 0x80000000u) != 0;
  uint32_t type = (hdr >> 24) & 0x7fu;
  uint32_t count = hdr & 0x00ffffffu;
  if (type == 12) {  // kOSSerializeObject: reference to earlier object
    if (count >= state.objects.size()) return false;
    const auto& prior = state.objects[count];
    // Ancestors have a slot, but no completed value yet.
    if (!prior.type || depth + prior.height > 16 || !state.reserve(prior.footprint)) return false;
    out = prior;
    return true;
  }
  if (!state.reserve(sizeof(OssVal))) return false;
  const size_t my_idx = state.objects.size();
  state.objects.emplace_back();
  out = OssVal{};
  out.type = type;
  switch (type) {
    case 1: {  // Dictionary: key-value pairs terminated by kOSSerializeEndCollection
      bool done = (count == 0);
      while (!done) {
        if (out.items.size() >= 4096) return false;
        OssVal k, v;
        bool ke = false;
        if (!oss_decode_one(buf, len, off, depth + 1, state, k, &ke)) return false;
        if (!oss_decode_one(buf, len, off, depth + 1, state, v, &done)) return false;
        out.items.push_back(std::move(k));
        out.items.push_back(std::move(v));
      }
      break;
    }
    case 2: case 3: {  // Array / Set: items terminated by kOSSerializeEndCollection
      bool done = (count == 0);
      while (!done) {
        if (out.items.size() >= 4096) return false;
        OssVal elem;
        if (!oss_decode_one(buf, len, off, depth + 1, state, elem, &done)) return false;
        out.items.push_back(std::move(elem));
      }
      break;
    }
    case 4:  // Number: 64-bit value (8 bytes)
      if (len - off < 8) return false;
      out.meta = count;
      memcpy(&out.num, buf + off, 8);
      off += 8;
      break;
    case 8: case 9: case 10: {  // Symbol / String / Data: count bytes padded to 4
      size_t padded = (static_cast<size_t>(count) + 3u) & ~3ull;
      if (padded > len - off || !state.reserve(count)) return false;
      out.bytes.assign(buf + off, buf + off + count);
      off += padded;
      break;
    }
    case 11:  // Boolean
      out.meta = count;
      break;
    default:
      return false;
  }
  out.footprint = sizeof(OssVal) + out.bytes.size();
  for (const auto& item : out.items) {
    out.footprint += item.footprint;
    out.height = std::max(out.height, item.height + 1);
  }
  if (!state.reserve(out.footprint)) return false;
  state.objects[my_idx] = out;
  return true;
}

void oss_emit_one(const OssVal& v, bool last, std::vector<uint8_t>& out) {
  auto push_u32 = [&](uint32_t w) {
    uint8_t b[4];
    memcpy(b, &w, 4);
    out.insert(out.end(), b, b + 4);
  };
  uint32_t end_bit = last ? 0x80000000u : 0u;
  switch (v.type) {
    case 1: {
      uint32_t pairs = static_cast<uint32_t>(v.items.size() / 2);
      push_u32(end_bit | (1u << 24) | pairs);
      for (size_t i = 0; i + 1 < v.items.size(); i += 2) {
        oss_emit_one(v.items[i], false, out);
        oss_emit_one(v.items[i + 1], i + 2 >= v.items.size(), out);
      }
      break;
    }
    case 2: case 3: {
      push_u32(end_bit | (v.type << 24) | static_cast<uint32_t>(v.items.size()));
      for (size_t i = 0; i < v.items.size(); ++i) {
        oss_emit_one(v.items[i], i + 1 == v.items.size(), out);
      }
      break;
    }
    case 4: {
      push_u32(end_bit | (4u << 24) | (v.meta & 0x00ffffffu));
      uint8_t b[8];
      memcpy(b, &v.num, 8);
      out.insert(out.end(), b, b + 8);
      break;
    }
    case 8: case 9: case 10: {
      push_u32(end_bit | (v.type << 24) | static_cast<uint32_t>(v.bytes.size() & 0x00ffffffu));
      out.insert(out.end(), v.bytes.begin(), v.bytes.end());
      while (out.size() & 3u) out.push_back(0);
      break;
    }
    case 11:
      push_u32(end_bit | (11u << 24) | (v.meta & 0x00ffffffu));
      break;
    default:
      break;
  }
}

std::vector<uint8_t> oss_serialize_standalone(const OssVal& v) {
  std::vector<uint8_t> blob;
  uint32_t magic = 0x000000d3u;
  blob.resize(4);
  memcpy(blob.data(), &magic, 4);
  oss_emit_one(v, true, blob);
  return blob;
}

bool oss_as_key(const OssVal& v, std::string& out) {
  if (v.type != 8 && v.type != 9) return false;
  size_t actual = v.bytes.size();
  while (actual > 0 && v.bytes[actual - 1] == 0) --actual;
  out.assign(reinterpret_cast<const char*>(v.bytes.data()), actual);
  return !out.empty();
}

struct KvEntry {
  std::string key;
  std::vector<uint8_t> val;
};

// Parse IOSurface set_value payload starting after the 12-byte IOSurfaceValueArgs header.
// Handles both single-key OSArray [value, key] (IOSurfaceSetValue) and bulk OSDictionary
// {key: value, ...} (IOSurfaceSetValues) in OSSerializeBinary format, resolving any
// internal object references so each stored value blob is self-contained.
bool oss_parse_set_value(const uint8_t* buf, size_t len, std::vector<KvEntry>& updates) {
  updates.clear();
  if (len < 12) return false;
  uint32_t magic = 0;
  memcpy(&magic, buf, 4);
  if (magic != 0x000000d3u && magic != 0x000000d4u) return false;
  size_t off = 4;
  OssDecode state;
  OssVal root;
  bool root_end = false;
  if (!oss_decode_one(buf, len, off, 0, state, root, &root_end)) return false;
  if (root.type == 2 && root.items.size() == 2) {  // [value, key]
    std::string key;
    if (!oss_as_key(root.items[1], key)) return false;
    updates.push_back({std::move(key), oss_serialize_standalone(root.items[0])});
    return true;
  }
  const OssVal* dict = nullptr;
  if (root.type == 1) {
    dict = &root;
  } else if (root.type == 2 && root.items.size() == 1 && root.items[0].type == 1) {
    dict = &root.items[0];
  }
  if (dict && !dict->items.empty() && dict->items.size() <= 4096) {  // {key: value, ...}
    for (size_t i = 0; i + 1 < dict->items.size(); i += 2) {
      std::string key;
      if (!oss_as_key(dict->items[i], key)) return false;
      updates.push_back({std::move(key), oss_serialize_standalone(dict->items[i + 1])});
    }
    return !updates.empty();
  }
  return false;
}

// Serialize all surface attachments as an OSSerializeBinary OSDictionary.
void oss_build_dict(const std::vector<KvEntry>& entries, std::vector<uint8_t>& out) {
  out.clear();
  auto push_u32 = [&](uint32_t w) {
    uint8_t b[4];
    memcpy(b, &w, 4);
    out.insert(out.end(), b, b + 4);
  };
  push_u32(0x000000d3u);  // kOSSerializeBinarySignature
  push_u32(0x80000000u | (1u << 24) | static_cast<uint32_t>(entries.size()));
  for (size_t i = 0; i < entries.size(); ++i) {
    const auto& e = entries[i];
    if (e.val.size() < 8) continue;
    const uint32_t klen1 = static_cast<uint32_t>(e.key.size() + 1);
    push_u32((8u << 24) | klen1);  // kOSSerializeSymbol (NUL-terminated)
    out.insert(out.end(), e.key.begin(), e.key.end());
    out.push_back(0);
    while (out.size() & 3u) out.push_back(0);
    uint32_t vroot = 0;
    memcpy(&vroot, e.val.data() + 4, 4);
    if (i + 1 == entries.size()) vroot |= 0x80000000u;
    else vroot &= ~0x80000000u;
    push_u32(vroot);
    out.insert(out.end(), e.val.begin() + 8, e.val.end());
  }
}

bool write_all_fd(int fd, const uint8_t* data, size_t len) {
  size_t off = 0;
  while (off < len) {
    ssize_t n = write(fd, data + off, len - off);
    if (n < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (n == 0) return false;
    off += static_cast<size_t>(n);
  }
  return true;
}

bool write_file_atomic(const char* dst, const uint8_t* data, size_t len) {
  static std::atomic<uint64_t> tmp_seq{0};
  char tmp[path::kMax + 128];
  const int n = snprintf(tmp, sizeof tmp, "%s.tmp.%d.%llu", dst, static_cast<int>(getpid()),
                         static_cast<unsigned long long>(tmp_seq.fetch_add(1, std::memory_order_relaxed)));
  if (n < 0 || static_cast<size_t>(n) >= sizeof tmp) return false;
  int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  if (fd < 0) return false;
  bool ok = write_all_fd(fd, data, len);
  if (close(fd) != 0) ok = false;
  if (!ok || rename(tmp, dst) != 0) {
    unlink(tmp);
    return false;
  }
  return true;
}

enum class KvLoadStatus { kOk, kMissing, kError };

KvLoadStatus kv_load(uint32_t id, std::vector<KvEntry>& entries) {
  entries.clear();
  char f[path::kMax + 64];
  kv_file_of(id, f, sizeof f);
  int fd = open(f, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return errno == ENOENT ? KvLoadStatus::kMissing : KvLoadStatus::kError;
  struct stat st{};
  if (fstat(fd, &st) != 0 || st.st_size < 0 || static_cast<size_t>(st.st_size) > kMaxKvStoreBytes) {
    close(fd);
    return KvLoadStatus::kError;
  }
  const size_t total = static_cast<size_t>(st.st_size);
  std::vector<uint8_t> raw(total);
  size_t got = 0;
  while (got < total) {
    ssize_t n = read(fd, raw.data() + got, total - got);
    if (n < 0) {
      if (errno == EINTR) continue;
      close(fd);
      return KvLoadStatus::kError;
    }
    if (n == 0) break;
    got += static_cast<size_t>(n);
  }
  close(fd);
  if (got != total) return KvLoadStatus::kError;
  size_t pos = 0;
  while (pos < total) {
    if (total - pos < 8) { entries.clear(); return KvLoadStatus::kError; }
    uint32_t klen = 0, vlen = 0;
    memcpy(&klen, raw.data() + pos, 4);
    memcpy(&vlen, raw.data() + pos + 4, 4);
    pos += 8;
    size_t rem = total - pos;
    if (klen > rem || vlen > rem - klen) { entries.clear(); return KvLoadStatus::kError; }
    KvEntry e;
    e.key.assign(reinterpret_cast<const char*>(raw.data() + pos), klen);
    pos += klen;
    e.val.assign(raw.data() + pos, raw.data() + pos + vlen);
    pos += vlen;
    entries.push_back(std::move(e));
  }
  return KvLoadStatus::kOk;
}

bool kv_save(uint32_t id, const std::vector<KvEntry>& entries) {
  char f[path::kMax + 64];
  kv_file_of(id, f, sizeof f);
  if (entries.empty()) {
    return unlink(f) == 0 || errno == ENOENT;
  }
  mkdir(path::shm_dir(), 0777);
  size_t total = 0;
  for (const auto& e : entries) {
    if (e.key.size() > kMaxKvStoreBytes || e.val.size() > kMaxKvStoreBytes) return false;
    const size_t entry_sz = 8 + e.key.size() + e.val.size();
    if (entry_sz > kMaxKvStoreBytes || entry_sz > kMaxKvStoreBytes - total) return false;
    total += entry_sz;
  }
  std::vector<uint8_t> buf;
  buf.reserve(total);
  for (const auto& e : entries) {
    uint32_t hdr[2] = {static_cast<uint32_t>(e.key.size()), static_cast<uint32_t>(e.val.size())};
    const auto* hp = reinterpret_cast<const uint8_t*>(hdr);
    buf.insert(buf.end(), hp, hp + 8);
    buf.insert(buf.end(), e.key.begin(), e.key.end());
    buf.insert(buf.end(), e.val.begin(), e.val.end());
  }
  return write_file_atomic(f, buf.data(), buf.size());
}

Surface* find(uint32_t id) {
  for (auto& s : g->s)
    if (s.used && !s.dying && s.id == id) return &s;
  return nullptr;
}

// Room for `len` bytes in the surface RAM of `size` bytes, among the surfaces there (g->lock
// held): the lowest that fits, whole pages. False where none does.
bool ram_room(uint64_t len, uint64_t size, uint64_t* at) {
  // The parts taken, in order: few enough (kMaxSurfaces) to sort at each create.
  static thread_local std::vector<std::pair<uint64_t, uint64_t>> taken;
  taken.clear();
  for (const auto& s : g->s)
    if (s.used && s.in_ram) taken.emplace_back(s.ram_at, s.ram_len);
  std::sort(taken.begin(), taken.end());
  uint64_t from = 0;
  for (const auto& [start, bytes] : taken) {
    if (start >= from && start - from >= len) break;
    if (start + bytes > from) from = start + bytes;
  }
  if (from > size || len > size - from) return false;
  *at = from;
  return true;
}

// This process's mapping of surface id, as it is now.
bool local(uint32_t id, Local* out) {
  std::lock_guard<std::mutex> hold(g_local_lock);
  for (auto& l : g_local)
    if (l.id == id && l.refs > 0) { *out = l; return true; }
  return false;
}

uint64_t align(uint64_t v, uint64_t a) { return (v + a - 1) / a * a; }

// IOSurface's own alignment of the rows and plane offsets it works out.
constexpr uint64_t kRowAlign = 64;

// IOSurface reports dimensions in pixels, even when one element stores a tile. A stride left out
// is the row's bytes rounded up to `row_align`. `bytes_known`: the element's bytes are the
// creator's or its format's, not a guess. `extent` is what full rows of the stride take, which a
// size the creator gave may stop short of.
bool layout_rows(uint64_t width, uint64_t height, uint64_t ew, uint64_t eh, uint64_t bytes,
                 uint64_t row_align, bool bytes_known, uint64_t lead, uint64_t& stride, uint64_t& size,
                 uint64_t& extent) {
  const uint64_t columns = width / ew + (width % ew != 0);
  const uint64_t rows = height / eh + (height % eh != 0);
  uint64_t row_bytes;
  if (__builtin_mul_overflow(columns, bytes, &row_bytes)) return false;
  if (!stride) {
    if (row_bytes > UINT64_MAX - (row_align - 1)) return false;
    stride = align(row_bytes, row_align);
  } else if (!bytes_known) {
    // A row's elements of a guessed size say nothing of the creator's stride: hold it to full rows.
    row_bytes = stride;
  } else if (rows && stride < row_bytes) {
    return false;
  }
  if (__builtin_mul_overflow(rows, stride, &extent)) return false;
  if (!size) {
    if (lead > UINT64_MAX - extent) return false;
    size = lead + extent;
    return true;
  }
  // A caller may size the buffer to the last row's elements without trailing stride padding
  // (e.g. (rows - 1) * stride + row_bytes, or row_bytes for a single row).
  const uint64_t min_extent = rows ? (rows - 1) * stride + row_bytes : 0;
  return lead <= size && min_extent <= size - lead;
}

// The video formats IOSurface lays out itself as two planes: luma, then chroma.
bool biplanar_format(uint32_t format) {
  return format == 0x34323076 || format == 0x34323066 ||  // 420v 420f
         format == 0x78343230 || format == 0x78663230;    // x420 xf20
}

// Element byte size for planar formats whose creator omits IOSurfacePlaneBytesPerElement.
uint16_t plane_format_bpe(uint32_t format, uint32_t plane) {
  if (biplanar_format(format)) {
    bool ten = (format >> 24) == 'x';
    if (plane == 0) return ten ? 2 : 1;
    if (plane == 1) return ten ? 4 : 2;
  } else if (format == 0x62336138 /*b3a8*/) {
    if (plane == 0) return 4;
    if (plane == 1) return 1;
  }
  return 0;
}

// Validates and derives one plane's stride, base/offset, and backing size, accounting for
// extended border pixels around the visible width x height region.
bool layout_plane(Plane& pl, uint32_t pixel_format, uint32_t plane_index, uint64_t row_align,
                  uint64_t at, bool first, uint64_t& plane_end, uint64_t& plane_backed) {
  if (!pl.element_width) pl.element_width = 1;
  if (!pl.element_height) pl.element_height = 1;
  bool bytes_known = pl.bytes_per_element != 0;
  if (!pl.bytes_per_element) {
    if (uint16_t inferred = plane_format_bpe(pixel_format, plane_index)) {
      pl.bytes_per_element = inferred;
      bytes_known = true;
    } else {
      pl.bytes_per_element = 1;
    }
  }

  if (pl.ext_left > INT32_MAX || pl.ext_right > INT32_MAX ||
      pl.ext_top > INT32_MAX || pl.ext_bottom > INT32_MAX) return false;
  const uint64_t ext_w = uint64_t{pl.ext_left} + pl.ext_right;
  const uint64_t ext_h = uint64_t{pl.ext_top} + pl.ext_bottom;
  if (ext_w > INT32_MAX || ext_h > INT32_MAX) return false;
  if ((ext_w || ext_h) && (!pl.width || !pl.height)) return false;

  uint64_t total_w, total_h;
  if (__builtin_add_overflow(pl.width, ext_w, &total_w)) return false;
  if (__builtin_add_overflow(pl.height, ext_h, &total_h)) return false;

  const uint64_t ew = pl.element_width, eh = pl.element_height, bpe = pl.bytes_per_element;
  const uint64_t total_cols = total_w / ew + (total_w % ew != 0);
  const uint64_t total_rows = total_h / eh + (total_h % eh != 0);
  uint64_t total_row_bytes;
  if (__builtin_mul_overflow(total_cols, bpe, &total_row_bytes)) return false;

  const bool stride_given = pl.bytes_per_row != 0;
  if (!stride_given) {
    if (total_row_bytes > UINT64_MAX - (row_align - 1)) return false;
    pl.bytes_per_row = align(total_row_bytes, row_align);
  } else {
    if (total_rows && (bytes_known || ext_w) && pl.bytes_per_row < total_row_bytes) return false;
    if (!bytes_known) total_row_bytes = pl.bytes_per_row;
  }
  const uint64_t stride = pl.bytes_per_row;

  uint64_t total_extent;
  if (__builtin_mul_overflow(total_rows, stride, &total_extent)) return false;

  uint64_t top_bytes, left_bytes, top_lead;
  if (__builtin_mul_overflow(pl.ext_top / eh, stride, &top_bytes)) return false;
  if (__builtin_mul_overflow(pl.ext_left / ew, bpe, &left_bytes)) return false;
  if (pl.ext_left && left_bytes >= stride) return false;
  if (__builtin_add_overflow(top_bytes, left_bytes, &top_lead)) return false;

  const bool offset_given = pl.has_offset || pl.offset != 0;
  if (pl.has_base) {
    if (!offset_given) {
      if (__builtin_add_overflow(pl.base, top_lead, &pl.offset)) return false;
    } else if (pl.offset < pl.base || pl.offset - pl.base < top_lead) {
      return false;
    }
  } else if (offset_given) {
    if (pl.offset < top_lead) return false;
    pl.base = pl.offset - top_lead;
  } else {
    if (!first && at > UINT64_MAX - (row_align - 1)) return false;
    pl.base = first ? 0 : align(at, row_align);
    if (__builtin_add_overflow(pl.base, top_lead, &pl.offset)) return false;
  }
  const uint64_t lead = pl.offset - pl.base;

  const uint64_t vis_rows = pl.height / eh + (pl.height % eh != 0);
  uint64_t vis_extent;
  if (__builtin_mul_overflow(vis_rows, stride, &vis_extent)) return false;

  if (!pl.size) {
    const uint64_t extra_lead = lead - top_lead;
    if (extra_lead > UINT64_MAX - total_extent) return false;
    pl.size = total_extent + extra_lead;
  } else {
    const uint64_t min_total_extent = total_rows ? (total_rows - 1) * stride + total_row_bytes : 0;
    if (pl.size < min_total_extent) return false;

    const uint64_t vis_right_w = pl.width + pl.ext_right;
    const uint64_t vis_bottom_h = pl.height + pl.ext_bottom;
    const uint64_t vis_right_cols = vis_right_w / ew + (vis_right_w % ew != 0);
    const uint64_t vis_bottom_rows = vis_bottom_h / eh + (vis_bottom_h % eh != 0);
    const uint64_t vis_right_bytes =
        (bytes_known || !stride_given) ? vis_right_cols * bpe : stride - left_bytes;
    const uint64_t min_from_offset = vis_bottom_rows ? (vis_bottom_rows - 1) * stride + vis_right_bytes : 0;
    if (lead > pl.size || min_from_offset > pl.size - lead) return false;
  }

  if (pl.base > (1ull << 31) || pl.size > (1ull << 31) - pl.base) return false;
  if (total_extent > (1ull << 31) - pl.base) return false;
  if (pl.offset > (1ull << 31) || vis_extent > (1ull << 31) - pl.offset) return false;

  plane_end = pl.base + pl.size;
  plane_backed = std::max(pl.base + std::max(pl.size, total_extent), pl.offset + vis_extent);
  return true;
}

// Maps surface id here (or adds a reference to its mapping): its own file, or with `in_ram`
// its part of the surface RAM from `ram_at`.
bool attach(uint32_t id, uint64_t alloc_size, bool create, Local* out, bool in_ram = false, uint64_t ram_at = 0) {
  std::lock_guard<std::mutex> hold(g_local_lock);
  for (auto& l : g_local)
    if (l.id == id) { l.refs++; *out = l; return true; }
  char f[path::kMax + 64];
  uint64_t len = kStatePage + alloc_size;
  int fd = -1;
  uint64_t ram_size = 0;
  if (in_ram) {
    if (!gpu::surface_ram(&fd, &ram_size) || ram_at > ram_size || len > ram_size - ram_at) {
      logf("ikernel: IOSurface %u: no surface RAM here for its %llu bytes at %#llx", id, (unsigned long long)len,
           (unsigned long long)ram_at);
      return false;
    }
  } else {
    if (create) mkdir(path::shm_dir(), 0777);
    file_of(id, f, sizeof f);
    fd = open(f, create ? O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC : O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0 || (create && ftruncate(fd, static_cast<off_t>(len)) != 0)) {
      logf("ikernel: IOSurface %u: %s: %s", id, f, strerror(errno));
      if (fd >= 0) close(fd);
      return false;
    }
  }
  uint64_t addr = vm::allocate(len, vm::kHeapRangeLo);
  void* r = addr ? mmap(reinterpret_cast<void*>(addr), len, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd,
                        static_cast<off_t>(in_ram ? ram_at : 0))
                 : MAP_FAILED;
  if (!in_ram) close(fd);  // (the surface RAM's file is the process's, kept)
  if (r == MAP_FAILED) {
    if (addr) vm::release(addr, len);
    return false;
  }
  memobj::bump_maps_gen();
  g_local.push_back({id, addr, len, 1, 0, in_ram, ram_at});
  *out = g_local.back();
  return true;
}

bool detach(uint32_t id) {
  std::lock_guard<std::mutex> hold(g_local_lock);
  for (size_t i = 0; i < g_local.size(); ++i) {
    if (g_local[i].id != id || g_local[i].refs <= 0) continue;
    if (--g_local[i].refs > 0 || g_local[i].busy > 0) return true;
    vm::release(g_local[i].addr, g_local[i].len);
    g_local.erase(g_local.begin() + static_cast<long>(i));
    return true;
  }
  return false;
}

uint64_t pin_local(uint32_t id) {
  std::lock_guard<std::mutex> hold(g_local_lock);
  for (auto& l : g_local) {
    if (l.id != id) continue;
    ++l.busy;
    return l.addr;
  }
  return 0;
}

void unpin_local(uint32_t id) {
  std::lock_guard<std::mutex> hold(g_local_lock);
  for (size_t i = 0; i < g_local.size(); ++i) {
    if (g_local[i].id != id) continue;
    if (g_local[i].busy > 0) --g_local[i].busy;
    if (g_local[i].refs <= 0 && g_local[i].busy == 0) {
      vm::release(g_local[i].addr, g_local[i].len);
      g_local.erase(g_local.begin() + static_cast<long>(i));
    }
    return;
  }
}

void drop_global(uint32_t id) {
  bool gone = false, in_ram = false, on_gpu = false;
  uint64_t ram_at = 0, ram_len = 0;
  {
    shm::Hold h(g->lock);
    Surface* s = find(id);
    if (s && --s->refs <= 0) {
      gone = true;
      in_ram = s->in_ram, on_gpu = s->on_gpu, ram_at = s->ram_at, ram_len = s->ram_len;
      if (in_ram) s->dying = true;  // its part of the surface RAM stays its own for now
      else s->used = false;
    }
  }
  if (!gone) return;
  {
    char aux[path::kMax + 64];
    kv_file_of(id, aux, sizeof aux);
    unlink(aux);
  }
  if (!in_ram) {
    char f[path::kMax + 64];
    file_of(id, f, sizeof f);
    unlink(f);
    return;
  }
  // The GPU's host writes its copy of a surface to the pixels as it lets go of them, after the
  // surface's last holder has: the part is given out again only once it has.
  if (on_gpu && !gpu::surface_gone(id)) {
    logf("ikernel: IOSurface %u is gone and the GPU's host still uses its pixels: their %llu bytes stay unused",
         id, (unsigned long long)ram_len);
    return;
  }
  // Its memory back to the system, and zeros for the surface that takes the part next.
  int fd = -1;
  uint64_t ram_size = 0;
  if (gpu::surface_ram(&fd, &ram_size))
    fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, static_cast<off_t>(ram_at), static_cast<off_t>(ram_len));
  shm::Hold h(g->lock);
  for (auto& s : g->s)
    if (s.used && s.dying && s.id == id) s.used = false;
}

// The create/lookup reply ("lock result"): 0x88 bytes, then one 0x98-byte record per
// plane (at least one).
void reply(const Props& p, uint32_t id, const Local& l, std::vector<uint8_t>& out) {
  uint32_t n = p.plane_count ? p.plane_count : 1;
  out.assign(0x88 + n * 0x98ull, 0);
  uint8_t* b = out.data();
  auto u64 = [&](size_t off, uint64_t v) { memcpy(b + off, &v, 8); };
  auto u32 = [&](size_t off, uint32_t v) { memcpy(b + off, &v, 4); };
  auto u16 = [&](size_t off, uint16_t v) { memcpy(b + off, &v, 2); };
  u64(0x00, l.addr + kStatePage);
  u64(0x08, l.addr);
  u64(0x10, l.addr + kState2);
  u32(0x18, id);
  u64(0x20, p.alloc_size);
  u64(0x28, p.width);
  u64(0x30, p.height);
  u64(0x38, p.bytes_per_row);
  u64(0x40, p.offset);
  u32(0x48, p.pixel_format);
  u32(0x58, p.plane_count);
  u16(0x60, p.bytes_per_element);
  b[0x62] = p.element_width;
  b[0x63] = p.element_height;
  u32(0x64, p.cache_mode);
  u64(0x78, 0x100001000ull + id);  // trace id
  for (uint32_t i = 0; i < n; ++i) {
    size_t o = 0x88 + i * 0x98ull;
    const Plane& pl = p.planes[i];
    // IOSurfaceRoot on macOS 27 returns top-level edges in record zero even with no planes.
    u32(o + 0x88, pl.ext_right);
    u32(o + 0x8c, pl.ext_bottom);
    u32(o + 0x90, pl.ext_left);
    u32(o + 0x94, pl.ext_top);
    if (!p.plane_count) break;
    u64(o + 0x00, pl.width);
    u64(o + 0x08, pl.height);
    u64(o + 0x10, pl.base);
    u64(o + 0x18, pl.offset);
    u64(o + 0x20, pl.bytes_per_row);
    u64(o + 0x28, pl.size);
    u16(o + 0x30, pl.bytes_per_element);
    b[o + 0x32] = pl.element_width;
    b[o + 0x33] = pl.element_height;
  }
}

std::atomic<uint32_t>* word(uint64_t base, uint64_t off) {
  return reinterpret_cast<std::atomic<uint32_t>*>(base + off);
}

std::atomic<uint32_t>* word(const Local& l, uint64_t off) { return word(l.addr, off); }

shm::Lock& kv_lock_for(uint32_t id) {
  return g->kv_locks[id & (kKvLockStripes - 1)].lock;
}

// Fallback state-page mapping when a KV op runs on a globally live surface that this
// process has not mapped locally (or detached just before SurfacePin took g_local_lock).
void* map_state_page(uint32_t id, bool in_ram, uint64_t ram_at) {
  int fd = -1;
  uint64_t off = 0;
  if (in_ram) {
    uint64_t ram_size = 0;
    if (!gpu::surface_ram(&fd, &ram_size) || ram_at > ram_size || kStatePage > ram_size - ram_at) return nullptr;
    off = ram_at;
  } else {
    char f[path::kMax + 64];
    file_of(id, f, sizeof f);
    fd = open(f, O_RDWR | O_CLOEXEC);
    if (fd < 0) return nullptr;
    struct stat st{};
    if (fstat(fd, &st) != 0 || st.st_size < static_cast<off_t>(kStatePage)) {
      close(fd);
      return nullptr;
    }
  }
  void* p = mmap(nullptr, kStatePage, PROT_READ | PROT_WRITE, MAP_SHARED, fd, static_cast<off_t>(off));
  if (!in_ram) close(fd);
  return p == MAP_FAILED ? nullptr : p;
}

// Pins a live surface's global refcount and shared state page across KV file I/O so
// drop_global cannot unlink ios-<id>-kv or recycle the slot, and a concurrent detach
// cannot unmap the state page before attachment metadata is published. QuiesceGuard
// stays active until drop_global finishes so an exiting sibling cannot park this thread
// on unlock and leak s->refs. Never construct or destroy while holding a kv_locks stripe.
struct SurfacePin {
  shm::QuiesceGuard quiesce;
  uint32_t id;
  bool pinned;
  bool local_pinned;
  uint64_t state_addr;
  void* temp_state;

  explicit SurfacePin(uint32_t id_)
      : id(id_), pinned(false), local_pinned(false), state_addr(0), temp_state(nullptr) {
    bool in_ram = false;
    uint64_t ram_at = 0;
    {
      shm::Hold h(g->lock);
      Surface* s = find(id);
      if (s) {
        s->refs++;
        pinned = true;
        in_ram = s->in_ram;
        ram_at = s->ram_at;
      }
    }
    if (!pinned) return;
    state_addr = pin_local(id);
    if (state_addr) {
      local_pinned = true;
    } else {
      temp_state = map_state_page(id, in_ram, ram_at);
      state_addr = reinterpret_cast<uint64_t>(temp_state);
    }
  }

  ~SurfacePin() {
    if (local_pinned) unpin_local(id);
    else if (temp_state) munmap(temp_state, kStatePage);
    if (pinned) drop_global(id);
  }

  // Callers check state_addr != 0 before updating or reading attachment metadata.
  uint32_t bump_attach_state(uint32_t size) const {
    uint32_t cur = word(state_addr, kStAttachSeed)->load();
    uint32_t seed = (cur | 1u) + 2u;
    word(state_addr, kStAttachSize)->store(size);
    word(state_addr, kStAttachSeed)->store(seed);
    return seed;
  }

  uint32_t read_attach_seed() const {
    uint32_t s = word(state_addr, kStAttachSeed)->load();
    return s ? s : 3;
  }

  SurfacePin(const SurfacePin&) = delete;
  SurfacePin& operator=(const SurfacePin&) = delete;
};

int32_t lookup(uint32_t id, std::vector<uint8_t>& out) {
  Props p;
  bool in_ram;
  uint64_t ram_at;
  {
    shm::Hold h(g->lock);
    Surface* s = find(id);
    if (!s) return kIOReturnNotFound;
    s->refs++;
    p = s->p;
    in_ram = s->in_ram, ram_at = s->ram_at;
  }
  Local l;
  if (!attach(id, p.alloc_size, false, &l, in_ram, ram_at)) { drop_global(id); return kIOReturnNoMemory; }
  reply(p, id, l, out);
  return 0;
}

}  // namespace

namespace {

// Apple's lossless-compression formats (the '&' ones) are served as their linear
// equivalents: nothing here compresses or decompresses, so a surface asked for in a
// compressed format is backed linearly and reported as the linear format — which every
// reader and writer (the guest's Metal, the GPU host) then agrees on. All these
// compressed formats arrive from the guest with 16x16 compressed-tile plane geometry
// (element_width=16, element_height=16, bytes_per_element=1024/2048/256) and a
// compressed alloc_size estimate: strip that tile geometry so layout_at() derives true
// linear strides and plane offsets, otherwise reims-vgpu sees a tile-row bytes_per_row
// (e.g. 98304 for 1536px) and refuses BufferTextureLayout. Only the five asked for
// today are mapped (&BGA is Lossless_32BGRA, &RhA Lossless_64RGBAHalf, &w3r the AGX
// form of w30r, &b38 the two-plane form of b3a8, &20h the form of 2C0h); any other
// '&' format is left as-is for the caller in method() to refuse with Unsupported
// before layout (#949, #1045).
void compress_normalize(Props& p) {
  auto clear_compressed_single = [&](uint32_t linear_fmt, uint16_t bpe) {
    if (p.plane_count) {
      if (!p.width) p.width = p.planes[0].width;
      if (!p.height) p.height = p.planes[0].height;
    }
    p.pixel_format = linear_fmt;
    p.plane_count = 0;
    p.planes[0] = {};
    p.offset = 0;
    p.bytes_per_row = 0;
    p.alloc_size = 0;
    p.bytes_per_element = bpe;
    p.element_width = 1;
    p.element_height = 1;
  };
  switch (p.pixel_format) {
    case 0x26424741: clear_compressed_single(0x42475241, 4); break;  // &BGA -> BGRA
    case 0x26526841: clear_compressed_single(0x52476841, 8); break;  // &RhA -> RGhA
    case 0x26773372: clear_compressed_single(0x77333072, 4); break;  // &w3r -> w30r
    case 0x26323068: clear_compressed_single(0x32433068, 4); break;  // &20h -> 2C0h
    case 0x26623338: {  // &b38 -> b3a8 (10-bit color plane + 8-bit alpha plane)
      p.pixel_format = 0x62336138;
      p.alloc_size = 0;
      p.bytes_per_row = 0;
      p.bytes_per_element = 0;
      p.element_width = 1;
      p.element_height = 1;
      if (!p.plane_count) {
        p.plane_count = 2;
        p.planes[0] = {p.width, p.height, 0, 0, 0, 4, 1, 1};
        p.planes[1] = {p.width, p.height, 0, 0, 0, 1, 1, 1};
      } else {
        for (uint32_t i = 0; i < p.plane_count && i < 4; ++i) {
          Plane& pl = p.planes[i];
          if (!pl.width) pl.width = p.width;
          if (!pl.height) pl.height = p.height;
          pl.base = 0;
          pl.has_base = false;
          pl.has_offset = false;
          pl.ext_left = pl.ext_right = pl.ext_top = pl.ext_bottom = 0;
          pl.offset = 0;
          pl.bytes_per_row = 0;
          pl.size = 0;
          pl.element_width = 1;
          pl.element_height = 1;
        }
        p.planes[0].bytes_per_element = 4;
        if (p.plane_count > 1) p.planes[1].bytes_per_element = 1;
      }
      break;
    }
    default: break;
  }
}

// Whether two planes' full-stride backing ranges overlap.
bool planes_overlap(const Props& p, const uint64_t (&backed_end)[4]) {
  for (uint32_t i = 0; i < p.plane_count; ++i)
    for (uint32_t j = i + 1; j < p.plane_count; ++j) {
      const Plane& a = p.planes[i];
      const Plane& b = p.planes[j];
      if (backed_end[i] > a.base && backed_end[j] > b.base &&
          a.base < backed_end[j] && b.base < backed_end[i])
        return true;
    }
  return false;
}

// layout() with the strides and plane offsets it derives aligned to `row_align`.
bool layout_at(Props& p, uint64_t row_align) {
  compress_normalize(p);
  if (!p.pixel_format && !p.bytes_per_element && !p.plane_count && !p.alloc_size) p.pixel_format = 0x42475241;  // BGRA
  if (!p.element_width) p.element_width = 1;
  if (!p.element_height) p.element_height = 1;
  if (biplanar_format(p.pixel_format) && !p.plane_count) {
    bool ten = (p.pixel_format >> 24) == 'x';
    p.plane_count = 2;
    p.planes[0] = {p.width, p.height, 0, 0, 0, static_cast<uint16_t>(ten ? 2 : 1), 1, 1};
    p.planes[1] = {(p.width + 1) / 2, (p.height + 1) / 2, 0, 0, 0, static_cast<uint16_t>(ten ? 4 : 2), 1, 1};
  }
  if (p.plane_count > 4) return false;
  // The bytes full rows of every plane take: the GPU's copy of a surface (the Metal bundle's
  // upload and write-back) moves each plane's rows at their stride, the last one's padding too.
  uint64_t backed = 0;
  if (p.plane_count) {
    p.offset = 0;  // top-level IOSurfaceOffset applies only to non-planar surfaces
    uint64_t next_at = 0, min_alloc = 0;
    uint64_t backed_end[4]{};
    for (uint32_t i = 0; i < p.plane_count; ++i) {
      uint64_t plane_end, plane_backed;
      if (!layout_plane(p.planes[i], p.pixel_format, i, row_align, next_at, i == 0, plane_end, plane_backed))
        return false;
      backed_end[i] = plane_backed;
      min_alloc = std::max(min_alloc, plane_end);
      next_at = std::max(next_at, plane_backed);
      backed = std::max(backed, plane_backed);
    }
    if (planes_overlap(p, backed_end)) return false;
    if (!p.alloc_size) p.alloc_size = min_alloc;
    if (p.alloc_size < min_alloc) return false;
    if (!p.bytes_per_row) p.bytes_per_row = p.planes[0].bytes_per_row;
    if (!p.bytes_per_element) p.bytes_per_element = p.planes[0].bytes_per_element;
  } else {
    bool bytes_known = true;
    if (!p.bytes_per_element) {
      switch (p.pixel_format) {
        case 0x4c303038: case 0x41303038: p.bytes_per_element = 1; break;  // L008 A008
        case 0x4c303068: case 0x4c303136: case 0x32433038: p.bytes_per_element = 2; break;  // L00h L016 2C08
        case 0x32433066: case 0x52476841: p.bytes_per_element = 8; break;  // 2C0f RGhA
        case 0x52476641: p.bytes_per_element = 16; break;  // RGfA
        case 0x42475241: case 0x52474241: case 0x77333072: p.bytes_per_element = 4; break;  // BGRA RGBA w30r
        default: p.bytes_per_element = 4; bytes_known = false;
      }
    }
    if (!layout_rows(p.width, p.height, p.element_width, p.element_height, p.bytes_per_element,
                     row_align, bytes_known, p.offset, p.bytes_per_row, p.alloc_size, backed)) return false;
    if (p.offset > (1ull << 31) || backed > (1ull << 31) - p.offset) return false;
    backed += p.offset;
  }
  // A size the creator gave that stops short of the last row's padding is backed to the end of
  // that padding, so that no copy of whole rows passes the surface's memory.
  if (p.alloc_size && p.alloc_size < backed) p.alloc_size = backed;
  if (!p.alloc_size) p.alloc_size = vm::kPage;
  if (p.alloc_size > (1ull << 31)) return false;
  p.alloc_size = vm::round_up(p.alloc_size);
  return true;
}

}  // namespace

// Fills in what the creator left out, the way IOSurface derives it. Where the GPU's host takes
// linear images in place only at rows wider than IOSurface's 64 bytes (gpu::surface_row_alignment),
// the strides and plane offsets left out are aligned to that, so that the GPU can work on the
// surface's own pages. A layout the wider rows no longer fit (a size the creator gave, or a plane
// at an offset it gave) is laid out at 64 bytes, as it was without a host: the GPU then works on a
// copy of the surface, and no surface that a 64-byte layout takes is refused.
bool layout(Props& p) {
  const Props asked = p;
  const uint64_t host = gpu::surface_row_alignment();
  if (host > kRowAlign) {
    Props wide = p;
    if (layout_at(wide, host)) {
      p = wide;
      return true;
    }
  }
  if (layout_at(p, kRowAlign)) return true;
  // A video surface whose creator's plane geometry does not lay out: IOSurface's own two
  // planes for the format back it instead, and the reply tells the creator the layout it got.
  // The creator's size still has to hold them (layout_at checks it), so a short one is
  // refused as before.
  if (!biplanar_format(asked.pixel_format) || !asked.plane_count) return false;
  // Do not silently drop extended-pixel plane metadata or bypass validation on invalid counts.
  for (uint32_t i = 0; i < asked.plane_count && i < 4; ++i) {
    const Plane& pl = asked.planes[i];
    if (pl.ext_left || pl.ext_right || pl.ext_top || pl.ext_bottom) return false;
  }
  Props derived = asked;
  derived.plane_count = 0;
  derived.bytes_per_row = 0;
  derived.bytes_per_element = 0;
  derived.offset = 0;
  for (Plane& pl : derived.planes) pl = {};
  if (!layout_at(derived, kRowAlign)) return false;
  p = derived;
  return true;
}

void port_gone(uint32_t id) { drop_global(id); }

void init() {
  if (!g) g = shm::make<Table>();
  g->next_id = 1;
}

// How many refused creates this process has logged: allocation failures, and the compressed
// formats WebKit is expected to retry as linear, each with a limit of its own. A new process
// (fork, spawn, exec) starts again at 0.
static std::atomic<uint32_t> g_fails_logged{0};
static std::atomic<uint32_t> g_fallbacks_logged{0};

void reset() {
  new (&g_local_lock) std::mutex();
  g_local.clear();
  g_fork_orphans.clear();
  g_fails_logged = 0;
  g_fallbacks_logged = 0;
}

void before_fork() {
  g_local_lock.lock();
  size_t orphans = 0;
  for (const auto& l : g_local)
    if (l.refs <= 0) ++orphans;
  if (orphans > 0) g_fork_orphans.reserve(g_fork_orphans.size() + orphans);
}

void after_fork(bool child) {
  if (child) collect_fork_orphans_locked();
  g_local_lock.unlock();
}

void reset_after_fork() {
  // Held, perhaps, by another thread on execve (which does not run before_fork).
  // Fork orphans are collected in after_fork(true) with pre-reserved capacity, and
  // spawn/exec paths drop the address space in reset(); do not touch g_local here.
  new (&g_local_lock) std::mutex();
  g_fails_logged = 0;
  g_fallbacks_logged = 0;
}

void finish_fork_cleanup() {
  std::vector<OrphanMapping> orphans;
  {
    std::lock_guard<std::mutex> hold(g_local_lock);
    orphans.swap(g_fork_orphans);
  }
  for (const auto& o : orphans) vm::release(o.addr, o.len);
}

// A surface that could not be made: a picture that stays blank (a wallpaper, a widget, a
// folder icon) often starts as one. Said without --log, with the program and what was asked:
// at most 32 failures and 4 expected fallbacks in a process, so the fallbacks never use up
// the failures' room.
void create_failed(const char* why, const Props& p, int32_t ret, bool fallback = false) {
  const uint32_t limit = fallback ? 4 : 32;
  uint32_t n = ++(fallback ? g_fallbacks_logged : g_fails_logged);
  if (n > limit) return;
  const char* base = strrchr(g_exe_path, '/');
  char fmt[5] = {static_cast<char>(p.pixel_format >> 24), static_cast<char>(p.pixel_format >> 16),
                 static_cast<char>(p.pixel_format >> 8), static_cast<char>(p.pixel_format), 0};
  for (char& c : fmt)
    if (c && (c < 0x20 || c > 0x7e)) c = '?';
  logf("ikernel: %s: IOSurface create refused (%s): %llux%llu fmt %#x '%s' planes %u bpr %llu bpe %u size %#llx: %#x%s",
       base ? base + 1 : g_exe_path, why, (unsigned long long)p.width, (unsigned long long)p.height,
       p.pixel_format, fmt, p.plane_count, (unsigned long long)p.bytes_per_row, p.bytes_per_element,
       (unsigned long long)p.alloc_size, static_cast<uint32_t>(ret),
       n == limit ? " (no more of these from this process)" : "");
}

// Which bytes each bit of a change stands for, as IOSurface.framework compares them to make the
// mask it sends (the fields have no public names; 0x4000, the byte at 100, is whether the colour
// is not multiplied by its alpha).
void set_bulk_attachments(uint8_t* at, const uint8_t* from, uint64_t have, uint64_t changed) {
  static constexpr struct { uint8_t offset, size; } kFields[] = {
      {0, 32},  {32, 16}, {48, 8},  {56, 1},  {57, 1},  {58, 1},  {59, 1},   {60, 1},
      {61, 1},  {62, 1},  {63, 1},  {64, 24}, {88, 4},  {92, 8},  {100, 1},  {104, 8},
      {112, 4}, {101, 1}, {102, 1}, {116, 12}, {128, 2}, {130, 2}};
  for (size_t bit = 0; bit < sizeof kFields / sizeof kFields[0]; ++bit) {
    const auto& f = kFields[bit];
    if (!(changed >> bit & 1) || f.offset + uint64_t{f.size} > have) continue;
    if (from) memcpy(at + f.offset, from + f.offset, f.size);
    else memset(at + f.offset, 0, f.size);
  }
}

// The same in the state page of surface id, where every client reads them.
static int32_t change_bulk_attachments(uint32_t id, const uint8_t* from, uint64_t have, uint64_t changed) {
  if (have > kBulkAttachments) return kIOReturnBadArgument;
  Local l;
  if (!local(id, &l)) return kIOReturnNotFound;
  shm::Hold h(g->lock);  // two processes changing different ones
  set_bulk_attachments(reinterpret_cast<uint8_t*>(l.addr + kStBulk), from, have, changed);
  return 0;
}

int32_t method(uint32_t selector, const std::vector<uint64_t>& in, const std::string& struct_in,
               const Props* props, std::vector<uint64_t>& out, std::vector<uint8_t>& struct_out) {
  switch (selector) {
    case 0: {  // create(parent id; serialized properties) -> lock result
      if (!props) return kIOReturnBadArgument;
      Props p = *props;
      // Normalize recognized compressed formats first, then refuse any remaining '&'
      // format with Unsupported *before* layout validation: a caller that cannot get
      // a compressed surface retries with a linear one (WebKit does, through
      // CVPixelBufferCreate's fallback), and an unmapped compressed size that cannot
      // satisfy the generic layout must not turn that retry signal into BadArgument.
      // An allocation that succeeded would leave its tiles blank, since nothing here
      // compresses or decompresses them.
      compress_normalize(p);
      if ((p.pixel_format >> 24) == '&') {
        create_failed("compressed format, retried linear", *props, kIOReturnUnsupported, true);
        return kIOReturnUnsupported;
      }
      if (!layout(p)) {
        create_failed("no layout", p, kIOReturnBadArgument);
        return kIOReturnBadArgument;
      }
      uint32_t id = 0;
      // In the surface RAM where the GPU's host has one with room; a file of its own otherwise.
      int ram_fd = -1;
      uint64_t ram_size = 0, ram_at = 0;
      const uint64_t ram_len = kStatePage + p.alloc_size;
      bool in_ram = gpu::surface_ram(&ram_fd, &ram_size);
      {
        shm::Hold h(g->lock);
        in_ram = in_ram && ram_room(ram_len, ram_size, &ram_at);
        for (auto& s : g->s)
          if (!s.used) {
            id = g->next_id++;
            if (!id) id = g->next_id++;
            s = {true, id, 1, p, in_ram, false, false, ram_at, ram_len};
            break;
          }
      }
      if (!id) {
        create_failed("surface table full", p, kIOReturnNoMemory);
        return kIOReturnNoMemory;
      }
      Local l;
      if (!attach(id, p.alloc_size, true, &l, in_ram, ram_at)) {
        drop_global(id);
        create_failed("cannot map its memory", p, kIOReturnNoMemory);
        return kIOReturnNoMemory;
      }
      uint64_t rid = 0x100001000ull + id;
      memcpy(reinterpret_cast<void*>(l.addr + kStRegistryId), &rid, 8);
      *reinterpret_cast<uint8_t*>(l.addr + kStDisplayable) = 1;
      word(l, kStSeed)->store(1);
      reply(p, id, l, struct_out);
      ILOG(kMissing, "IOSurface create id %u %llux%llu fmt %#x planes %u size %#llx at %#llx", id,
           (unsigned long long)p.width, (unsigned long long)p.height, p.pixel_format, p.plane_count,
           (unsigned long long)p.alloc_size, (unsigned long long)l.addr);
      return 0;
    }
    case 4:  // lookup(id) -> lock result
      if (in.empty()) return kIOReturnBadArgument;
      return lookup(static_cast<uint32_t>(in[0]), struct_out);
    case 13: {  // limits: offset/row alignment masks, max bytes per row, width, height; version 1 at 0x22
      struct_out.assign(40, 0);
      // The alignment masks of plane offsets and row strides, as layout() works them out: 64 bytes,
      // or the GPU host's linear images' alignment where it is more (gpu::surface_row_alignment),
      // as reims-vgpu's guest kext updates IOSurfaceRoot's limits with it.
      const uint32_t mask = gpu::surface_row_alignment() - 1;
      uint32_t align_masks[2] = {mask, mask};
      memcpy(struct_out.data(), align_masks, sizeof align_masks);
      uint64_t v[3] = {16384ull * 16, 16384, 16384};
      memcpy(struct_out.data() + 8, v, sizeof v);
      uint16_t one = 1;
      memcpy(struct_out.data() + 0x22, &one, 2);
      return 0;
    }
    case 34: {  // lookup from a mach port(name) -> lock result
      if (in.empty()) return kIOReturnBadArgument;
      uint64_t id = 0;
      if (ipc::kobject_of(static_cast<uint32_t>(in[0]), &id) != mig::Kobj::kIoSurface) return kIOReturnBadArgument;
      return lookup(static_cast<uint32_t>(id), struct_out);
    }
    case 35: {  // create a mach port(id, options) -> name
      if (in.empty()) return kIOReturnBadArgument;
      const uint32_t id = static_cast<uint32_t>(in[0]);
      {
        shm::Hold h(g->lock);
        Surface* s = find(id);
        if (!s) return kIOReturnNotFound;
        s->refs++;  // held until the last send right goes away
      }
      const uint32_t port = ipc::kobject_port(mig::Kobj::kIoSurface, id);
      if (!port) {
        drop_global(id);
        return kIOReturnNoMemory;
      }
      if (out.empty()) out.resize(1);
      out[0] = port;
      return 0;
    }
    case 9: {  // set_value(IOSurfaceValueArgs: u32 id, u32 pad, u32 flags, OSSerializeBinary) -> u32 seed
      if (struct_in.size() < 16) return kIOReturnBadArgument;
      uint32_t id = 0;
      memcpy(&id, struct_in.data(), 4);
      std::vector<KvEntry> updates;
      if (!oss_parse_set_value(reinterpret_cast<const uint8_t*>(struct_in.data() + 12), struct_in.size() - 12,
                               updates)) {
        return kIOReturnBadArgument;
      }
      uint32_t seed = 3;
      {
        SurfacePin pin(id);
        if (!pin.pinned) return kIOReturnNotFound;
        if (!pin.state_addr) return kIOReturnNoMemory;
        shm::Hold kh(kv_lock_for(id));
        std::vector<KvEntry> entries;
        if (kv_load(id, entries) == KvLoadStatus::kError) return kIOReturnNoMemory;
        for (auto& u : updates) {
          bool replaced = false;
          for (auto& e : entries) {
            if (e.key == u.key) { e.val = std::move(u.val); replaced = true; break; }
          }
          if (!replaced) entries.push_back(std::move(u));
        }
        std::vector<uint8_t> dict_blob;
        oss_build_dict(entries, dict_blob);
        if (!kv_save(id, entries)) return kIOReturnNoMemory;
        seed = pin.bump_attach_state(static_cast<uint32_t>(dict_blob.size()));
      }
      struct_out.resize(4);
      memcpy(struct_out.data(), &seed, 4);
      return 0;
    }
    case 10: {  // get_value(IOSurfaceValueArgs: u32 id, u32 pad, u32 flags, cstr key) -> 12B hdr + OSSerialize
      if (struct_in.size() < 13) return kIOReturnBadArgument;
      uint32_t id = 0;
      memcpy(&id, struct_in.data(), 4);
      size_t max_k = struct_in.size() - 12;
      size_t klen = strnlen(reinterpret_cast<const char*>(struct_in.data() + 12), max_k);
      std::string key(reinterpret_cast<const char*>(struct_in.data() + 12), klen);
      uint32_t seed = 3;
      std::vector<KvEntry> entries;
      {
        SurfacePin pin(id);
        if (!pin.pinned) return kIOReturnNotFound;
        if (!pin.state_addr) return kIOReturnNoMemory;
        shm::Hold kh(kv_lock_for(id));
        seed = pin.read_attach_seed();
        if (kv_load(id, entries) == KvLoadStatus::kError) return kIOReturnNoMemory;
      }
      std::vector<uint8_t> payload;
      if (key.empty()) {
        oss_build_dict(entries, payload);
      } else {
        for (auto& e : entries) {
          if (e.key == key) { payload = std::move(e.val); break; }
        }
      }
      if (payload.empty()) {
        struct_out.clear();
        return 0;
      }
      struct_out.resize(12 + payload.size());
      uint32_t hdr[3] = {seed, seed, 0};
      memcpy(struct_out.data(), hdr, 12);
      memcpy(struct_out.data() + 12, payload.data(), payload.size());
      return 0;
    }
    case 11: {  // remove_value(IOSurfaceValueArgs: u32 id, u32 pad, u32 flags, cstr key) -> u32 seed
      if (struct_in.size() < 13) return kIOReturnBadArgument;
      uint32_t id = 0;
      memcpy(&id, struct_in.data(), 4);
      size_t max_k = struct_in.size() - 12;
      size_t klen = strnlen(reinterpret_cast<const char*>(struct_in.data() + 12), max_k);
      std::string key(reinterpret_cast<const char*>(struct_in.data() + 12), klen);
      uint32_t seed = 3;
      {
        SurfacePin pin(id);
        if (!pin.pinned) return kIOReturnNotFound;
        if (!pin.state_addr) return kIOReturnNoMemory;
        shm::Hold kh(kv_lock_for(id));
        std::vector<KvEntry> entries;
        if (!key.empty()) {
          if (kv_load(id, entries) == KvLoadStatus::kError) return kIOReturnNoMemory;
          entries.erase(std::remove_if(entries.begin(), entries.end(),
                                       [&](const KvEntry& e) { return e.key == key; }),
                        entries.end());
        }
        uint32_t dict_size = 0;
        if (!entries.empty()) {
          std::vector<uint8_t> dict_blob;
          oss_build_dict(entries, dict_blob);
          dict_size = static_cast<uint32_t>(dict_blob.size());
        }
        if (!kv_save(id, entries)) return kIOReturnNoMemory;
        seed = pin.bump_attach_state(dict_size);
      }
      struct_out.resize(4);
      memcpy(struct_out.data(), &seed, 4);
      return 0;
    }
    case 27: {  // set bulk attachments
      // IOSurface.framework's argument (IOSurfaceClientSetBulkAttachments): the attachments, how
      // many of their bytes the caller has at 0x88, which of them changed at 0x90, the surface at
      // 0x98. There is no call to read them: every client does so in the state page.
      if (struct_in.size() < 0xa0) return kIOReturnBadArgument;
      uint64_t have, changed;
      uint32_t id;
      memcpy(&have, struct_in.data() + 0x88, 8);
      memcpy(&changed, struct_in.data() + 0x90, 8);
      memcpy(&id, struct_in.data() + 0x98, 4);
      return change_bulk_attachments(id, reinterpret_cast<const uint8_t*>(struct_in.data()), have, changed);
    }
    // Properties and bookkeeping the kernel only stores: purgeable state, ownership,
    // timestamps, accelerator binding, notifications.
    case 5: case 12: case 17: case 18: case 19: case 20: case 21: case 22: case 24:
    case 31: case 33: case 43: case 44: case 50: case 52: case 54:
      return 0;
    default:
      ILOG(kMissing, "IOSurface: unsupported selector %u (in=%zu struct_in=%zu)", selector, in.size(), struct_in.size());
      return kIOReturnUnsupported;
  }
}

uint64_t trap(uint32_t index, const uint64_t* p) {
  uint32_t id = static_cast<uint32_t>(p[0]);
  switch (index) {
    case 0: case 1: {  // increment / decrement the global use count (id, category)
      Local l;
      if (!local(id, &l)) return static_cast<uint32_t>(kIOReturnNotFound);
      auto* n = reinterpret_cast<std::atomic<uint64_t>*>(l.addr + kStUseCount);
      if (index == 0) {
        n->fetch_add(1);
      } else {
        uint64_t cur = n->load(std::memory_order_acquire);
        while (cur != 0 && !n->compare_exchange_weak(cur, cur - 1, std::memory_order_acq_rel,
                                                     std::memory_order_acquire)) {}
      }
      return 0;
    }
    case 2: case 3: {  // lock / unlock (id, options, seed*): writers change the seed
      Local l;
      if (!local(id, &l)) return static_cast<uint32_t>(kIOReturnNotFound);
      bool read_only = p[1] & 1;
      // A surface the GPU works on in place: its pixels hold what the GPU drew once the lock
      // is given, and what a CPU writes under it the GPU reads at its next use.
      if (index == 2 && word(l, kStOnGpu)->load(std::memory_order_relaxed)) gpu::surface_lock(id, read_only);
      uint32_t seed = (index == 3 && !read_only) ? word(l, kStSeed)->fetch_add(1) + 1 : word(l, kStSeed)->load();
      if (p[2]) memcpy(reinterpret_cast<void*>(p[2]), &seed, 4);
      return 0;
    }
    case 4: {
      // The client's end (id), which IOSurfaceClientRelease calls at its last reference,
      // before trap 5: it lets go of no reference. Counted as one, a lookup that another
      // thread made meanwhile lost its mapping at the trap 5 that followed.
      Local l;
      return local(id, &l) ? 0 : static_cast<uint32_t>(kIOReturnNotFound);
    }
    case 5: {
      // Lets go of one reference (id): the one a create or a lookup gave. The framework
      // keeps one client a surface in a process, and calls this for each lookup that found
      // the client it already had, and once more as that client ends.
      if (!detach(id)) return static_cast<uint32_t>(kIOReturnNotFound);
      drop_global(id);
      return 0;
    }
    case 8:  // remove bridged values
      return 0;
    case 9:  // remove bulk attachments (id, which: the mask of method 27)
      return static_cast<uint32_t>(change_bulk_attachments(id, nullptr, kBulkAttachments, p[1]));
    default:
      ILOG(kMissing, "IOSurface trap %u", index);
      return static_cast<uint32_t>(kIOReturnUnsupported);
  }
}

bool hold(uint32_t id, Props* layout_out, void** base) {
  Props p;
  bool in_ram;
  uint64_t ram_at;
  {
    shm::Hold h(g->lock);
    Surface* s = find(id);
    if (!s) return false;
    p = s->p;
    s->refs++;
    in_ram = s->in_ram, ram_at = s->ram_at;
  }
  Local l;
  if (!attach(id, p.alloc_size, false, &l, in_ram, ram_at)) { drop_global(id); return false; }
  *layout_out = p;
  *base = reinterpret_cast<void*>(l.addr + kStatePage);
  return true;
}

void unhold(uint32_t id) {
  if (detach(id)) drop_global(id);
}

bool ram_pixels(uint32_t id, uint64_t base, uint64_t length, uint64_t* at) {
  Local l;
  if (!local(id, &l) || !l.in_ram || base < l.addr + kStatePage || length > l.len ||
      base - l.addr > l.len - length)
    return false;
  *at = l.ram_at + (base - l.addr);
  return true;
}

bool pages_for_gpu(uint32_t id, uint64_t base, uint64_t length, uint64_t* at, uint64_t* pages_length) {
  Local l;
  if (!local(id, &l) || !l.in_ram || base != l.addr + kStatePage || length > l.len - kStatePage) return false;
  {
    shm::Hold h(g->lock);
    Surface* s = find(id);
    if (!s || !s->in_ram) return false;
    s->on_gpu = true;
  }
  word(l, kStOnGpu)->store(1);
  *at = l.ram_at + kStatePage;
  *pages_length = l.len - kStatePage;
  return true;
}

void cpu_reads(uint32_t id) {
  Local l;
  if (local(id, &l) && word(l, kStOnGpu)->load(std::memory_order_relaxed)) gpu::surface_lock(id, true);
}

void cpu_writes(uint32_t id) {
  Local l;
  if (!local(id, &l)) return;
  if (word(l, kStOnGpu)->load(std::memory_order_relaxed)) gpu::surface_lock(id, false);
  word(l, kStSeed)->fetch_add(1);
}

}  // namespace idroid::iosurface
