// SPDX-License-Identifier: GPL-3.0-or-later

#include "identity.h"
#include "iokit.h"

#include <sys/mman.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <ctime>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <new>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "aks.h"
#include "acm.h"
#include "battery.h"
#include "bluetooth.h"
#include "commpage.h"
#include "device_id.h"
#include "frame_pace.h"
#include "frame_phase.h"
#include "gpu.h"
#include "hostlink.h"
#include "iokit_package.h"
#include "iosurface.h"
#include "ipc.h"
#include "lock.h"
#include "log.h"
#include "object_list.h"
#include "path.h"
#include "proc.h"
#include "scaler.h"
#include "shm.h"
#include "signals.h"
#include "trap.h"
#include "vm.h"
#include "wifi.h"

namespace idroid { extern char g_exe_path[1024]; }

namespace idroid::iokit {

// Optional CLI override for the built-in panel geometry (--panel WxH[@PPI]); 0 falls back to identity::get().
uint32_t g_panel_width = 0;
uint32_t g_panel_height = 0;
uint32_t g_panel_ppi = 0;
int g_touch_rotate = 0;
int g_glass_lead_us = -1;
bool g_frame_pace = true;
bool g_adaptive_phase = false;

namespace {
std::atomic<bool>* g_panel_on;
}

void init_panel_power() {
  // As iBoot leaves the display. All IOMobileFramebuffer clients see the same panel.
  g_panel_on = new (shm::alloc(sizeof(*g_panel_on))) std::atomic<bool>(true);
}

namespace {

// Whether this process has met `key` before: for a diagnostic that says the same thing each
// time it is asked. (No lock: a fork may come at any moment. With no room left: no.)
bool said_before(uint64_t key) {
  static std::atomic<uint64_t> seen[512];
  key |= 1;
  for (uint32_t k = 0; k < 8; ++k) {
    std::atomic<uint64_t>& slot = seen[(key + k) % 512];
    uint64_t have = slot.load(std::memory_order_relaxed);
    if (have == key) return true;
    if (!have && slot.compare_exchange_strong(have, key)) return false;
    if (have == key) return true;
  }
  return false;
}

using mig::Kobj;
using mig::ReplySpec;
using mig::Request;

constexpr int32_t kIOReturnBadArgument = static_cast<int32_t>(0xe00002c2);
constexpr int32_t kIOReturnUnsupported = static_cast<int32_t>(0xe00002c7);
constexpr int32_t kIOReturnNotFound = static_cast<int32_t>(0xe00002f0);
constexpr int32_t kIOReturnNoResources = static_cast<int32_t>(0xe00002be);
constexpr int32_t kIOReturnIPCError = static_cast<int32_t>(0xe00002bf);
constexpr int32_t kIOReturnNoDevice = static_cast<int32_t>(0xe00002c0);
constexpr int32_t kIOReturnExclusiveAccess = static_cast<int32_t>(0xe00002c5);
constexpr int32_t kIOReturnNoMemory = static_cast<int32_t>(0xe00002bd);
constexpr int32_t kIOReturnNoSpace = static_cast<int32_t>(0xe00002db);

// The built-in panel the framebuffer service reports: CLI --panel override or the root's device (identity.h).
#define kPanelWidth (g_panel_width ? g_panel_width : identity::get().panel_width)
#define kPanelHeight (g_panel_height ? g_panel_height : identity::get().panel_height)
#define kPanelPpi (g_panel_ppi ? g_panel_ppi : identity::get().panel_ppi)

// ---- values (OSObject trees) ---------------------------------------------------------------

struct DictEntry;

struct Value {
  enum T : uint8_t { kNone, kDict, kArray, kSet, kNumber, kString, kData, kBool } t = kNone;
  uint64_t num = 0;
  uint32_t bits = 64;
  bool b = false;
  std::string s;  // string or data bytes
  std::vector<DictEntry> dict;
  std::vector<Value> arr;

  const Value* get(const char* key) const;

  // IOKit tags a double with 63 and a float with 31. Both carry a double payload.
  bool is_float() const { return bits == 63 || bits == 31; }

  // The number's value as a double.
  double real() const {
    if (is_float()) {
      double d;
      memcpy(&d, &num, 8);
      return d;
    }
    return static_cast<double>(static_cast<int64_t>(num));
  }

  // The number as an integer: a floating-point one truncated toward zero, and one out of range
  // (or NaN) the largest, which no size or count is.
  uint64_t integer() const {
    if (!is_float()) return num;
    double d = real();
    return d > -9.2e18 && d < 9.2e18 ? static_cast<uint64_t>(static_cast<int64_t>(d)) : UINT64_MAX;
  }
};

struct DictEntry {
  std::string first;
  Value second;
};

inline const Value* Value::get(const char* key) const {
  for (const auto& kv : dict)
    if (kv.first == key) return &kv.second;
  return nullptr;
}

bool equal(const Value& a, const Value& b) {
  if (a.t != b.t) {
    // a string matches data holding the same bytes (device tree properties are data)
    auto bytes = [](const Value& v, std::string* out) {
      if (v.t == Value::kString) { *out = v.s; return true; }
      if (v.t == Value::kData) {
        *out = v.s;
        while (!out->empty() && out->back() == 0) out->pop_back();
        return true;
      }
      return false;
    };
    std::string x, y;
    return bytes(a, &x) && bytes(b, &y) && x == y;
  }
  switch (a.t) {
    case Value::kNumber: return a.is_float() || b.is_float() ? a.real() == b.real() : a.num == b.num;
    case Value::kBool: return a.b == b.b;
    case Value::kString: case Value::kData: return a.s == b.s;
    case Value::kArray: case Value::kSet:
      if (a.arr.size() != b.arr.size()) return false;
      for (size_t i = 0; i < a.arr.size(); ++i)
        if (!equal(a.arr[i], b.arr[i])) return false;
      return true;
    case Value::kDict:
      if (a.dict.size() != b.dict.size()) return false;
      for (const auto& kv : a.dict) {
        const Value* o = b.get(kv.first.c_str());
        if (!o || !equal(kv.second, *o)) return false;
      }
      return true;
    default: return true;
  }
}

// OSSerializeBinary.
class BinParser {
 public:
  BinParser(const uint8_t* p, size_t n) : p_(p), n_(n) {}
  bool parse(Value* out) {
    if (n_ < 4 || (p_[0] != 0xd3 && p_[0] != 0xd4)) return false;
    pos_ = 4;
    bool end;
    return one(out, &end);
  }

 private:
  bool word(uint32_t* w) {
    if (pos_ + 4 > n_) return false;
    memcpy(w, p_ + pos_, 4);
    pos_ += 4;
    return true;
  }
  bool one(Value* v, bool* end) {
    uint32_t key;
    if (!word(&key)) return false;
    uint32_t type = key & 0x7F000000u, len = key & 0x00FFFFFFu;
    *end = key & 0x80000000u;
    size_t padded = (len + 3) & ~3u;
    size_t my_index = objs_.size();
    objs_.emplace_back();
    switch (type) {
      case 0x01000000: case 0x02000000: case 0x03000000: {
        v->t = type == 0x01000000 ? Value::kDict : type == 0x02000000 ? Value::kArray : Value::kSet;
        bool e = len == 0;
        while (!e) {
          if (v->t == Value::kDict) {
            Value k;
            bool ke;
            if (!one(&k, &ke)) return false;
            Value val;
            if (!one(&val, &e)) return false;
            std::string ks = k.s;
            if (k.t == Value::kString && !ks.empty() && ks.back() == 0) ks.pop_back();
            v->dict.emplace_back(ks, std::move(val));
          } else {
            Value val;
            if (!one(&val, &e)) return false;
            v->arr.push_back(std::move(val));
          }
        }
        break;
      }
      case 0x04000000:  // number: len = bits, 8 bytes follow
        if (pos_ + 8 > n_) return false;
        v->t = Value::kNumber;
        v->bits = len;
        memcpy(&v->num, p_ + pos_, 8);
        pos_ += 8;
        break;
      case 0x08000000:  // symbol (length includes the NUL)
        if (pos_ + padded > n_) return false;
        v->t = Value::kString;
        v->s.assign(reinterpret_cast<const char*>(p_ + pos_), len ? len - 1 : 0);
        pos_ += padded;
        break;
      case 0x09000000:  // string
      case 0x0A000000:  // data
        if (pos_ + padded > n_) return false;
        v->t = type == 0x09000000 ? Value::kString : Value::kData;
        v->s.assign(reinterpret_cast<const char*>(p_ + pos_), len);
        pos_ += padded;
        break;
      case 0x0B000000:
        v->t = Value::kBool;
        v->b = len != 0;
        break;
      case 0x0C000000:  // reference to an earlier object
        if (len >= my_index) return false;
        *v = objs_[len];
        objs_.pop_back();
        return true;
      default:
        return false;
    }
    objs_[my_index] = *v;
    return true;
  }
  const uint8_t* p_;
  size_t n_, pos_ = 0;
  std::vector<Value> objs_;
};

void ser(std::vector<uint8_t>& o, const Value& v, bool last) {
  auto word = [&](uint32_t w) { o.insert(o.end(), reinterpret_cast<uint8_t*>(&w), reinterpret_cast<uint8_t*>(&w) + 4); };
  auto bytes = [&](const void* p, size_t n) {
    o.insert(o.end(), static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + n);
    while (o.size() & 3) o.push_back(0);
  };
  uint32_t e = last ? 0x80000000u : 0;
  switch (v.t) {
    case Value::kDict: {
      word(0x01000000u | e | static_cast<uint32_t>(v.dict.size()));
      for (size_t i = 0; i < v.dict.size(); ++i) {
        word(0x08000000u | static_cast<uint32_t>(v.dict[i].first.size() + 1));
        bytes(v.dict[i].first.c_str(), v.dict[i].first.size() + 1);
        ser(o, v.dict[i].second, i + 1 == v.dict.size());
      }
      break;
    }
    case Value::kArray: case Value::kSet:
      word((v.t == Value::kArray ? 0x02000000u : 0x03000000u) | e | static_cast<uint32_t>(v.arr.size()));
      for (size_t i = 0; i < v.arr.size(); ++i) ser(o, v.arr[i], i + 1 == v.arr.size());
      break;
    case Value::kNumber:
      word(0x04000000u | e | v.bits);
      bytes(&v.num, 8);
      break;
    case Value::kString:
      word(0x09000000u | e | static_cast<uint32_t>(v.s.size()));
      bytes(v.s.data(), v.s.size());
      break;
    case Value::kData:
      word(0x0A000000u | e | static_cast<uint32_t>(v.s.size()));
      bytes(v.s.data(), v.s.size());
      break;
    case Value::kBool:
      word(0x0B000000u | e | (v.b ? 1 : 0));
      break;
    default:
      word(0x0A000000u | e);
      break;
  }
}

std::vector<uint8_t> serialize(const Value& v) {
  std::vector<uint8_t> o = {0xd3, 0, 0, 0};
  ser(o, v, true);
  return o;
}

// IOKit's XML (OSSerialize): no plist wrapper.
void xml(std::string& o, const Value& v) {
  auto esc = [&](const std::string& s) {
    for (char ch : s) {
      if (ch == '<') o += "&lt;";
      else if (ch == '>') o += "&gt;";
      else if (ch == '&') o += "&amp;";
      else o += ch;
    }
  };
  static const char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  switch (v.t) {
    case Value::kDict:
      o += "<dict>";
      for (const auto& kv : v.dict) {
        o += "<key>";
        esc(kv.first);
        o += "</key>";
        xml(o, kv.second);
      }
      o += "</dict>";
      break;
    case Value::kArray: case Value::kSet:
      o += v.t == Value::kArray ? "<array>" : "<set>";
      for (const auto& x : v.arr) xml(o, x);
      o += v.t == Value::kArray ? "</array>" : "</set>";
      break;
    case Value::kNumber: {
      char b[64];
      snprintf(b, sizeof b, "<integer size=\"%u\">0x%llx</integer>", v.bits, (unsigned long long)v.num);
      o += b;
      break;
    }
    case Value::kString: o += "<string>"; esc(v.s); o += "</string>"; break;
    case Value::kBool: o += v.b ? "<true/>" : "<false/>"; break;
    case Value::kData: {
      o += "<data>";
      const auto* d = reinterpret_cast<const uint8_t*>(v.s.data());
      size_t n = v.s.size();
      for (size_t i = 0; i < n; i += 3) {
        uint32_t x = d[i] << 16 | (i + 1 < n ? d[i + 1] << 8 : 0) | (i + 2 < n ? d[i + 2] : 0);
        o += kB64[(x >> 18) & 63];
        o += kB64[(x >> 12) & 63];
        o += i + 1 < n ? kB64[(x >> 6) & 63] : '=';
        o += i + 2 < n ? kB64[x & 63] : '=';
      }
      o += "</data>";
      break;
    }
    default: break;
  }
}

// A small XML reader for matching dictionaries.
class XmlParser {
 public:
  explicit XmlParser(const std::string& s, bool surface) : s_(s), surface_(surface) {}
  bool parse(Value* v) { skip(); return value(v); }

 private:
  void skip() { while (p_ < s_.size() && (s_[p_] == ' ' || s_[p_] == '\n' || s_[p_] == '\t' || s_[p_] == '\r')) ++p_; }
  bool tag(std::string* name, bool* close, bool* empty) {
    skip();
    if (p_ >= s_.size() || s_[p_] != '<') return false;
    size_t e = s_.find('>', p_);
    if (e == std::string::npos) return false;
    std::string t = s_.substr(p_ + 1, e - p_ - 1);
    p_ = e + 1;
    *close = !t.empty() && t[0] == '/';
    *empty = !t.empty() && t.back() == '/';
    if (*close) t = t.substr(1);
    if (*empty) t.pop_back();
    size_t sp = t.find_first_of(" \t");
    *name = sp == std::string::npos ? t : t.substr(0, sp);
    return true;
  }
  std::string text() {
    size_t e = s_.find('<', p_);
    std::string t = s_.substr(p_, e - p_);
    p_ = e;
    std::string r;
    for (size_t i = 0; i < t.size(); ++i) {
      if (t[i] == '&') {
        if (!t.compare(i, 4, "&lt;")) { r += '<'; i += 3; continue; }
        if (!t.compare(i, 4, "&gt;")) { r += '>'; i += 3; continue; }
        if (!t.compare(i, 5, "&amp;")) { r += '&'; i += 4; continue; }
      }
      r += t[i];
    }
    return r;
  }
  bool value(Value* v) {
    std::string name;
    bool close, empty;
    if (!tag(&name, &close, &empty) || close) return false;
    if (name == "true" || name == "false") { v->t = Value::kBool; v->b = name == "true"; return true; }
    if (name == "dict" || name == "array" || name == "set") {
      v->t = name == "dict" ? Value::kDict : name == "array" ? Value::kArray : Value::kSet;
      if (empty) return true;
      while (true) {
        size_t save = p_;
        std::string n2;
        bool c2, e2;
        if (!tag(&n2, &c2, &e2)) return false;
        if (c2) return true;
        if (v->t == Value::kDict) {
          if (n2 != "key") return false;
          std::string k = text();
          tag(&n2, &c2, &e2);
          Value val;
          if (!value(&val)) return false;
          v->dict.emplace_back(k, std::move(val));
        } else {
          p_ = save;
          Value val;
          if (!value(&val)) return false;
          v->arr.push_back(std::move(val));
        }
      }
    }
    std::string t = empty ? std::string() : text();
    if (!empty) { std::string n2; bool c2, e2; tag(&n2, &c2, &e2); }
    if (name == "string") { v->t = Value::kString; v->s = t; return true; }
    if (name == "integer") { v->t = Value::kNumber; v->num = strtoull(t.c_str(), nullptr, 0); return true; }
    if (surface_ && name == "real") {
      char* end;
      const double number = strtod(t.c_str(), &end);
      if (end == t.c_str() || t.find_first_not_of(" \t\r\n", end - t.c_str()) != std::string::npos)
        return false;
      v->t = Value::kNumber;
      v->bits = 63;  // same representation as a binary double
      memcpy(&v->num, &number, sizeof number);
      return true;
    }
    if (name == "data") {
      v->t = Value::kData;
      uint32_t acc = 0;
      int nbits = 0;
      for (char ch : t) {
        const char* k = strchr("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/", ch);
        if (!k || !ch) continue;
        acc = acc << 6 | static_cast<uint32_t>(k - "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/");
        nbits += 6;
        if (nbits >= 8) { nbits -= 8; v->s += static_cast<char>((acc >> nbits) & 0xFF); }
      }
      return true;
    }
    v->t = Value::kString;
    v->s = t;
    return true;
  }
  const std::string& s_;
  const bool surface_;
  size_t p_ = 0;
};

// ---- registry ---------------------------------------------------------------------------------

struct Node {
  std::string name, cls;
  std::vector<std::string> chain;
  uint64_t id = 0;
  int planes = 0;  // 1 IOService, 2 IODeviceTree
  Value props;
  int parent = -1;
  int keyboard = -1;  // slot on the panel link, or not a keyboard
  int mouse = -1;
  int gamepad = -1;
  bool hotplug() const { return keyboard >= 0 || mouse >= 0 || gamepad >= 0; }
  std::vector<int> children;
  std::string socket;  // a package's service (iokit_package.h): where its daemon listens
};

std::vector<Node> g_nodes;
int g_dt_root = -1;
int g_battery = -1;  // the power source (kernel/battery.h)
std::atomic<bool> g_loaded{false};
Lock g_load_lock;
// The host's input devices: services of the generic desktop page.
constexpr uint32_t kUsagePageGenericDesktop = 0x01, kUsageGamepad = 0x05, kUsageKeyboard = 0x06;
constexpr uint32_t kUsagePageKeyboard = 0x07, kUsageKeyboardPower = 0x66;
int hid_node_of(uint32_t page, uint32_t usage);
struct InputSlot {
  int node = -1, source = -1;
  // Only delivered reports advance held/buttons/axes. Inventory packets (which
  // contain borrowed pointers) are never queued.
  std::deque<hostlink::Input> pending;
};
struct KeyboardSlot : InputSlot {
  uint32_t leds = 0;
  std::vector<uint32_t> held;  // page << 16 | usage, in press order; g_hid_lock
};
KeyboardSlot g_keyboards[hostlink::kKeyboards];
struct ButtonSlot : InputSlot {
  uint32_t buttons = 0;
};
ButtonSlot g_mice[hostlink::kMice];
enum PadCapability : uint32_t {
  kPadAccel = 2, kPadRGB = 16, kPadPaddles = 32, kPadPair = 64, kPadGyro = 128, kPadSurface = 256,
};
struct GamepadSlot : ButtonSlot {
  float axes[6] = {}, touch[4] = {};
  uint32_t contacts = 0, sequence = 0;
};
struct PadSettings {
  int color = -1;
  bool motion = true;
};
GamepadSlot g_gamepads[hostlink::kGamepads];

InputSlot& input_slot(const Node& n) {
  if (n.keyboard >= 0) return g_keyboards[n.keyboard];
  if (n.gamepad >= 0) return g_gamepads[n.gamepad];
  return g_mice[n.mouse];
}
// backboardd receives device changes, but every process reads the same registry.
struct InputRegistry {
  shm::Lock lock;
  hostlink::DeviceInfo keyboards[hostlink::kKeyboards], mice[hostlink::kMice];
  hostlink::DeviceInfo gamepads[hostlink::kGamepads];
  uint32_t pad_generation[hostlink::kGamepads]{};
  uint32_t keyboard_generation[hostlink::kKeyboards]{}, mouse_generation[hostlink::kMice]{};
  PadSettings settings[hostlink::kGamepads];

  uint32_t& generation(const Node& n) {
    if (n.gamepad >= 0) return pad_generation[n.gamepad];
    return n.mouse >= 0 ? mouse_generation[n.mouse] : keyboard_generation[n.keyboard];
  }

  hostlink::DeviceInfo& device(const Node& n) {
    if (n.gamepad >= 0) return gamepads[n.gamepad];
    return n.mouse >= 0 ? mice[n.mouse] : keyboards[n.keyboard];
  }
};
InputRegistry* g_inputs;

bool published(const Node& n) {
  if (!n.hotplug()) return true;
  shm::Hold hold(g_inputs->lock);
  return g_inputs->device(n).flags & 1;
}

// A registry slot survives unplug, but its service, sender ID and rights do not.
uint64_t object_data(int node) {
  const Node& n = g_nodes[node];
  if (!n.hotplug()) return node;
  shm::Hold hold(g_inputs->lock);
  return uint64_t(g_inputs->generation(n)) << 32 | node;
}

uint64_t registry_id(uint64_t data) {
  return g_nodes[uint32_t(data)].id + (data & 0xffffffff00000000ull);
}

bool current_input(const Node& n, uint32_t generation) {
  if (!n.hotplug()) return true;
  shm::Hold hold(g_inputs->lock);
  return (g_inputs->device(n).flags & 1) && g_inputs->generation(n) == generation;
}

char g_serial_override[64];
std::string g_default_serial;

int add_node(const Value& v, int parent) {
  int idx = static_cast<int>(g_nodes.size());
  g_nodes.emplace_back();
  Node n;
  if (const Value* x = v.get("name")) n.name = x->s;
  if (const Value* x = v.get("class")) n.cls = x->s;
  if (const Value* x = v.get("chain"))
    for (const auto& c : x->arr) n.chain.push_back(c.s);
  if (const Value* x = v.get("id")) n.id = x->num;
  if (const Value* x = v.get("planes")) n.planes = static_cast<int>(x->num);
  if (const Value* x = v.get("props")) n.props = *x;
  n.parent = parent;
  g_nodes[idx] = std::move(n);
  if (const Value* x = v.get("children"))
    for (const auto& c : x->arr) {
      // The Camera2 provider builds its preview graph on Metal. With no
      // accelerator for cameracaptured, announcing the camera makes the
      // service abort repeatedly ("Output can't be nil", #1672).
      const Value* name = c.get("name");
      if (name && name->s == "iDroidCamera") {
        const Value* cls = c.get("class");
        if (cls && cls->s == "AppleCamera" &&
            (!gpu::present() || gpu::kept_from("cameracaptured"))) continue;
      }
      int ci = add_node(c, idx);
      g_nodes[idx].children.push_back(ci);
    }
  if (g_nodes[idx].name == "device-tree" && g_dt_root < 0) g_dt_root = idx;
  return idx;
}

// The Apple Credential Manager, the kext that holds the authentication contexts (what
// LocalAuthentication, coreauthd and Settings' passcode screens create and ask). Its client
// library (ACMKernelControl: IOServiceMatching("AppleCredentialManager"), IOServiceOpen type
// 0, then one struct method, selector 0, a command in and its answer out) finds no such
// service here: ACMContextCreate fails with -5, and Photos' Recently Deleted then asks for a
// passcode that was never set. The service is published so the library gets its connection;
// each command's id is logged (--log missing).
void add_credential_manager() {
  int parent = -1;
  uint64_t top = 0;
  for (size_t i = 0; i < g_nodes.size(); ++i) {
    if (g_nodes[i].cls == "AppleCredentialManager") return;
    if (parent < 0 && g_nodes[i].cls == "IOResources") parent = static_cast<int>(i);
    if (g_nodes[i].id > top) top = g_nodes[i].id;
  }
  if (parent < 0) return;
  auto str = [](const char* s) {
    Value v;
    v.t = Value::kString;
    v.s = s;
    return v;
  };
  Node n;
  n.name = n.cls = "AppleCredentialManager";
  n.chain = {"AppleCredentialManager", "IOService", "IORegistryEntry", "OSObject"};
  n.id = top + 1;
  n.planes = 1;
  n.props.t = Value::kDict;
  n.props.dict = {{"IOClass", str("AppleCredentialManager")},
                  {"IOProviderClass", str("IOResources")},
                  {"IOUserClientClass", str("AppleCredentialManagerUserClient")}};
  n.parent = parent;
  g_nodes[parent].children.push_back(static_cast<int>(g_nodes.size()));
  g_nodes.push_back(std::move(n));
}

bool conforms(const Node& n, const std::string& cls);
bool accepting(const std::string& cls);

// The services packages publish (iokit_package.h), where the boot allows packages theirs:
// under IOResources, as the services no hardware stands behind are. A package's service is
// one the system does not have: a class a node already has, or stands for, is left out.
void add_package_services() {
  if (!proc::g_sileo_enabled) return;
  char hp[path::kMax];
  if (path::resolve("/System/Library/Caches/idroid/package-services.bin", true, hp) != 0) return;
  int fd = open(hp, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return;
  std::vector<uint8_t> buf;
  uint8_t tmp[16384];
  ssize_t r;
  while ((r = read(fd, tmp, sizeof tmp)) > 0 && buf.size() < (4u << 20)) buf.insert(buf.end(), tmp, tmp + r);
  close(fd);
  Value root;
  if (!BinParser(buf.data(), buf.size()).parse(&root)) {
    ILOG(kLoad, "IOKit: the packages' services cannot be read (%s)", hp);
    return;
  }
  const Value* services = root.get("services");
  if (!services) return;
  int parent = -1;
  uint64_t top = 0;
  for (size_t i = 0; i < g_nodes.size(); ++i) {
    if (parent < 0 && g_nodes[i].cls == "IOResources") parent = static_cast<int>(i);
    if (g_nodes[i].id > top) top = g_nodes[i].id;
  }
  if (parent < 0) return;
  for (const Value& v : services->arr) {
    const Value* cls = v.get("class");
    const Value* socket = v.get("socket");
    const Value* props = v.get("props");
    if (!cls || cls->s.empty() || !socket || socket->s.empty() || !props || props->t != Value::kDict) continue;
    bool taken = accepting(cls->s);
    for (size_t i = 0; i < g_nodes.size() && !taken; ++i) taken = conforms(g_nodes[i], cls->s);
    if (taken) {
      ILOG(kLoad, "IOKit: a package's service %s is left out: the system has that class", cls->s.c_str());
      continue;
    }
    Node n;
    n.name = n.cls = cls->s;
    n.chain = {cls->s, "IOService", "IORegistryEntry", "OSObject"};
    n.id = ++top;
    n.planes = 1;
    n.props = *props;
    n.socket = socket->s;
    n.parent = parent;
    g_nodes[parent].children.push_back(static_cast<int>(g_nodes.size()));
    g_nodes.push_back(std::move(n));
    ILOG(kLoad, "IOKit: a package's service %s (%s)", cls->s.c_str(), socket->s.c_str());
  }
}

void add_virtual_services() {
  int platform = -1;
  uint64_t top = 0;
  for (size_t i = 0; i < g_nodes.size(); ++i) {
    if (platform < 0 && g_nodes[i].cls == "AppleARMPE") platform = static_cast<int>(i);
    if (g_nodes[i].id > top) top = g_nodes[i].id;
  }
  if (platform < 0) return;
  auto publish = [&](Node n) {
    n.id = ++top;
    n.planes = 1;
    n.props.t = Value::kDict;
    n.parent = platform;
    g_nodes[platform].children.push_back(static_cast<int>(g_nodes.size()));
    g_nodes.push_back(std::move(n));
  };

  Node hid;
  hid.name = hid.cls = "IOHIDResource";
  hid.chain = {"IOHIDResource", "IOService", "IORegistryEntry", "OSObject"};
  publish(std::move(hid));

  if (identity::mac()) {
    Node disk;
    disk.name = disk.cls = "IOBlockStorageDriver";
    disk.chain = {"IOBlockStorageDriver", "IOService", "IORegistryEntry", "OSObject"};
    publish(std::move(disk));
  }

  auto str = [](const char* s) {
    Value v;
    v.t = Value::kString;
    v.s = s;
    return v;
  };
  if (bluetooth::socket_path) {
    // iPhone14,7 / 24B156 service matches and HWIdentifiers reported in
    // tiann/iDroid#1684. The firmware selects its own radio image.
    auto service = [&](const char* cls, const char* base = nullptr) -> Node& {
      Node n;
      n.name = n.cls = cls;
      n.chain = {cls, "IOService", "IORegistryEntry", "OSObject"};
      if (base) n.chain.insert(n.chain.begin() + 1, base);
      n.props.dict.emplace_back("IOClass", str(cls));
      publish(std::move(n));
      return g_nodes.back();
    };
    Value chip, ids;
    chip.t = Value::kNumber;
    chip.num = 0x4387;
    ids.t = Value::kDict;
    ids.dict = {{"C", chip}, {"s", str("C2")}, {"P", str("Koa")}, {"V", str("USI")}};
    service("AppleOLYHAL").props.dict.emplace_back("HWIdentifiers", std::move(ids));
    service("AppleBluetoothModule");
    service("AppleConvergedIPCOLYBTControl", "AppleConvergedIPCControl");
  }

  // Metal looks up the guest driver bundle on an IOAcceleratorES service.
  if (!gpu::present()) return;
  auto flag = [](bool b) {
    Value v;
    v.t = Value::kBool;
    v.b = b;
    return v;
  };
  Node n;
  n.name = n.cls = "RgfxAccelerator";
  n.chain = {"RgfxAccelerator", "IOGPU", gpu::kServiceClass, "IOGraphicsAccelerator2",
             "IOAccelerator", "IOService", "IORegistryEntry", "OSObject"};
  n.props.dict = {{"IOClass", str("RgfxAccelerator")},
                  {"IOProviderClass", str("IOResources")},
                  {"IOMatchCategory", str(gpu::kServiceClass)},
                  {"MetalPluginName", str("reims-graphics")},
                  {"MetalPluginClassName", str("RgfxMetalDevice")},
                  {"IOGLESBundleName", str("AppleMetalGLRenderer")},
                  {"IOGLESMetalBundleName", str("AppleMetalGLRenderer")},
                  {"IOGLESDefaultUseMetal", flag(true)}};
  publish(std::move(n));
}

bool conforms(const Node& n, const std::string& cls);
// The network stack's service, as XNU publishes it at boot. configd's InterfaceNamer waits
// for it before it publishes State:/Plugin/InterfaceNamer; without it, only after its
// stack timeout (300 s), and SCNetworkInterfaceCopyAll (Settings, ...) waits that long for
// the key. With the service and no IONetworkInterface to name, the key comes at once.
// Added here rather than by fwprep so that a root prepared before has it too. Attached to
// IOResources, its provider (IONetworkingFamily matches it there).
void add_network_stack() {
  int resources = -1;
  int platform = -1;
  bool have_stack = false;
  bool have_iface = false;
  uint64_t top = 0;
  for (size_t i = 0; i < g_nodes.size(); ++i) {
    if (g_nodes[i].cls == "IONetworkStack") have_stack = true;
    if (g_nodes[i].cls == "IONetworkInterface") have_iface = true;
    if (resources < 0 && g_nodes[i].cls == "IOResources") resources = static_cast<int>(i);
    if (platform < 0 && g_nodes[i].cls == "AppleARMPE") platform = static_cast<int>(i);
    if (g_nodes[i].id > top) top = g_nodes[i].id;
  }
  auto str = [](const char* s) {
    Value v;
    v.t = Value::kString;
    v.s = s;
    return v;
  };
  auto num = [](uint64_t x, uint32_t bits = 64) {
    Value v;
    v.t = Value::kNumber;
    v.num = x;
    v.bits = bits;
    return v;
  };
  auto flag = [](bool b) {
    Value v;
    v.t = Value::kBool;
    v.b = b;
    return v;
  };
  auto bytes = [](const uint8_t* p, size_t n) {
    Value v;
    v.t = Value::kData;
    v.s.assign(reinterpret_cast<const char*>(p), n);
    return v;
  };
  if (!have_stack && resources >= 0) {
    Node n;
    n.name = n.cls = "IONetworkStack";
    n.chain = {"IONetworkStack", "IOService", "IORegistryEntry", "OSObject"};
    n.id = ++top;
    n.planes = 1;
    n.props.t = Value::kDict;
    n.props.dict = {{"IOClass", str("IONetworkStack")},
                    {"IOProviderClass", str("IOResources")},
                    {"IOMatchCategory", str("IONetworkStack")},
                    {"IOUserClientClass", str("IONetworkStackUserClient")}};
    n.parent = resources;
    g_nodes[resources].children.push_back(static_cast<int>(g_nodes.size()));
    g_nodes.push_back(std::move(n));
  }
  if (!have_iface && platform >= 0) {
    if (wifi::enabled()) {
      // Expose a Wi-Fi device-tree node (IODeviceTree:/wlan) and an IO80211Controller /
      // IO80211Interface pair for en0 so launchd spawns wifid and configd names en0 as Wi-Fi.
      bool have_dt_wlan = false;
      for (size_t i = 0; i < g_nodes.size(); ++i) {
        if ((g_nodes[i].planes & 2) && g_nodes[i].name == "wlan") have_dt_wlan = true;
      }
      if (!have_dt_wlan && g_dt_root >= 0) {
        Node dt;
        dt.name = "wlan";
        dt.cls = "IOPlatformDevice";
        dt.chain = {"IOPlatformDevice", "IOService", "IORegistryEntry", "OSObject"};
        dt.id = ++top;
        dt.planes = 2;
        dt.props.t = Value::kDict;
        dt.props.dict = {{"name", bytes(reinterpret_cast<const uint8_t*>("wlan"), 5)},
                         {"compatible", bytes(reinterpret_cast<const uint8_t*>("wlan"), 5)},
                         {"device_type", bytes(reinterpret_cast<const uint8_t*>("network"), 8)},
                         {"mac-address-wifi0", bytes(device_id::mac_wifi(), 6)}};
        dt.parent = g_dt_root;
        g_nodes[g_dt_root].children.push_back(static_cast<int>(g_nodes.size()));
        g_nodes.push_back(std::move(dt));
      }

      int bus_idx = static_cast<int>(g_nodes.size());
      Node bus;
      bus.name = "wlan";
      bus.cls = "AppleARMIODevice";
      bus.chain = {"AppleARMIODevice", "IOService", "IORegistryEntry", "OSObject"};
      bus.id = ++top;
      bus.planes = 1;
      bus.props.t = Value::kDict;
      bus.props.dict = {{"name", str("wlan")},
                        {"IOClass", str("AppleARMIODevice")}};
      bus.parent = platform;
      g_nodes[platform].children.push_back(bus_idx);
      g_nodes.push_back(std::move(bus));

      int ctl_idx = static_cast<int>(g_nodes.size());
      Node ctl;
      ctl.name = "iDroidWLANController";
      ctl.cls = "IO80211Controller";
      ctl.chain = {"IO80211Controller", "IOEthernetController", "IONetworkController",
                   "IOService", "IORegistryEntry", "OSObject"};
      ctl.id = ++top;
      ctl.planes = 1;
      ctl.props.t = Value::kDict;
      ctl.props.dict = {{"IOClass", str("IO80211Controller")},
                        {"IOProviderClass", str("AppleARMIODevice")},
                        {"IOMACAddress", bytes(device_id::mac_wifi(), 6)},
                        {"IOBuiltin", flag(true)}};
      ctl.parent = bus_idx;
      g_nodes[bus_idx].children.push_back(ctl_idx);
      g_nodes.push_back(std::move(ctl));

      int if_idx = static_cast<int>(g_nodes.size());
      Node iface;
      iface.name = "en0";
      iface.cls = "IO80211Interface";
      iface.chain = {"IO80211Interface", "IOEthernetInterface", "IONetworkInterface",
                     "IOService", "IORegistryEntry", "OSObject"};
      iface.id = ++top;
      iface.planes = 1;
      iface.props.t = Value::kDict;
      iface.props.dict = {{"IOClass", str("IO80211Interface")},
                          {"IOProviderClass", str("IO80211Controller")},
                          {"IOInterfaceName", str("en0")},
                          {"BSD Name", str("en0")},
                          {"IOInterfaceNamePrefix", str("en")},
                          {"IOInterfaceUnit", num(0, 32)},
                          {"IOInterfaceType", num(6, 32)},
                          {"IOBuiltin", flag(true)},
                          {"IOPrimaryInterface", flag(true)},
                          {"IO80211InterfaceRole", str("Infrastructure")},
                          {"IOMACAddress", bytes(device_id::mac_wifi(), 6)}};
      iface.parent = ctl_idx;
      g_nodes[ctl_idx].children.push_back(if_idx);
      g_nodes.push_back(std::move(iface));
      return;
    }
    // configd's SCNetworkInterfaceCreateWithIONetworkInterfaceObject walks up two
    // IOService parents: interface (IOEthernetInterface "en0") -> controller
    // (IOEthernetController) -> bus. Keep the bus named "ethernet" rather than "wlan"
    // so launchd does not spawn wifid (which hangs clients when no Wi-Fi hardware exists).
    const uint8_t* en0_mac = device_id::mac_wifi();
    int bus_idx = static_cast<int>(g_nodes.size());
    Node bus;
    bus.name = "idroid-net";
    bus.cls = "IOService";
    bus.chain = {"IOService", "IORegistryEntry", "OSObject"};
    bus.id = ++top;
    bus.planes = 1;
    bus.props.t = Value::kDict;
    bus.props.dict = {{"name", str("ethernet")}};
    bus.parent = platform;
    g_nodes[platform].children.push_back(bus_idx);
    g_nodes.push_back(std::move(bus));

    int ctl_idx = static_cast<int>(g_nodes.size());
    Node ctl;
    ctl.name = ctl.cls = "IOEthernetController";
    ctl.chain = {"IOEthernetController", "IONetworkController", "IOService", "IORegistryEntry", "OSObject"};
    ctl.id = ++top;
    ctl.planes = 1;
    ctl.props.t = Value::kDict;
    ctl.props.dict = {{"IOClass", str("IOEthernetController")},
                      {"IOProviderClass", str("IOService")},
                      {"IOMACAddress", bytes(en0_mac, 6)},
                      {"IOBuiltin", flag(true)}};
    ctl.parent = bus_idx;
    g_nodes[bus_idx].children.push_back(ctl_idx);
    g_nodes.push_back(std::move(ctl));

    int if_idx = static_cast<int>(g_nodes.size());
    Node iface;
    iface.name = "en0";
    iface.cls = "IOEthernetInterface";
    iface.chain = {"IOEthernetInterface", "IONetworkInterface", "IOService", "IORegistryEntry", "OSObject"};
    iface.id = ++top;
    iface.planes = 1;
    iface.props.t = Value::kDict;
    iface.props.dict = {{"IOClass", str("IOEthernetInterface")},
                        {"IOProviderClass", str("IOEthernetController")},
                        {"BSD Name", str("en0")},
                        {"IOInterfaceNamePrefix", str("en")},
                        {"IOInterfaceUnit", num(0)},
                        {"IOInterfaceType", num(6)},
                        {"IOBuiltin", flag(true)},
                        {"IOPrimaryInterface", flag(true)},
                        {"IOMACAddress", bytes(en0_mac, 6)}};
    iface.parent = ctl_idx;
    g_nodes[ctl_idx].children.push_back(if_idx);
    g_nodes.push_back(std::move(iface));
  }
}

// The SMC's keys endpoint, which every device has and the firmware's daemons open without
// checking: libSMC matches "AppleSMC" and treats a failed open as an error of each call, and
// PerfPowerServices walks the keys by index (SMCGetKeyFromIndex) until the SMC answers that the
// index is out of range, so without the service it never stops. Nothing here models the SMC's
// keys: the endpoint has none (its client's selector 2). It hangs below IOResources, in the
// IOService plane: the device tree's "smc" node is in IODeviceTree's alone.
void add_smc() {
  int parent = -1;
  uint64_t top = 0;
  for (size_t i = 0; i < g_nodes.size(); ++i) {
    if (conforms(g_nodes[i], "AppleSMC")) return;
    if (parent < 0 && g_nodes[i].cls == "IOResources") parent = static_cast<int>(i);
    if (g_nodes[i].id > top) top = g_nodes[i].id;
  }
  if (parent < 0) return;
  auto str = [](const char* s) {
    Value v;
    v.t = Value::kString;
    v.s = s;
    return v;
  };
  Node n;
  n.name = n.cls = "AppleSMCKeysEndpoint";
  n.chain = {"AppleSMCKeysEndpoint", "AppleSMC", "IOService", "IORegistryEntry", "OSObject"};
  n.id = top + 1;
  n.planes = 1;
  n.props.t = Value::kDict;
  n.props.dict = {{"IOClass", str("AppleSMCKeysEndpoint")},
                  {"IOProviderClass", str("IOResources")},
                  {"IOUserClientClass", str("AppleSMCClient")}};
  n.parent = parent;
  g_nodes[parent].children.push_back(static_cast<int>(g_nodes.size()));
  g_nodes.push_back(std::move(n));
}

// What the actuator's driver publishes when the actuator's firmware runs. The audio server
// starts its haptic server (com.apple.audio.hapticd) at the first match of this class and not
// before, so without the service every haptic ends at a connection nobody accepts. The
// actuator here is the audio driver's device (guest/audio), which needs no firmware: the
// service is there from the start, on a device whose device tree has haptics.
void add_haptics() {
  int parent = -1;
  uint64_t top = 0;
  for (size_t i = 0; i < g_nodes.size(); ++i) {
    if (g_nodes[i].cls == "AHSFirmwareReadyNotifier") return;
    if (parent < 0 && g_nodes[i].name == "haptics-support-interface") parent = static_cast<int>(i);
    if (g_nodes[i].id > top) top = g_nodes[i].id;
  }
  if (parent < 0) return;
  Value cls;
  cls.t = Value::kString;
  cls.s = "AHSFirmwareReadyNotifier";
  Node n;
  n.name = n.cls = cls.s;
  n.chain = {cls.s, "IOService", "IORegistryEntry", "OSObject"};
  n.id = top + 1;
  n.planes = 1;
  n.props.t = Value::kDict;
  n.props.dict = {{"IOClass", cls}};
  n.parent = parent;
  g_nodes[parent].children.push_back(static_cast<int>(g_nodes.size()));
  g_nodes.push_back(std::move(n));
}

Value make_num(uint64_t n, uint32_t bits = 64) {
  Value v;
  v.t = Value::kNumber;
  v.num = n;
  v.bits = bits;
  return v;
}

void set_prop(Value& dict, const char* key, Value val) {
  if (dict.t != Value::kDict) dict.t = Value::kDict;
  for (auto& kv : dict.dict) {
    if (kv.first == key) {
      kv.second = std::move(val);
      return;
    }
  }
  dict.dict.emplace_back(key, std::move(val));
}

void sync_display_timing() {
  if (!g_panel_width && !g_panel_height && hostlink::g_refresh_hz <= 0) return;
  auto find_mut = [](Value& dict, const char* key) -> Value* {
    if (dict.t != Value::kDict) return nullptr;
    for (auto& kv : dict.dict)
      if (kv.first == key) return &kv.second;
    return nullptr;
  };
  const uint32_t w = kPanelWidth;
  const uint32_t h = kPanelHeight;
  const uint32_t ppi = kPanelPpi ? kPanelPpi : 227;
  const uint32_t hz = hostlink::g_refresh_hz > 0 ? static_cast<uint32_t>(hostlink::g_refresh_hz) : 0;
  for (auto& n : g_nodes) {
    if (n.cls != "IOMobileFramebufferShim") continue;
    if (hz) {
      // Refresh attributes are intervals, not Hz: 32.32 seconds and guest Mach ticks.
      // Publish them even on the phone, whose shim has no TimingElements. The virtual
      // panel has one boot-time beat; do not advertise an adaptive refresh range.
      Value refresh;
      const uint64_t fixed = (uint64_t{1} << 32) / hz;
      const uint64_t ticks = commpage::kFrequency / hz;
      set_prop(refresh, "displayMinRefreshInterval", make_num(fixed));
      set_prop(refresh, "displayMaxRefreshInterval", make_num(fixed));
      set_prop(refresh, "displayMinRefreshIntervalMachTime", make_num(ticks));
      set_prop(refresh, "displayMaxRefreshIntervalMachTime", make_num(ticks));
      set_prop(refresh, "displayRefreshStep", make_num(0));
      set_prop(refresh, "displayRefreshStepMachTime", make_num(0));
      set_prop(n.props, "IOMFBDisplayRefresh", std::move(refresh));
    }
    Value* timings = find_mut(n.props, "TimingElements");
    if (!timings || timings->t != Value::kArray || timings->arr.empty()) continue;
    Value& elem = timings->arr[0];
    if (g_panel_width && g_panel_height) {
      if (Value* ha = find_mut(elem, "HorizontalAttributes")) {
        set_prop(*ha, "Active", make_num(w, 32));
        set_prop(*ha, "Total", make_num(w + 80, 32));
      }
      if (Value* va = find_mut(elem, "VerticalAttributes")) {
        set_prop(*va, "Active", make_num(h, 32));
        set_prop(*va, "Total", make_num(h + 60, 32));
      }
      set_prop(n.props, "IOFBTransform", make_num(w > h ? 0 : 3, 32));
      if (Value* da = find_mut(n.props, "DisplayAttributes")) {
        if (Value* pa = find_mut(*da, "ProductAttributes")) {
          uint32_t w_cm = std::max(1u, static_cast<uint32_t>((uint64_t)w * 254 / (ppi * 100)));
          uint32_t h_cm = std::max(1u, static_cast<uint32_t>((uint64_t)h * 254 / (ppi * 100)));
          set_prop(*pa, "MaxHorizontalImageSize", make_num(w_cm, 32));
          set_prop(*pa, "MaxVerticalImageSize", make_num(h_cm, 32));
        }
      }
    }
    if (hz) {
      uint64_t rate16 = static_cast<uint64_t>(hz) << 16;
      if (Value* ha = find_mut(elem, "HorizontalAttributes")) {
        set_prop(*ha, "SyncRate", make_num(rate16, 32));
        set_prop(*ha, "PreciseSyncRate", make_num(rate16, 32));
      }
      if (Value* va = find_mut(elem, "VerticalAttributes")) {
        set_prop(*va, "SyncRate", make_num(rate16, 32));
        set_prop(*va, "PreciseSyncRate", make_num(rate16, 32));
      }
    }
    if (identity::mac()) {
      Value layers;
      layers.t = Value::kDict;
      set_prop(layers, "MaxNumLayers", make_num(2, 32));
      Value ffr;
      ffr.t = Value::kBool;
      ffr.b = false;
      set_prop(layers, "FullFrameRequired", std::move(ffr));
      set_prop(n.props, "IOMFBNumLayers", std::move(layers));
      Value tval;
      tval.t = Value::kBool;
      tval.b = true;
      set_prop(n.props, "IOMFBRGBMultiPlaneSupportKey", tval);
      set_prop(n.props, "IOMFBRGBSupportsCursorOnSCLregionKey", tval);
      // WindowServer's display source limits (update_display_limits, reading
      // IOMFBMaxSrcPixels): without this dictionary it caps scaled source surfaces at
      // 1920x1200, so display overrides could not add modes larger than that. The flat
      // budget is a 5120x4096 source raster, matching a Mac's IOMobileFramebufferShim.
      Value src;
      src.t = Value::kDict;
      set_prop(src, "MaxSrcBufferWidth", make_num(16384, 32));
      set_prop(src, "MaxSrcBufferHeight", make_num(16384, 32));
      set_prop(src, "MaxSrcRectWidth", make_num(5120, 32));
      set_prop(src, "MaxSrcRectTotal", make_num(5120ull * 4096, 32));
      set_prop(src, "IOMFBMaxCompressedSizeInBytes", make_num(0, 32));
      set_prop(n.props, "IOMFBMaxSrcPixels", std::move(src));
    }
  }
}

// The disk's size is the phone's storage, where the files are: statfs answers that storage's
// free space, and Settings takes the used space as the disk's size less that. The registry
// is made ahead of time, maybe on another machine, so its size (128 GB) is replaced here.
void size_disk() {
  char hp[path::kMax];
  path::resolve("/private/var", true, hp);
  struct statfs hs{};
  statfs(hp, &hs);
  const uint64_t size = static_cast<uint64_t>(hs.f_blocks) * hs.f_bsize;
  for (auto& n : g_nodes) {
    if (n.cls != "IOMedia" && n.cls != "AppleAPFSVolume") continue;
    for (auto& kv : n.props.dict)
      if (kv.first == "Size") kv.second.num = size;
  }
}

// The service graph is built independently in each guest process. Reserve identical
// node IDs even when a device connects after boot. Only attached devices match.
template <typename Slot, size_t N>
void add_devices(uint32_t usage, Slot (&slots)[N], int Node::*member) {
  int first = hid_node_of(kUsagePageGenericDesktop, usage);
  if (first < 0) return;
  // macOS uses the same usages for its built-in keyboard and trackpad.
  if (const Value* builtin = g_nodes[first].props.get("Built-In"); builtin && builtin->b) return;
  uint64_t last = 0;
  for (const auto& node : g_nodes) if (node.id > last) last = node.id;
  for (unsigned i = 0; i < N; ++i) {
    int index = first;
    if (i) {
      Node extra = g_nodes[first];
      extra.name += std::to_string(i);
      extra.id = ++last;
      index = static_cast<int>(g_nodes.size());
      g_nodes[extra.parent].children.push_back(index);
      g_nodes.push_back(std::move(extra));
    }
    g_nodes[index].*member = i;
    slots[i].node = index;
  }
}

// Exposes the device-tree root as IOPlatformExpertDevice in both IODeviceTree and IOService
// planes (matching XNU's platform expert device node) and populates IOPlatformSerialNumber
// and DeviceTree serial-number on both IOPlatformExpertDevice and AppleARMPE. libMobileGestalt
// queries IOServiceMatching("IOPlatformExpertDevice") for IOPlatformSerialNumber; without this
// class on a node in the registry, Settings > General > About shows "Not Available".
void configure_platform() {
  int platform = -1;
  for (size_t i = 0; i < g_nodes.size(); ++i) {
    if (g_nodes[i].cls == "AppleARMPE" || conforms(g_nodes[i], "IOPlatformExpert")) {
      platform = static_cast<int>(i);
      break;
    }
  }
  if (platform < 0 && g_dt_root < 0) return;

  if (g_default_serial.empty()) {
    if (g_dt_root >= 0) {
      if (const Value* v = g_nodes[g_dt_root].props.get("serial-number"); v && !v->s.empty()) {
        std::string s = v->s;
        while (!s.empty() && s.back() == 0) s.pop_back();
        if (!s.empty()) g_default_serial = std::move(s);
      }
    }
    if (g_default_serial.empty() && platform >= 0) {
      if (const Value* v = g_nodes[platform].props.get("IOPlatformSerialNumber"); v && !v->s.empty())
        g_default_serial = v->s;
    }
    if (g_default_serial.empty()) g_default_serial = "F2LXJ0NN0D27";
  }

  const bool is_mac = identity::mac();
  const bool is_pad = strncmp(identity::get().machine, "iPad", 4) == 0;
  const bool apply_identity = device_id::active() || device_id::read_failed();
  const std::string serial = g_serial_override[0]
                                 ? std::string(g_serial_override)
                                 : (apply_identity ? std::string(device_id::serial(is_mac, is_pad))
                                                   : g_default_serial);
  Value serial_str;
  serial_str.t = Value::kString;
  serial_str.s = serial;
  Value serial_data;
  serial_data.t = Value::kData;
  serial_data.s = serial;
  serial_data.s.push_back('\0');

  Value uuid_str;
  Value mlb_data;
  Value ecid_data;
  Value mac_wifi_data;
  Value mac_bt_data;
  Value mac_eth_data;
  if (apply_identity) {
    uuid_str.t = Value::kString;
    uuid_str.s = device_id::uuid_str(is_mac);

    mlb_data.t = Value::kData;
    mlb_data.s = device_id::mlb();
    mlb_data.s.push_back('\0');

    uint64_t ecid_le = device_id::ecid();
    uint8_t ecid_bytes[8];
    for (int i = 0; i < 8; ++i) ecid_bytes[i] = static_cast<uint8_t>((ecid_le >> (i * 8)) & 0xFFu);
    ecid_data.t = Value::kData;
    ecid_data.s.assign(reinterpret_cast<const char*>(ecid_bytes), sizeof ecid_bytes);

    mac_wifi_data.t = Value::kData;
    mac_wifi_data.s.assign(reinterpret_cast<const char*>(device_id::mac_wifi()), 6);
    mac_bt_data.t = Value::kData;
    mac_bt_data.s.assign(reinterpret_cast<const char*>(device_id::mac_bt()), 6);
    mac_eth_data.t = Value::kData;
    mac_eth_data.s.assign(reinterpret_cast<const char*>(device_id::mac_eth()), 6);
  }

  if (platform >= 0) {
    if (g_nodes[platform].cls == "AppleARMPE") {
      g_nodes[platform].chain = {"AppleARMPE", "IODTPlatformExpert", "IOPlatformExpert",
                                 "IOService", "IORegistryEntry", "OSObject"};
      if (g_dt_root < 0)
        g_nodes[platform].chain.insert(g_nodes[platform].chain.begin() + 3, "IOPlatformExpertDevice");
    } else if (g_dt_root < 0 && !conforms(g_nodes[platform], "IOPlatformExpertDevice")) {
      g_nodes[platform].chain.push_back("IOPlatformExpertDevice");
    }
    set_prop(g_nodes[platform].props, "IOPlatformSerialNumber", serial_str);
    set_prop(g_nodes[platform].props, "serial-number", serial_data);
    if (apply_identity) set_prop(g_nodes[platform].props, "IOPlatformUUID", uuid_str);
  }

  if (g_dt_root >= 0) {
    Node& dt = g_nodes[g_dt_root];
    dt.cls = "IOPlatformExpertDevice";
    dt.chain = {"IOPlatformExpertDevice", "IOService", "IORegistryEntry", "OSObject"};
    dt.planes |= 1;  // present in both IOService and IODeviceTree planes, as in XNU
    set_prop(dt.props, "IOPlatformSerialNumber", serial_str);
    set_prop(dt.props, "serial-number", serial_data);
    if (apply_identity) {
      set_prop(dt.props, "IOPlatformUUID", uuid_str);
      set_prop(dt.props, "mlb-serial-number", mlb_data);
    }
    if (platform >= 0) {
      for (const char* k : {"IOPlatformUUID", "model", "compatible"}) {
        if (!dt.props.get(k)) {
          if (const Value* v = g_nodes[platform].props.get(k)) set_prop(dt.props, k, *v);
        }
      }
    }
  }

  if (apply_identity) {
    for (Node& n : g_nodes) {
      if (!(n.planes & 2)) continue;
      if (n.props.get("serial-number")) set_prop(n.props, "serial-number", serial_data);
      if (n.props.get("mlb-serial-number")) set_prop(n.props, "mlb-serial-number", mlb_data);
      if (n.props.get("unique-chip-id") || n.name == "chosen") set_prop(n.props, "unique-chip-id", ecid_data);
      if (n.props.get("mac-address-wifi0")) set_prop(n.props, "mac-address-wifi0", mac_wifi_data);
      if (n.props.get("mac-address-bluetooth0")) set_prop(n.props, "mac-address-bluetooth0", mac_bt_data);
      if (n.props.get("mac-address-ethernet0")) set_prop(n.props, "mac-address-ethernet0", mac_eth_data);
      if (n.props.get("local-mac-address")) {
        const Value* mac = &mac_wifi_data;
        if (n.name.find("bluetooth") != std::string::npos || n.name == "bt") mac = &mac_bt_data;
        else if (n.name.find("ethernet") != std::string::npos) mac = &mac_eth_data;
        set_prop(n.props, "local-mac-address", *mac);
      }
    }
  }
}

void load() {
  if (g_loaded.load(std::memory_order_acquire)) return;
  Hold hold(g_load_lock);
  if (g_loaded.load(std::memory_order_relaxed)) return;
  // Another thread goes by g_loaded alone, so it is set when every node is there.
  struct Done { ~Done() { g_loaded.store(true, std::memory_order_release); } } done;
  char hp[path::kMax];
  path::resolve("/System/Library/Caches/idroid/registry.bin", true, hp);
  int fd = open(hp, O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    logf("ikernel: no IOKit registry at %s", hp);
    g_nodes.emplace_back();
    g_nodes[0].name = "Root";
    g_nodes[0].cls = "IORegistryEntry";
    g_nodes[0].planes = 3;
    return;
  }
  std::vector<uint8_t> buf;
  uint8_t tmp[65536];
  ssize_t r;
  while ((r = read(fd, tmp, sizeof tmp)) > 0) buf.insert(buf.end(), tmp, tmp + r);
  close(fd);
  Value root;
  if (!BinParser(buf.data(), buf.size()).parse(&root)) fatal("IOKit registry: bad file");
  add_node(root, -1);
  // MobileGestalt reads the backing scale from IODeviceTree:/chosen (fwprep/registry.go).
  if (identity::display_scale() != 3) {
    for (auto& n : g_nodes) {
      if (n.name != "chosen") continue;
      for (auto& [key, v] : n.props.dict)
        if (key == "display-scale" && v.t == Value::kData && v.s.size() == 4)
          v.s[0] = static_cast<char>(identity::display_scale());
    }
  }
  sync_display_timing();
  configure_platform();
  size_disk();
  add_virtual_services();
  // The iOS passcode model has no macOS prelogin context for SecurityAgent.
  if (!identity::mac()) add_credential_manager();
  for (size_t i = 0; i < g_nodes.size() && g_battery < 0; ++i)
    if (conforms(g_nodes[i], "IOPMPowerSource")) g_battery = static_cast<int>(i);
  add_devices(kUsageKeyboard, g_keyboards, &Node::keyboard);
  add_devices(2, g_mice, &Node::mouse);
  add_devices(kUsageGamepad, g_gamepads, &Node::gamepad);
  add_network_stack();
  add_smc();
  add_haptics();
  add_package_services();  // last: a class of the system's own is never a package's
  ILOG(kLoad, "IOKit registry: %zu nodes", g_nodes.size());
}

// One of the battery's properties a reading changes: registry.go makes every one.
Value& battery_prop(Value& dict, const char* key) {
  for (auto& kv : dict.dict)
    if (kv.first == key) return kv.second;
  fatal("IOKit registry: the battery has no %s", key);
}

// Overlay one reading on the caller's private copy of the registry template.
void read_battery(Value& props) {
  battery::Report r;
  int64_t full;
  if (!battery::current(&r, &full)) return;
  Value& data = battery_prop(props, "BatteryData");
  auto flag = [&](const char* key, bool b) { battery_prop(props, key).b = b; };
  auto set = [](Value& dict, const char* key, int64_t n) {
    battery_prop(dict, key).num = static_cast<uint64_t>(n);
  };
  auto number = [&](const char* key, int64_t n) { set(props, key, n); };
  const bool external = r.plugged != 0;
  flag("BatteryInstalled", r.present != 0);
  flag("ExternalConnected", external);
  flag("AppleRawExternalConnected", external);
  flag("ExternalChargeCapable", external);
  flag("IsCharging", r.status == battery::kStatusCharging);
  flag("FullyCharged", r.status == battery::kStatusFull);
  flag("AtCriticalLevel", r.percent <= 1);
  number("CurrentCapacity", r.percent);
  // Android tells the charge left, not the battery's capacity: the full charge is what the
  // charge left and the percent make, and that is the design capacity too (the health the
  // host does not tell is whole).
  if (full) {
    number("AppleRawMaxCapacity", full);
    number("NominalChargeCapacity", full);
    number("DesignCapacity", full);
  } else {
    full = static_cast<int64_t>(battery_prop(props, "DesignCapacity").num);
  }
  const int64_t left = r.charge >= 0 ? r.charge : full * r.percent / 100;
  number("AppleRawCurrentCapacity", left);
  number("Voltage", r.voltage);
  number("Amperage", r.current);
  number("InstantAmperage", r.current);
  number("Temperature", static_cast<int64_t>(r.temperature) * 10);  // 0.01 degrees Celsius
  if (r.cycles >= 0) number("CycleCount", r.cycles);
  // The gauge's own readings, which the battery's readers (powerlog's battery table among
  // them) take from BatteryData, not from the keys above.
  for (const char* key : {"DesignCapacity", "NominalChargeCapacity", "FullAvailableCapacity", "AppleRawMaxCapacity"})
    set(data, key, full);
  set(data, "AppleRawCurrentCapacity", left);
  set(data, "StateOfCharge", r.percent);
  set(data, "Voltage", r.voltage);
  if (r.cycles >= 0) set(data, "CycleCount", r.cycles);
}

// NX modifier flags include both the generic modifier and its particular side.
uint32_t keyboard_modifiers(uint32_t flags) {
  constexpr uint32_t masks[] = {0x40001, 0x20002, 0x80020, 0x100008, 0x42000, 0x20004, 0x80040, 0x100010,
                                0x10000, 0x800000};
  uint32_t result = 0;
  for (unsigned i = 0; i < std::size(masks); ++i)
    if (flags & (1u << (8 + i))) result |= masks[i];
  return result;
}

// Match the framework's native profiles by the hardware identity. In particular
// a Sony headset or a generic controller called "Wireless Controller" is not a PS5.
const char* pad_category(const hostlink::DeviceInfo& info) {
  if (info.vendor == 0x054c) {
    switch (info.product) {
      case 0x05c4: case 0x09cc: case 0x0ba0: return "ps4";
      case 0x0ce6: case 0x0df2: return "ps5";
    }
  }
  if (info.vendor == 0x057e && (info.product == 0x2009 || (info.product == 0x200e && (info.flags & kPadPair))))
    return "switch";
  if (info.vendor == 0x045e && (strstr(info.name, "Xbox") || info.product == 0x02e3 ||
      info.product == 0x0b00 || info.product == 0x0b05 || info.product == 0x0b22 || info.product == 0x0b13))
    return "xbox";
  return "mfi";
}

void pad_properties(const hostlink::DeviceInfo& info, const PadSettings& settings, Value& props) {
  auto text = [&](const char* key, const char* value) {
    Value v;
    v.t = Value::kString;
    v.s = value;
    set_prop(props, key, std::move(v));
  };
  const char* category = pad_category(info);
  text("GameControllerCategory", category);
  text("Manufacturer", info.vendor == 0x054c ? "Sony" : info.vendor == 0x045e ? "Microsoft" :
                       info.vendor == 0x057e ? "Nintendo" : "Android");
  if (!strcmp(category, "switch")) {
    // A pair is already one device. Don't ask the guest to fuse it again.
    text("JoyConControllerType", "Pro Controller");
    text("JoyConInputMode", "STANDARD-FULL");
  }
  set_prop(props, "iDroidGamepadFlags", make_num(info.flags, 32));
  if (info.flags & kPadRGB) set_prop(props, "iDroidGamepadColor", make_num(std::max(0, settings.color), 32));
  auto element = [](unsigned page, unsigned usage) {
    Value e;
    set_prop(e, "UsagePage", make_num(page));
    set_prop(e, "Usage", make_num(usage));
    return e;
  };
  if (info.flags & kPadPaddles) {
    for (auto& [key, pointer] : props.dict) if (key == "GameControllerPointer")
      for (auto& [name, list] : pointer.dict) if (name == "Elements")
        for (unsigned u = 13; u <= 16; ++u) list.arr.push_back(element(9, u));
  }
  if (info.flags & (kPadAccel | kPadGyro)) {
    set_prop(props, "iDroidGamepadMotion", make_num(settings.motion, 32));
    auto sensor = [&](const char* key, unsigned first) {
      Value collection, axes;
      axes.t = Value::kArray;
      for (unsigned i = 0; i < 3; ++i) axes.arr.push_back(element(0x20, first + i));
      set_prop(collection, "Elements", std::move(axes));
      set_prop(props, key, std::move(collection));
    };
    if (info.flags & kPadAccel) sensor("Accel", 0x453);
    if (info.flags & kPadGyro) sensor("Gyro", 0x457);
  }
}

void input_properties(const Node& node, Value& props, const uint32_t* generation) {
  hostlink::DeviceInfo info;
  PadSettings settings;
  {
    shm::Hold hold(g_inputs->lock);
    if (generation && *generation != g_inputs->generation(node)) {
      info = {};
    } else {
      info = g_inputs->device(node);
      if (node.gamepad >= 0) settings = g_inputs->settings[node.gamepad];
    }
  }
  for (auto& [key, v] : props.dict) {
    if (key == "KeyboardEnabled") v.b = info.flags & 1;
    else if (key == "VendorID") v.num = info.vendor;
    else if (key == "ProductID") v.num = info.product;
    else if (key == "LocationID") v.num = node.gamepad >= 0 ? 0x200 + node.gamepad :
                                          node.mouse >= 0 ? 0x100 + node.mouse : node.keyboard + 1;
    else if (key == "Product" && *info.name) v.s = info.name;
    else if (key == "Manufacturer" && node.gamepad < 0) v.s = "";
    else if (key == "Transport") v.s = info.flags & 4 ? "Bluetooth" : info.flags & 8 ? "USB" : "Virtual";
  }
  if (*info.uuid) {
    Value serial;
    serial.t = Value::kString;
    serial.s = info.uuid;
    props.dict.emplace_back("PhysicalDeviceUniqueID", serial);
    props.dict.emplace_back("SerialNumber", std::move(serial));
  }
  if (node.gamepad >= 0) {
    pad_properties(info, settings, props);
    unsigned level = (info.flags >> 16) & 255;
    if (level && level <= 101) {
      Value battery;
      battery.t = Value::kNumber;
      battery.num = level - 1;
      props.dict.emplace_back("BatteryLevel", std::move(battery));
    }
    return;
  }
  if (node.mouse >= 0) {
    unsigned count = (info.flags >> 8) & 15;
    if (!count || count > 8) return;  // older panels use the complete template
    bool wheel = info.flags & 0x20, pan = info.flags & 0x40;
    set_prop(props, "HIDPointerButtonCount", make_num(count, 32));
    set_prop(props, "SupportedHIDEventMask", make_num((1 << 17) | (wheel || pan ? 1 << 6 : 0)));
    for (auto& [key, collection] : props.dict) {
      if (key != "RelativePointer" && key != "Scroll") continue;
      for (auto& [name, elements] : collection.dict) {
        if (name != "Elements") continue;
        std::erase_if(elements.arr, [&](const Value& element) {
          const Value* page = element.get("UsagePage"), *usage = element.get("Usage");
          if (!page || !usage) return false;
          if (page->num == 9) return usage->num > count;
          if (page->num == 1 && usage->num == 0x38) return !wheel;
          return page->num == 12 && usage->num == 0x238 && !pan;
        });
      }
    }
    return;
  }
  Value globe;
  globe.t = Value::kBool;
  globe.b = info.flags & 2;
  props.dict.emplace_back("SupportsGlobeKey", std::move(globe));
  Value modifiers;
  modifiers.t = Value::kNumber;
  modifiers.bits = 32;
  modifiers.num = keyboard_modifiers(info.flags);
  props.dict.emplace_back("HIDKeyboardSupportedModifiers", std::move(modifiers));
}

const Value& node_properties(int node, Value& snapshot, const uint32_t* generation = nullptr) {
  const Value& props = g_nodes[node].props;
  if (g_nodes[node].cls == "IOBlockStorageDriver") {
    auto& io = proc::transfers();
    Value stats;
    stats.t = Value::kDict;
    auto counter = [&](const char* key, uint64_t value) {
      Value v;
      v.t = Value::kNumber;
      v.num = value;
      stats.dict.emplace_back(key, std::move(v));
    };
    counter("Operations (Read)", io.reads.load());
    counter("Operations (Write)", io.writes.load());
    counter("Bytes (Read)", io.read_bytes.load());
    counter("Bytes (Write)", io.written_bytes.load());
    snapshot = props;
    snapshot.dict.emplace_back("Statistics", std::move(stats));
    return snapshot;
  }
  if (node != g_battery && !g_nodes[node].hotplug()) return props;
  snapshot = props;
  if (node == g_battery) {
    read_battery(snapshot);
    return snapshot;
  }
  input_properties(g_nodes[node], snapshot, generation);
  return snapshot;
}

bool conforms(const Node& n, const std::string& cls) {
  for (const auto& c : n.chain)
    if (c == cls) return true;
  return n.cls == cls;
}

int plane_bit(const std::string& plane) { return plane == "IODeviceTree" ? 2 : 1; }

int registered_plane_bit(const std::string& plane) {
  if (plane == "IOService") return 1;
  if (plane == "IODeviceTree") return 2;
  return 0;
}

std::vector<int> children_in(int i, int bit) {
  std::vector<int> r;
  for (int c : g_nodes[i].children)
    if ((g_nodes[c].planes & bit) && published(g_nodes[c])) r.push_back(c);
  return r;
}

bool name_matches(const Node& n, const std::string& want) {
  if (n.name == want) return true;
  // name@unit
  size_t at = want.find('@');
  if (at != std::string::npos && n.name == want.substr(0, at)) return true;
  if (const Value* c = n.props.get("compatible")) {
    const std::string& s = c->s;
    for (size_t p = 0; p < s.size();) {
      size_t e = s.find('\0', p);
      if (e == std::string::npos) e = s.size();
      if (s.compare(p, e - p, want) == 0) return true;
      p = e + 1;
    }
  }
  if (const Value* nm = n.props.get("name")) {
    std::string s = nm->s;
    while (!s.empty() && s.back() == 0) s.pop_back();
    if (s == want) return true;
  }
  return false;
}

// "IODeviceTree:/chosen", "IOService:/D27AP/AppleMobileFileIntegrity", "IODeviceTree:chosen"
int from_path(const std::string& path) {
  std::string plane = "IOService", rest = path;
  size_t colon = path.find(':');
  if (colon != std::string::npos) {
    plane = path.substr(0, colon);
    rest = path.substr(colon + 1);
  }
  if (plane == "IOPower") {
    // The power plane hangs services under IOPowerConnection objects, which are not
    // published here: resolve the last component among the services.
    std::string last = rest.substr(rest.rfind('/') + 1);
    for (size_t k = 0; k < g_nodes.size(); ++k)
      if ((g_nodes[k].planes & 1) && (g_nodes[k].name == last || g_nodes[k].cls == last) && published(g_nodes[k]))
        return static_cast<int>(k);
    return -1;
  }
  int bit = plane_bit(plane);
  int cur = bit == 2 ? g_dt_root : 0;
  if (cur < 0) return -1;
  if (bit == 1 && (rest.empty() || rest == "/")) {
    // On macOS, IORegistryEntryFromPath("IOService:/") resolves to IOPlatformExpertDevice
    // (the root platform expert holding IOPlatformSerialNumber and serial-number).
    for (int c : children_in(cur, bit)) {
      for (const auto& cls : g_nodes[c].chain) {
        if (cls == "IOPlatformExpertDevice") return c;
      }
    }
    return cur;
  }
  if (bit == 2 && !rest.empty() && rest[0] != '/') {
    // an alias: /aliases/<name> holds the path
    rest = "/" + rest;
  }
  size_t p = 0;
  while (p < rest.size()) {
    while (p < rest.size() && rest[p] == '/') ++p;
    if (p >= rest.size()) break;
    size_t e = rest.find('/', p);
    std::string comp = rest.substr(p, e == std::string::npos ? std::string::npos : e - p);
    p = e == std::string::npos ? rest.size() : e;
    int found = -1;
    for (int c : children_in(cur, bit))
      if (name_matches(g_nodes[c], comp) || g_nodes[c].cls == comp) { found = c; break; }
    if (found < 0) return -1;
    cur = found;
  }
  return cur;
}

std::string path_of(int i, const std::string& plane) {
  int bit = plane_bit(plane);
  std::vector<std::string> comps;
  int stop = bit == 2 ? g_dt_root : 0;
  for (int c = i; c >= 0 && c != stop; c = g_nodes[c].parent) comps.push_back(g_nodes[c].name);
  std::string r = plane + ":";
  if (comps.empty()) return r + "/";
  for (auto it = comps.rbegin(); it != comps.rend(); ++it) r += "/" + *it;
  return r;
}

bool matches(int i, const Value& m);

bool prop_match(const Value& props, const Value& want) {
  for (const auto& kv : want.dict) {
    const Value* have = props.get(kv.first.c_str());
    if (!have || !equal(*have, kv.second)) return false;
  }
  return true;
}

bool matches(int i, const Value& m) {
  const Node& n = g_nodes[i];
  // A program kept from the GPU finds no accelerator, and Metal gives it no device.
  if (n.cls == "RgfxAccelerator" && gpu::kept_from_here()) return false;
  if (!published(n)) return false;
  if (const Value* v = m.get("IOProviderClass"))
    if (!conforms(n, v->s)) return false;
  if (const Value* v = m.get("IOClass"))
    if (!conforms(n, v->s)) return false;
  if (const Value* v = m.get("IONameMatch")) {
    bool any = false;
    if (v->t == Value::kString) any = name_matches(n, v->s);
    for (const auto& x : v->arr) any = any || name_matches(n, x.s);
    if (!any) return false;
  }
  Value snapshot;
  const Value& props = node_properties(i, snapshot);
  if (const Value* v = m.get("IOPropertyMatch")) {
    if (v->t == Value::kDict && !prop_match(props, *v)) return false;
    if (v->t == Value::kArray) {
      bool any = false;
      for (const auto& x : v->arr) any = any || prop_match(props, x);
      if (!any) return false;
    }
  }
  if (const Value* v = m.get("IOPropertyExistsMatch")) {
    if (v->t == Value::kString && !props.get(v->s.c_str())) return false;
  }
  if (const Value* v = m.get("IOPathMatch"))
    if (from_path(v->s) != i) return false;
  if (const Value* v = m.get("IORegistryEntryID"))
    if (v->num != registry_id(object_data(i))) return false;
  if (const Value* v = m.get("IOParentMatch"))
    if (n.parent < 0 || !matches(n.parent, *v)) return false;
  if (const Value* v = m.get("IOResourceMatch")) {
    int res = -1;
    for (size_t k = 0; k < g_nodes.size(); ++k)
      if (g_nodes[k].cls == "IOResources") res = static_cast<int>(k);
    if (res < 0 || !g_nodes[res].props.get(v->s.c_str())) return false;
    // the resource itself is published on IOResources
  }
  // Any other key is a property the entry must have with the same value (IOBSDNameMatching
  // gives {"BSD Name": ...}, IOServiceMatching plus property keys, ...).
  static const char* const kSpecial[] = {
      "IOProviderClass", "IOClass", "IONameMatch", "IOPropertyMatch", "IOPropertyExistsMatch",
      "IOPathMatch", "IORegistryEntryID", "IOParentMatch", "IOResourceMatch", "IOMatchCategory",
      "IOProbeScore", "IOKitDebug", "IOUserClientClass", "IOMatchedPersonality", "IONameMatched",
      "IOMatchedAtBoot", "IOServiceMatchDeferred"};
  for (const auto& kv : m.dict) {
    bool special = false;
    for (const char* k : kSpecial) special = special || kv.first == k;
    if (special) continue;
    if (kv.first == "IOLocationMatch") return false;
    const char* key = kv.first == "IOBSDName" ? "BSD Name" : kv.first.c_str();
    const Value* have = props.get(key);
    if (!have || !equal(*have, kv.second)) return false;
  }
  return true;
}

// Whether entry i matches m, and the object it then is. A hotplug slot's generation is taken
// before the filter reads its properties and must still be the published one after: a
// controller replaced in between is not handed out under its replacement's generation.
bool match_object(int i, const Value& m, uint64_t& data) {
  data = object_data(i);
  return matches(i, m) && current_input(g_nodes[i], static_cast<uint32_t>(data >> 32));
}

std::vector<uint64_t> match_all(const Value& m) {
  std::vector<uint64_t> r;
  uint64_t data;
  for (size_t i = 0; i < g_nodes.size(); ++i)
    if (match_object(static_cast<int>(i), m, data)) r.push_back(data);
  return r;
}

// ---- per-process objects ----------------------------------------------------------------------

struct Iterator {
  std::vector<uint64_t> items;  // objects as object_data gives them
  size_t pos = 0;
  bool live = false;

  explicit Iterator(std::vector<uint64_t> objects) : items(std::move(objects)) {}
};
ObjectList<Iterator> g_iters;
// backboardd registers for first match, then for general interest on each
// service. Delivery races both iterator creation and IOIteratorNext.
std::mutex g_iter_lock;
struct NotificationHeader {
  uint32_t size, type;
  uint64_t refs[8];
};
struct Matching {
  uint64_t notifier;
  size_t iterator;
  NotificationHeader header;
  Value filter;
};
struct Interest {
  uint64_t notifier;
  int node;
  NotificationHeader header;
};
std::vector<Matching> g_matching;
std::vector<Interest> g_interest;

// The panel thread publishes to its process's IOHID event system. Evaluate
// termination filters before clearing the departing device's properties.
void service_changed(int node, bool attached) {
  std::erase_if(g_matching, [&](Matching& m) {
    Iterator& it = *g_iters.at(m.iterator);
    if (!ipc::io_interest_alive(m.notifier)) {
      it = Iterator({});
      return true;
    }
    if ((m.header.type == 102) == attached || !matches(node, m.filter)) return false;
    // IOIteratorNext returning null arms the next wakeup.
    bool wake = it.items.empty();
    uint64_t data = object_data(node);
    if (std::find(it.items.begin() + it.pos, it.items.end(), data) == it.items.end()) it.items.push_back(data);
    if (wake && !ipc::io_interest_notify(m.notifier, 53, &m.header, sizeof m.header)) {
      it = Iterator({});
      return true;
    }
    return false;
  });
  if (attached) return;
  std::erase_if(g_interest, [&](Interest& c) {
    if (c.node != node) return false;
    struct __attribute__((packed)) {
      NotificationHeader header;
      uint32_t message;
      uint64_t argument;
    } body{c.header, 0xe0000010 /* kIOMessageServiceIsTerminated */, 0};
    ipc::io_interest_notify(c.notifier, 53, &body, sizeof body);
    return true;
  });
}
struct Connection {
  int node;
  uint32_t type;
  uint32_t generation = 0;
  bool home_button = false;
  uint64_t report_queue = 0;
  uint32_t* fast_path = nullptr;  // a FastPath client's mapping: u32 size, then the latest event
  int package_fd = -1;  // to the daemon of a package's service (iokit_package.h); -1: none, or lost
};
ObjectList<Connection> g_conns;

// One request at a time on a connection to a package's daemon, whichever thread asks.
std::mutex g_package_locks[16];
std::mutex& package_lock(uint64_t connection) { return g_package_locks[connection % 16]; }

void close_package(Connection& c) {
  if (c.package_fd >= 0) close(c.package_fd);
  c.package_fd = -1;
}

// The client of IOHIDLib's FastPath (locationd's device motion): reads the latest event
// through a mapping of its own instead of the queue.
constexpr uint32_t kHidFastPathClientType = 2;
constexpr uint64_t kFastPathBytes = 0x10000;

void release_fast_path(Connection& c) {
  if (!c.fast_path) return;
  vm::deallocate(reinterpret_cast<uint64_t>(c.fast_path), kFastPathBytes);
  c.fast_path = nullptr;
}

uint32_t object_port(int node) {
  if (node < 0) return 0;
  return ipc::io_object_port(object_data(node));
}

uint32_t iterator_port(const std::vector<int>& nodes) {
  std::vector<uint64_t> objects;
  objects.reserve(nodes.size());
  for (int node : nodes) objects.push_back(object_data(node));
  return ipc::kobject_port(Kobj::kIoIterator, g_iters.add(std::move(objects)));
}

// ---- request reading ----------------------------------------------------------------------

class Reader {
 public:
  explicit Reader(const Request& rq) : p_(rq.data), end_(rq.data + rq.data_size) {}
  uint32_t u32() { uint32_t v; memcpy(&v, p_, 4); p_ += 4; return v; }
  uint64_t u64() { uint64_t v; memcpy(&v, p_, 8); p_ += 8; return v; }
  std::string cstr() {  // c_string[*:N]: offset, count, bytes (count includes the NUL)
    u32();
    uint32_t n = u32();
    std::string s(reinterpret_cast<const char*>(p_), n);
    p_ += (n + 3) & ~3u;
    while (!s.empty() && s.back() == 0) s.pop_back();
    return s;
  }
  std::string inband() {
    uint32_t n = u32();
    std::string s(reinterpret_cast<const char*>(p_), n);
    p_ += (n + 3) & ~3u;
    return s;
  }
  void scalars(std::span<uint64_t> values) {
    if (!values.empty()) memcpy(values.data(), p_, values.size_bytes());
    p_ += values.size_bytes();
  }

  bool interest(std::string& type, uint64_t (&refs)[8], bool wide) {
    if (end_ - p_ < 8) return false;
    const uint32_t offset = u32();
    const uint32_t size = u32();
    const uint64_t padded = (uint64_t{size} + 3) & ~uint64_t{3};
    if (offset || !size || padded + 4 > static_cast<uint64_t>(end_ - p_) || p_[size - 1] != 0)
      return false;
    type.assign(reinterpret_cast<const char*>(p_), size - 1);
    p_ += padded;
    return references(refs, wide);
  }

  bool references(uint64_t (&refs)[8], bool wide) {
    if (end_ - p_ < 4) return false;
    const uint32_t count = u32();
    const uint32_t width = wide ? sizeof(uint64_t) : sizeof(uint32_t);
    if (count > std::size(refs) || end_ - p_ < count * width) return false;
    for (uint32_t i = 0; i < count; ++i) refs[i] = wide ? u64() : u32();
    return true;
  }

 private:
  const uint8_t* p_;
  const uint8_t* end_;
};

bool parse_matching(const std::string& s, Value* m, bool surface = false) {
  if (!s.empty() && (static_cast<uint8_t>(s[0]) == 0xd3 || static_cast<uint8_t>(s[0]) == 0xd4))
    return BinParser(reinterpret_cast<const uint8_t*>(s.data()), s.size()).parse(m);
  return XmlParser(s, surface).parse(m);
}

std::string describe(const Value& m) {
  std::string x;
  xml(x, m);
  return x.size() > 300 ? x.substr(0, 300) + "..." : x;
}

// Property bytes as io_registry_entry_get_property_bytes returns them.
bool prop_bytes(const Value& v, std::string* out) {
  switch (v.t) {
    case Value::kData: *out = v.s; return true;
    case Value::kString: *out = v.s; out->push_back(0); return true;
    case Value::kNumber: out->assign(reinterpret_cast<const char*>(&v.num), v.bits <= 32 ? 4 : 8); return true;
    // OSBoolean's bytes: "Yes" or "No" with the NUL, as XNU makes them.
    case Value::kBool: out->assign(v.b ? "Yes\0" : "No\0", v.b ? 4 : 3); return true;
    default: return false;
  }
}

// OOL replies keep their bytes alive until the reply is copied (synchronously).
std::vector<uint8_t> g_ool;

void ool_reply(ReplySpec& out, const std::vector<uint8_t>& bytes) {
  g_ool = bytes;
  out.has_ool = true;
  out.ool = g_ool.data();
  out.ool_len = static_cast<uint32_t>(g_ool.size());
}

// IOSharedDataQueue::enqueue, as IODataQueueClient reads the queue: the mapping is an
// IODataQueueMemory (u32 queueSize, u32 head, u32 tail, then the entries: u32 size, data; after
// the queue an IODataQueueAppendix the client ignores), `capacity` its queueSize. The reader is
// only told when the queue goes from empty to not: an empty message to `port`, its receive
// right by name. False where the entry does not fit: it is lost.
bool data_queue_put(uint32_t* queue, uint32_t capacity, uint32_t port, const void* data, uint32_t size) {
  uint32_t head = __atomic_load_n(&queue[1], __ATOMIC_ACQUIRE);
  uint32_t tail = __atomic_load_n(&queue[2], __ATOMIC_ACQUIRE);
  uint8_t* entries = reinterpret_cast<uint8_t*>(queue + 3);
  uint32_t entry = size + 4, new_tail;
  if (tail >= head) {
    if (tail + entry <= capacity) {
      memcpy(entries + tail, &size, 4);
      memcpy(entries + tail + 4, data, size);
      new_tail = tail + entry;
    } else if (head > entry) {  // wraps: the size at the old tail tells the reader so
      memcpy(entries, &size, 4);
      if (capacity - tail >= 4) memcpy(entries + tail, &size, 4);
      memcpy(entries + 4, data, size);
      new_tail = entry;
    } else {
      return false;  // full
    }
  } else if (head - tail > entry) {
    memcpy(entries + tail, &size, 4);
    memcpy(entries + tail + 4, data, size);
    new_tail = tail + entry;
  } else {
    return false;
  }
  __atomic_store_n(&queue[2], new_tail, __ATOMIC_RELEASE);
  if (tail == __atomic_load_n(&queue[1], __ATOMIC_ACQUIRE)) {
    // Data available: an empty message to the notification port.
    uint32_t msg[6] = {20 /*MAKE_SEND*/, 24, port, 0, 0, 0};
    ipc::kernel_send(port, 20, reinterpret_cast<const uint8_t*>(msg), sizeof msg);
  }
  return true;
}

// The display. A swap makes a surface the front buffer: the framebuffer holds it (it
// stays mapped) until another takes its place, and the panel link reads it when it has
// something to send, as a panel scans out the buffer it is given: not once per swap
// (backboardd swaps sixty times a second, mostly the same picture).
struct FrontBuffer {
  std::mutex lock;  // its fields
  uint32_t id = 0;
  hostlink::Picture picture{};
};
FrontBuffer g_front;
// The surface a thread of the link reads: held for the read, so its pages stay.
thread_local uint32_t t_front_read = 0;

// The link's read of the front buffer. It holds the surface, not the front buffer's lock:
// making the pixels current may wait for the GPU, whose work on the surface may wait for a
// swap to be shown, and showing one takes the lock. (So a swap may come meanwhile, and what
// is read is then a later picture of that surface: one that was or will be on the screen.)
bool front_lock(hostlink::Picture* out) {
  uint32_t id;
  {
    std::lock_guard<std::mutex> hold(g_front.lock);
    id = g_front.id;
    iosurface::Props lay;
    void* base = nullptr;
    if (!id || !iosurface::hold(id, &lay, &base)) return false;
    *out = g_front.picture;
  }
  t_front_read = id;
  // (Where the GPU works on the surface in place, its pixels are made current first.)
  iosurface::cpu_reads(id);
  return true;
}
void front_unlock() {
  if (t_front_read) iosurface::unhold(t_front_read);
  t_front_read = 0;
}

// Whether the last swap went to the screen as the GPU's own picture (the host's display link),
// so the panel link has nothing to read of it.
std::atomic<bool> g_front_on_host{false};

uint64_t frames_now_ns() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}
uint64_t frames_now_ms() { return frames_now_ns() / 1000000; }

// ---- the display's frame info ------------------------------------------------------------------
//
// What a phone's framebuffer driver tells the compositor of each swap once its picture is on the
// glass, and what QuartzCore's render server keeps its beat by. The server's display timer runs
// on the device's clock; each report's presentation time sets the timer's phase and trims its
// period (the display's timing reference: a beat, its time, the interval), and the server's
// clients' display links follow the same reference. So the whole of iOS draws in step with the
// panel's refresh. With no report the timer runs free, from mach time 0: at whatever phase to
// the panel that happens to be, drifting across it, and a frame is then now a refresh early and
// now one late.
//
// The interface is IOMobileFramebuffer.framework's (IOMobileFramebufferSupportedFrameInfo,
// IOMobileFramebufferChangeFrameInfo, IOMobileFramebufferFrameInfo, and
// IOMobileFramebufferGetRunLoopSource for notification 3), as this firmware's framework asks
// the driver for it (measured, like the swap's state: the selectors, their arguments and the
// records the framework reads):
//   selector 74 (index) -> (count, queued) and a name: the values the driver can tell, a name of
//                up to 64 bytes for each index under count; queued 1 where its reports come by
//                a data queue
//   selector 73 (3, mask): the values the client wants, a bit an index
//   selector 72 (callback, refcon, type, 0): notification `type` on, or off (no callback)
//   notification port 3 and memory 3: the queue's port and its IODataQueueMemory
// A report is one entry of the queue, 64-bit words: the mask of the values it carries, the
// swap's id, then the values in their bits' order. Its times are mach continuous times, which
// the framework or QuartzCore makes absolute ones; here the two are one (kernel/commpage.cpp).
//
// QuartzCore keeps a record of each swap it gives until a report names that swap or a later
// one, so every swap shown is reported. The time is the screen's own where the GPU's host
// shows the swap and the app that takes its pictures says when each was on the glass
// (kernel/gpu_link.h's kShown, kernel/display_link.h). Any other swap (one the panel link
// carries, or one whose time the app never said) is reported at the last beat of the clock
// the reports before it kept, which leaves the timer where it runs: in step with the screen
// as far as that was told, and from mach time 0, as with no report at all, where it never was.
//
// The screen's time told is when its compositor took the picture, not when the panel lit it.
// Android's SurfaceFlinger takes a frame a fixed lead before the refresh that shows it (some
// 10 ms), so that is the deadline iOS's frames have to meet, as a phone's meet the panel's
// refresh itself; the timer then beats just past one such deadline, and a frame has a whole
// refresh until the next. The lead comes with each frame as it was for that frame, wobbling
// with the compositor's own wake, while the panel's times are exact: the lead taken off them
// is the median of the last frames', kept still until that has moved by a sixteenth of a
// refresh.
constexpr uint32_t kFrameInfoType = 3;
constexpr uint32_t kFrameInfoQueueBytes = 0x4000;
constexpr uint32_t kFrameInfoQueueSize = kFrameInfoQueueBytes - 12 - 28;  // as kHidQueueSize
constexpr const char* kFrameInfoNames[] = {"Presentation_time", "Requested_presentation"};
constexpr uint32_t kFrameInfoCount = sizeof kFrameInfoNames / sizeof kFrameInfoNames[0];
constexpr uint32_t kFramePresentation = 1u << 0, kFrameRequested = 1u << 1;

struct FrameInfo {
  FramePhase phase;
  FramePace pace;
  std::mutex lock;  // all of it
  uint32_t* queue = nullptr;  // mapped in the guest
  uint32_t notify_port = 0;   // the client's receive right, by name
  uint32_t mask = 0;          // the values the client wants
  bool on = false;            // the notification is
  bool carried = false;       // a thread of this process carries the host's reports
  bool untold = false;        // the host has none to carry: the swaps it shows are told of here
  // The presentation time each of the last swaps asked for, to tell it back.
  struct Asked {
    uint32_t swap;
    uint64_t requested;
  } asked[64] = {};
  uint32_t asked_next = 0;
  static constexpr uint32_t kLeads = 15;
  uint64_t leads[kLeads] = {};  // the last frames' leads, a ring
  uint32_t lead_count = 0;
  uint64_t lead_ns = 0;  // the one taken off the panel's times
  uint64_t told = 0;     // the last presentation time told: they do not go back
  uint64_t glass_ns = 0;  // when the last swap told of was on the glass, CLOCK_MONOTONIC: a refresh
};
FrameInfo g_frame_info;

// Whether the display can tell when a swap was on the glass: where the GPU's host shows them.
bool frame_info_told() { return gpu::has_host() && !gpu::kept_from_here(); }

// Whether the host tells nothing of the swaps it shows (carry_frame_info).
bool frame_info_untold() {
  std::lock_guard<std::mutex> hold(g_frame_info.lock);
  return g_frame_info.untold;
}

// A swap was given: what it asked for is told back with its report.
void frame_info_asked(uint32_t swap, uint64_t requested) {
  FrameInfo& f = g_frame_info;
  std::lock_guard<std::mutex> hold(f.lock);
  if (!f.on) return;
  f.asked[f.asked_next++ % (sizeof f.asked / sizeof f.asked[0])] = {swap, requested};
}

// CLOCK_MONOTONIC nanoseconds as the guest's mach time: both run on the host's counter, and
// are read together here, so only the time between `ns` and now is scaled.
uint64_t mach_time_of(uint64_t ns) {
  const uint64_t now_ns = frames_now_ns();
  const uint64_t now = commpage::absolute_time();
  const uint64_t apart = now_ns > ns ? now_ns - ns : ns - now_ns;
  const uint64_t ticks = apart * commpage::kTimebaseDenom / commpage::kTimebaseNumer;
  return now_ns > ns ? (now > ticks ? now - ticks : 0) : now + ticks;
}

// The guest's mach time `mach` as CLOCK_MONOTONIC nanoseconds: mach_time_of's inverse.
uint64_t ns_of_mach_time(uint64_t mach) {
  const uint64_t now_ns = frames_now_ns();
  const uint64_t now = commpage::absolute_time();
  const uint64_t apart = now > mach ? now - mach : mach - now;
  const uint64_t ns = apart * commpage::kTimebaseNumer / commpage::kTimebaseDenom;
  return now > mach ? (now_ns > ns ? now_ns - ns : 0) : now_ns + ns;
}

// When on the glass a swap asks to be that names the presentation time `requested` (a mach
// time), CLOCK_MONOTONIC nanoseconds: the refresh of the screen's that the compositor's beat
// drew it for. The beat runs by the times told (frame_info_tell), each the screen's refresh less
// a lead, so the time asked for is a beat of it, and that lead after it the screen's refresh:
// the nearest one, by the last refresh told and the screen's period, where one was told within
// the last half second (the timer's own beat is a little off the times it was told, by some
// 2 ms at 60 Hz, and a refresh told longer ago says too little of where the screen's are now).
// `*lead_ns`: how long before a refresh the screen's compositor takes its pictures, as
// measured. 0 where nothing tells the swaps' times, or none was told yet.
uint64_t frame_info_asked_glass(uint64_t requested, uint64_t period_ns, uint64_t* lead_ns) {
  FrameInfo& f = g_frame_info;
  std::lock_guard<std::mutex> hold(f.lock);
  if (!f.on || !requested || !period_ns || !f.lead_ns || !f.glass_ns) return 0;
  const uint64_t lead = g_glass_lead_us >= 0 ? static_cast<uint64_t>(g_glass_lead_us) * 1000 : f.phase.lead(f.lead_ns);
  uint64_t asked = ns_of_mach_time(requested) + lead;
  const uint64_t now_ns = frames_now_ns();
  if (now_ns < f.glass_ns + 500000000ull && asked + period_ns / 2 > f.glass_ns) {
    const uint64_t refreshes = (asked + period_ns / 2 - f.glass_ns) / period_ns;
    asked = f.glass_ns + refreshes * period_ns;
  }
  *lead_ns = f.lead_ns;
  return asked;
}

// The report of swap `swap`: on the glass at `glass_ns` (CLOCK_MONOTONIC), which the screen's
// compositor took `lead_ns` before (0: not known); a `glass_ns` of 0 is a swap whose time
// nothing tells.
void frame_info_tell(uint32_t swap, uint64_t glass_ns, uint64_t lead_ns, uint64_t budget = 0,
                     uint64_t delivery = 0) {
  FrameInfo& f = g_frame_info;
  std::lock_guard<std::mutex> hold(f.lock);
  if (!f.on || !f.queue || !f.notify_port || !f.mask) return;
  const uint64_t hz = hostlink::g_refresh_hz > 0 ? static_cast<uint64_t>(hostlink::g_refresh_hz) : 60;
  const uint64_t now = commpage::absolute_time();
  uint64_t when;
  if (glass_ns) {
    f.glass_ns = glass_ns;
    if (lead_ns && lead_ns < 100000000ull) {
      f.leads[f.lead_count++ % FrameInfo::kLeads] = lead_ns;
      uint64_t sorted[FrameInfo::kLeads];
      const uint32_t n = std::min(f.lead_count, FrameInfo::kLeads);
      std::copy(f.leads, f.leads + n, sorted);
      std::nth_element(sorted, sorted + n / 2, sorted + n);
      const uint64_t median = sorted[n / 2];
      const uint64_t moved = median > f.lead_ns ? median - f.lead_ns : f.lead_ns - median;
      if (f.lead_count <= FrameInfo::kLeads || moved > 1000000000ull / hz / 16) f.lead_ns = median;
    }
    if (g_frame_pace) {
      const uint64_t period = 1000000000ull / hz;
      const uint64_t interval = budget >> 32;
      const int32_t slack = static_cast<int32_t>(budget);
      const bool valid = interval && interval + period / 20 >= period && interval <= period + period / 20;
      f.pace.shown(swap, glass_ns, delivery >> 32, static_cast<uint32_t>(delivery), valid, slack);
      if (g_adaptive_phase && g_glass_lead_us < 0)
        f.phase.observe(glass_ns, period, f.lead_ns, slack, valid);
      if (log_on(Log::kFrames))
        logf("frame phase: swap %u slack %d us period %llu us valid %d transit %u us", swap, slack / 1000,
             (unsigned long long)interval / 1000, valid, static_cast<uint32_t>(delivery) / 1000);
    }
    const uint64_t lead = g_glass_lead_us >= 0 ? static_cast<uint64_t>(g_glass_lead_us) * 1000 : f.phase.lead(f.lead_ns);
    when = mach_time_of(glass_ns > lead ? glass_ns - lead : glass_ns);
    // QuartzCore drops a time yet to come.
    if (when > now) when = now;
  } else {
    // The last beat of the clock the reports so far have kept: of the screen's, as far as it
    // was told, and of one from mach time 0 where none was.
    const uint64_t interval = commpage::kFrequency / hz;
    when = f.told + (now > f.told ? now - f.told : 0) / interval * interval;
  }
  if (when < f.told) when = f.told;
  f.told = when;
  uint64_t requested = 0;
  for (const FrameInfo::Asked& a : f.asked)
    if (a.swap == swap) requested = a.requested;
  uint64_t words[2 + kFrameInfoCount] = {0, swap};
  uint32_t n = 2;
  if (f.mask & kFramePresentation) words[0] |= kFramePresentation, words[n++] = when;
  if ((f.mask & kFrameRequested) && requested) words[0] |= kFrameRequested, words[n++] = requested;
  if (log_on(Log::kFrames))
    logf("frame info: swap %u on the glass %lld us ago (lead %llu us, measured %llu), asked for %lld us after",
         swap, (long long)(now - when) * 1000000 / (long long)commpage::kFrequency,
         (unsigned long long)(!glass_ns ? 0 : g_glass_lead_us >= 0 ? g_glass_lead_us : f.phase.lead(f.lead_ns) / 1000),
         (unsigned long long)lead_ns / 1000,
         requested ? ((long long)requested - (long long)when) * 1000000 / (long long)commpage::kFrequency : 0);
  data_queue_put(f.queue, kFrameInfoQueueSize, f.notify_port, words, n * 8);
}

// The swaps the host's screen has shown, each to its report, for as long as the process lives.
void* carry_frame_info(void*) {
  int link = -1;
  unsigned feedback = g_frame_pace ? gpulink::kTransit : 0;
  if (g_frame_pace && g_adaptive_phase && g_glass_lead_us < 0) feedback |= gpulink::kTimeline;
  for (;;) {
    gpu::Shown shown[gpulink::kShownMax];
    const int n = gpu::shown(&link, shown, gpulink::kShownMax, 1000, feedback);
    if (n < 0) {
      if (link >= 0) close(link);
      link = -1;
      // A host with no display of its own shows no swap, ever: they all go the panel link's
      // way, and are reported there. So are the swaps a host from before kShown shows, which
      // it tells nothing of. One that is gone may come back.
      if (n == -2) {
        std::lock_guard<std::mutex> hold(g_frame_info.lock);
        g_frame_info.untold = true;
        return nullptr;
      }
      std::this_thread::sleep_for(std::chrono::seconds(1));
      continue;
    }
    for (int i = 0; i < n; ++i) {
      const auto& s = shown[i];
      frame_info_tell(s.swap, s.glass_ns, s.lead_ns, s.budget, s.delivery);
    }
  }
  return nullptr;
}

// The notification goes on or off. On, a thread of this process starts to carry the host's
// reports, once.
void frame_info_enable(bool on) {
  FrameInfo& f = g_frame_info;
  std::lock_guard<std::mutex> hold(f.lock);
  if (!on) {
    f.phase = {};
    f.pace = {};
  }
  f.on = on;
  if (!on || f.carried || !frame_info_told()) return;
  pthread_t thread;
  if (create_host_thread(&thread, nullptr, carry_frame_info, nullptr) != 0) {
    logf("ikernel: no thread for the display's frame info (errno %d)", errno);
    return;
  }
  pthread_detach(thread);
  f.carried = true;
}

// A swap names, for each layer, a shared event to wait on and one to signal: the GPU's work
// on the layer's surface gives the first its value once the picture is in it, and the
// display gives the second its value once the surface is off the glass, which is what the
// compositor's next frame into that surface waits for (QuartzCore's CA::shared_event_submit
// and IOMobileFramebuffer.framework's kern_SwapSetEventWait and kern_SwapSetEventSignal;
// measured: its third frame waits for the first surface's event to reach the value its
// first swap named). A phone's framebuffer driver does both in the kernel. Here a thread of
// the process that swaps does, in the swaps' order, so SwapEnd returns at once as the
// driver's does; the events are the GPU's (kernel/gpu.h), a port of theirs a kernel object.
struct SwapEvent {
  uint64_t name;  // the event's port's
  uint64_t value;
};
// One of a swap's layers: its surface, the rectangle of it shown and where on the panel, in
// pixels (x, y, width, height; a zero width is the whole surface, or the whole panel).
struct SwapLayer {
  uint32_t surface;
  uint32_t src[4], dst[4];
  // A reference to the surface from SwapEnd until the swap is off the glass, as the display
  // takes one: the compositor may let go of a video's frame once it has given it.
  std::shared_ptr<void> held;
  bool ycbcr = false;        // the surface is YCbCr the scaler reads: a video's frames
  bool presentable = false;  // valid_picture_layout() held when the layer was pinned
};
struct Swap {
  uint32_t id = 0;
  uint32_t surface = 0;
  std::vector<SwapLayer> layers;  // bottom first
  std::vector<SwapEvent> waits, signals;
  uint64_t queued_ns = 0;  // when SwapEnd gave it, CLOCK_MONOTONIC: the host times the frame from it
  uint64_t requested = 0;  // the presentation time it asks for, a mach continuous time (0: none)
  bool blank = false;      // no swap: the panel is turned off, and shows no surface
  bool held = false;       // extra queue reference if no layer holds the eventless swap's surface
};
// How long a swap waits for its picture before it is shown as it is.
constexpr uint32_t kSwapWaitMs = 1000;

bool valid_picture_layout(const iosurface::Props& lay) {
  const uint32_t w = static_cast<uint32_t>(lay.width), h = static_cast<uint32_t>(lay.height);
  const bool rgba16f = lay.pixel_format == 0x52476841 && lay.bytes_per_element == 8;  // RGhA
  const uint64_t bpp = rgba16f ? 8 : 4;
  const uint64_t row_bytes = uint64_t{w} * bpp;
  uint64_t tail_rows = 0;
  return w && h && w <= 8192 && h <= 8192 && (rgba16f || lay.bytes_per_element == 4) &&
         lay.plane_count == 0 && lay.offset == 0 && lay.element_width == 1 && lay.element_height == 1 &&
         lay.bytes_per_row >= row_bytes &&
         !__builtin_mul_overflow(uint64_t{h - 1}, lay.bytes_per_row, &tail_rows) &&
         tail_rows <= lay.alloc_size && row_bytes <= lay.alloc_size - tail_rows;
}

// Hold a new front buffer before sending it to the host, but publish its pixels to
// the panel link only after the GPU wait. Never hold g_front.lock across the wait.
bool prepare_picture(uint32_t swap_id, uint32_t surface_id, hostlink::Picture* picture) {
  iosurface::Props lay;
  void* base = nullptr;
  if (!iosurface::hold(surface_id, &lay, &base)) {
    ILOG(kMissing, "framebuffer: swap %u names surface %u, which does not exist", swap_id, surface_id);
    return false;
  }
  uint32_t w = static_cast<uint32_t>(lay.width), h = static_cast<uint32_t>(lay.height);
  const bool rgba16f = lay.pixel_format == 0x52476841 && lay.bytes_per_element == 8;  // RGhA
  if (!valid_picture_layout(lay)) {
    ILOG(kMissing,
         "framebuffer: swap %u surface %u invalid layout (%ux%u, bpe=%u, stride=%llu, planes=%u, elem=%ux%u, alloc=%llu)",
         swap_id, surface_id, w, h, lay.bytes_per_element,
         static_cast<unsigned long long>(lay.bytes_per_row), lay.plane_count,
         lay.element_width, lay.element_height, static_cast<unsigned long long>(lay.alloc_size));
    iosurface::unhold(surface_id);
    return false;
  }
  *picture = {static_cast<const uint8_t*>(base), w, h, lay.bytes_per_row, rgba16f};
  return true;
}

void wait_failed(uint32_t id, const SwapEvent& e) {
  ILOG(kMissing, "framebuffer: swap %u is shown before its event %llu reached %llu", id,
       (unsigned long long)e.name, (unsigned long long)e.value);
}

// A null swap is the CPU-only path (synchronous or composed). Return true when
// the host copied the picture, with any signals it already posted removed from
// the swap. `not_before_ns`: the time the screen is not to show the picture
// before (0: none; kernel/frame_pace.h).
bool present(uint32_t swap_id, uint32_t surface_id, Swap* swap = nullptr, bool combine = false,
             uint64_t not_before_ns = 0) {
  using Result = gpulink::SwapResult;
  const bool changed = surface_id != g_front.id;
  hostlink::Picture picture{};
  const bool valid = surface_id && (!changed || prepare_picture(swap_id, surface_id, &picture));
  const uint64_t period_ns = hostlink::g_refresh_hz > 0 ? 1000000000ull / hostlink::g_refresh_hz : 0;
  Result result = Result::Separate;
  if (swap && valid && combine && swap->waits.size() == 1 && swap->signals.size() == 1) {
    const auto& w = swap->waits.front();
    const auto& s = swap->signals.front();
    result = gpu::swap_surface(surface_id, swap->queued_ns, period_ns, w.name, w.value, kSwapWaitMs, s.name, s.value,
                               swap_id, not_before_ns);
    if (result == Result::Unconfirmed) {
      // The source may be writable again, even if it has the same id as the
      // previous front. Retire both holds without publishing or scanning it.
      // Keep the release pending until the next swap, as for a held surface.
      uint32_t old;
      {
        std::lock_guard<std::mutex> hold(g_front.lock);
        old = g_front.id;
        g_front.id = 0;
        g_front.picture = {};
      }
      // A panel reader can arrive during either synchronous recovery call.
      // Retire the front first, but pin both surfaces until recovery returns,
      // including failure: uncertainty never grants the panel a new read.
      gpu::event_wait(w.name, w.value, kSwapWaitMs);
      gpu::present_surface(0);
      if (old) iosurface::unhold(old);
      if (changed) iosurface::unhold(surface_id);
      return false;
    }
    if (result == Result::WaitFailed) wait_failed(swap_id, w);
    if (result == Result::Released) {
      swap->signals.clear();
      static bool reported = false;
      if (!reported) {
        ILOG(kFrames, "framebuffer: GPU host combined wait, present and release");
        reported = true;
      }
    }
  }
  if (swap && result == Result::Separate) {
    for (const SwapEvent& e : swap->waits)
      if (!gpu::event_wait(e.name, e.value, kSwapWaitMs)) wait_failed(swap_id, e);
  }
  if (!valid) return false;
  if (changed) {
    uint32_t old;
    {
      std::lock_guard<std::mutex> hold(g_front.lock);
      old = g_front.id;
      g_front.id = surface_id;
      g_front.picture = picture;
    }
    if (old) iosurface::unhold(old);
  }
  hostlink::set_scanout(front_lock, front_unlock);
  bool copied = result == Result::Copied || result == Result::Released;
  bool on_host = copied || result == Result::Held;
  if (swap && (result == Result::Separate || result == Result::WaitFailed))
    on_host = gpu::present_surface(surface_id, &copied, swap->queued_ns, period_ns, swap_id, not_before_ns);
  // A picture the panel link carries (one the CPU made: the host holds no texture of it) is
  // shown only where the host's display lets go of the GPU picture it showed before.
  if (!swap && g_front_on_host.load()) gpu::present_surface(0);
  g_front_on_host.store(on_host);
  if (!on_host) hostlink::changed();
  // The host's screen tells of its swaps itself (carry_frame_info); of any other nothing does,
  // nor of those an older host shows.
  if (!on_host || frame_info_untold()) frame_info_tell(swap_id, 0, 0);
  return copied;
}

// The surface the panel shows for a swap. A phone's display pipe scans out up to four layers,
// each scaled from its rectangle into its place on the panel, YCbCr or RGB: QuartzCore gives
// it a video's frames as a layer of their own ("detached"), with nothing else in the swap
// where nothing covers them. The host shows one RGB picture: a swap with such a layer is put
// together here, as the display pipe blends its layers, in a surface of the framebuffer's
// own (one of a few, so the one the host still shows is not written); any other shows its
// surface, as before.
class Composer {
 public:
  // Whether `swap` is put together here, in a surface of the framebuffer's: one with a
  // YCbCr layer, a video's frames, which the host cannot show (any other shows the swap's own
  // surface).
  static bool composes(const Swap& swap) {
    for (const SwapLayer& l : swap.layers)
      if (l.ycbcr) return true;
    return false;
  }

  // The surface to show for `swap`: its own where it is one, 0 where there is nothing to show.
  uint32_t shown(const Swap& swap) {
    if (!composes(swap)) return swap.surface;
    std::lock_guard<std::mutex> hold(lock_);
    if (pid_ != getpid()) {  // a fork's: its parent's surfaces are its parent's to write
      pid_ = getpid();
      for (Target& t : targets_) t = {};
    }
    Target& t = targets_[next_];
    if (!t.id && !make(&t)) return swap.surface;
    next_ = (next_ + 1) % kTargets;
    iosurface::cpu_writes(t.id);
    bool first = true;
    for (const SwapLayer& l : swap.layers) {
      iosurface::Props lp;
      void* base;
      if (!iosurface::hold(l.surface, &lp, &base)) continue;
      if (!scaler::knows(lp)) {
        ILOG(kMissing, "framebuffer: swap %u layer surface %u of format %#x is not shown", swap.id, l.surface,
             lp.pixel_format);
        iosurface::unhold(l.surface);
        continue;
      }
      scaler::Rect from{float(l.src[0]), float(l.src[1]), float(l.src[2]), float(l.src[3])};
      if (!l.src[2] || !l.src[3]) from = {0, 0, float(lp.width), float(lp.height)};
      from.w = std::min(from.w, float(lp.width) - from.x), from.h = std::min(from.h, float(lp.height) - from.y);
      scaler::Box to{l.dst[0], l.dst[1], l.dst[2], l.dst[3]};
      if (!to.w || !to.h) to = {0, 0, uint32_t(t.p.width), uint32_t(t.p.height)};
      if (from.w > 0 && from.h > 0 && to.x < t.p.width && to.y < t.p.height) {
        to.w = std::min<uint32_t>(to.w, uint32_t(t.p.width) - to.x);
        to.h = std::min<uint32_t>(to.h, uint32_t(t.p.height) - to.y);
        iosurface::cpu_reads(l.surface);
        // The bottom layer lies on black (the target is one of a swap some frames back: what
        // it showed there is gone); those above it over what is below.
        if (first) black_around(t, to);
        scaler::copy(lp, static_cast<const uint8_t*>(base), from, t.p, t.base, to, 0, !first);
        first = false;
      }
      iosurface::unhold(l.surface);
    }
    if (first) black_around(t, {0, 0, 0, 0});  // no layer shown: all of it black
    return t.id;
  }

 private:
  static constexpr int kTargets = 3;
  struct Target {
    uint32_t id = 0;
    iosurface::Props p{};
    uint8_t* base = nullptr;
  };

  // Makes the target black but for `inside` (in it), which the bottom layer covers.
  static void black_around(const Target& t, scaler::Box inside) {
    const uint64_t row = t.p.width * 4;
    for (uint32_t y = 0; y < t.p.height; ++y) {
      uint8_t* r = t.base + t.p.offset + y * t.p.bytes_per_row;
      if (y < inside.y || y >= inside.y + inside.h || !inside.w) {
        memset(r, 0, row);
        continue;
      }
      memset(r, 0, uint64_t(inside.x) * 4);
      memset(r + uint64_t(inside.x + inside.w) * 4, 0, row - uint64_t(inside.x + inside.w) * 4);
    }
  }

  static bool make(Target* t) {
    iosurface::Props p{};
    p.width = kPanelWidth, p.height = kPanelHeight;
    p.pixel_format = 0x42475241;  // 'BGRA'
    p.bytes_per_element = 4, p.element_width = 1, p.element_height = 1;
    std::vector<uint64_t> out;
    std::vector<uint8_t> reply;
    if (iosurface::method(0, {}, std::string(), &p, out, reply) || reply.size() < 0x1c) {
      ILOG(kMissing, "framebuffer: no surface to put a swap's layers together in");
      return false;
    }
    uint32_t id;
    memcpy(&id, reply.data() + 0x18, 4);
    void* base;
    if (!iosurface::hold(id, &t->p, &base)) return false;
    if (!scaler::knows(t->p)) {  // (as made: never)
      iosurface::unhold(id);
      return false;
    }
    t->id = id, t->base = static_cast<uint8_t*>(base);
    return true;
  }

  std::mutex lock_;
  int pid_ = 0;
  int next_ = 0;
  Target targets_[kTargets];
};
Composer g_composer;

std::mutex g_swaps_lock;
std::condition_variable g_swaps_changed;
std::deque<Swap> g_swaps;
int g_swaps_pid = 0;  // the process whose thread shows them

// --log frames: once a second while swaps come, how many were shown, and how long they stood
// behind the swaps before them and then waited for their pictures (mean and longest).
void frames_note(uint64_t taken_ms, uint64_t queued_ms) {
  static uint64_t since = 0, shown = 0, queued = 0, waited = 0, longest = 0, last_queued = 0, last_shown = 0;
  // Each swap of the second as "a+b": the milliseconds from the swap before's SwapEnd to its
  // own, and from its own SwapEnd until it was shown; '<' before one given before the swap
  // before it was shown (the compositor a frame ahead of the display).
  static char each[900];
  static int each_len = 0;
  const uint64_t now = frames_now_ms();
  if (!since) since = now;
  ++shown;
  queued += taken_ms - queued_ms;
  waited += now - taken_ms;
  if (now - taken_ms > longest) longest = now - taken_ms;
  if (each_len < 880)
    each_len += snprintf(each + each_len, sizeof each - each_len, " %s%llu+%llu", queued_ms < last_shown ? "<" : "",
                         (unsigned long long)(last_queued ? queued_ms - last_queued : 0),
                         (unsigned long long)(now - queued_ms));
  last_queued = queued_ms, last_shown = now;
  if (now - since < 1000) return;
  logf("frames: %llu swaps in %llu ms; behind others %llu ms, for the picture %llu ms each (longest %llu);%s",
       (unsigned long long)shown, (unsigned long long)(now - since), (unsigned long long)(queued / shown),
       (unsigned long long)(waited / shown), (unsigned long long)longest, each);
  each_len = 0, each[0] = 0;
  since = now, shown = queued = waited = longest = 0;
}

void* show_swaps(void*) {
  // Only this dedicated display worker gets render priority. SwapEnd itself
  // can run on a guest worker that will later take unrelated work.
  pthread_setname_np(pthread_self(), "display-swap");
  setpriority(PRIO_PROCESS, 0, -8);
  std::vector<SwapEvent> shown;  // the signals of the swap on the glass
  bool settle = false;
  for (;;) {
    Swap swap;
    {
      std::unique_lock<std::mutex> hold(g_swaps_lock);
      while (g_swaps.empty()) {
        if (!settle) {
          g_swaps_changed.wait(hold);
        } else if (g_swaps_changed.wait_for(hold, std::chrono::milliseconds(100)) == std::cv_status::timeout) {
          // The last swap's picture is whole by now, where its event came before its copy.
          // (And one the GPU's host shows itself is read once it stands still, by a client
          // of the panel link that takes those: a tool's screenshot.)
          settle = false;
          hold.unlock();
          hostlink::changed(g_front_on_host.load());
          hold.lock();
        }
      }
      swap = std::move(g_swaps.front());
      g_swaps.pop_front();
    }
    if (swap.blank) {
      // The GPU's host shows the surface no longer, so the compositor may let go of it
      // and any pending release signals from the previous swap can fire immediately.
      if (g_front_on_host.exchange(false)) gpu::present_surface(0);
      for (const SwapEvent& e : shown) gpu::event_signal(e.name, e.value);
      shown.clear();
      continue;
    }
    const bool trace_frames = log_on(Log::kFrames);
    const uint64_t taken_ms = trace_frames ? frames_now_ms() : 0;
    const bool composed = Composer::composes(swap);
    bool copied = false;
    // The refresh the swap asks for, and the time its picture is not to be shown before
    // (kernel/frame_pace.h): of a picture the host's display shows, whose times the screen tells.
    const uint64_t period_ns = hostlink::g_refresh_hz > 0 ? 1000000000ull / hostlink::g_refresh_hz : 0;
    uint64_t asked_ns = 0, lead_ns = 0, not_before_ns = 0;
    if (g_frame_pace && !composed) asked_ns = frame_info_asked_glass(swap.requested, period_ns, &lead_ns);
    // A time far from the swap's own is no refresh its compositor drew it for.
    if (asked_ns + 2 * period_ns < swap.queued_ns || asked_ns > swap.queued_ns + 8 * period_ns + lead_ns) asked_ns = 0;
    uint32_t kept = 0;
    if (asked_ns) {
      std::lock_guard<std::mutex> hold(g_frame_info.lock);
      auto& pace = g_frame_info.pace;
      not_before_ns = pace.not_before(swap.id, asked_ns, swap.queued_ns, lead_ns, period_ns);
      kept = pace.later();
    }
    if (composed) {
      for (const SwapEvent& e : swap.waits)
        if (!gpu::event_wait(e.name, e.value, kSwapWaitMs)) wait_failed(swap.id, e);
      // A swap put together here is a copy as well, made before it is shown: the swap before's
      // surfaces are off the glass as the copy starts. (The compositor's next frame, which the
      // copy's reading of a surface the GPU draws waits for, may wait for them.)
      for (const SwapEvent& e : shown) gpu::event_signal(e.name, e.value);
      shown.clear();
      // A composed picture is the CPU's, in a surface of the composer's own the GPU never drew:
      // the host's display has no texture of it, so it goes by the panel link.
      if (uint32_t composed_surface = g_composer.shown(swap)) present(swap.id, composed_surface);
      copied = true;
    } else {
      // A previous surface still on the glass must be released first.
      copied = present(swap.id, swap.surface, &swap, shown.empty() && g_front_on_host.load(), not_before_ns);
    }
    if (asked_ns && copied) {
      const uint64_t replied_ns = frames_now_ns();
      uint64_t budget_ns;
      {
        std::lock_guard<std::mutex> hold(g_frame_info.lock);
        g_frame_info.pace.returned(swap.id, replied_ns);
        budget_ns = g_frame_info.pace.budget_ns();
      }
      if (trace_frames)
        logf("frame pace: swap %u asks for the refresh %lld us after it was given, its picture kept %u refreshes "
             "later; transit budget %llu us",
             swap.id, (long long)(asked_ns - swap.queued_ns) / 1000, kept,
             (unsigned long long)budget_ns / 1000);
    }
    if (swap.held) iosurface::unhold(swap.surface);
    if (trace_frames) frames_note(taken_ms, swap.queued_ns / 1000000);
    // The surfaces of the swap before are off the glass.
    for (const SwapEvent& e : shown) gpu::event_signal(e.name, e.value);
    shown = std::move(swap.signals);
    // And this swap's own, where the screen shows a copy of it the host's display made: a
    // phone's panel scans the surface out until the next swap, this one does not. The
    // compositor has two surfaces, and draws its next frame into the one the swap before
    // showed; freed only as this swap is shown, that frame could not start on the GPU until
    // this one's picture was whole, and the GPU stood idle between frames. Freed here, the
    // next frame is on the GPU's queue behind this one's.
    if (copied) {
      for (const SwapEvent& e : shown) gpu::event_signal(e.name, e.value);
      shown.clear();
    }
    settle = true;
  }
  return nullptr;
}

bool is_eventless_swap(const Swap& swap) {
  return !swap.blank && swap.waits.empty() && swap.signals.empty();
}

void release_swaps(std::vector<Swap>& swaps) {
  for (Swap& s : swaps) {
    if (s.held) iosurface::unhold(s.surface);
  }
  // Clearing also drops each SwapLayer::held custom deleter (iosurface::unhold).
  swaps.clear();
}

// The panel is turned off: queued eventless swaps are dropped (nothing would see them),
// evented ones still run, then it shows no surface.
void swaps_blank() {
  std::vector<Swap> dropped;
  bool pushed = false;
  {
    std::lock_guard<std::mutex> hold(g_swaps_lock);
    if (g_swaps_pid != getpid()) return;  // no swap of this process went to the GPU's host
    while (!g_swaps.empty() && is_eventless_swap(g_swaps.back())) {
      dropped.push_back(std::move(g_swaps.back()));
      g_swaps.pop_back();
    }
    if (g_swaps.empty() || !g_swaps.back().blank) {
      Swap blank;
      blank.blank = true;
      g_swaps.push_back(std::move(blank));
      pushed = true;
    }
  }
  if (pushed) g_swaps_changed.notify_one();
  release_swaps(dropped);
}

// The event a port of the caller's names in a swap's state: 0 where it is none of the GPU's.
uint64_t swap_event_name(uint32_t port) {
  uint64_t data = 0;
  if (!port || ipc::kobject_of(port, &data) != Kobj::kIoConnect || !(data & gpu::kEventPortTag)) return 0;
  return data & ~gpu::kEventPortTag;
}

void swap_end(Swap swap) {
  frame_info_asked(swap.id, swap.requested);
  std::unique_lock<std::mutex> hold(g_swaps_lock);
  if (g_swaps_pid != getpid()) {
    // No thread of this process shows swaps (yet, or it was a fork's parent's).
    // Even without swap events (e.g. macOS WindowServer), use show_swaps when the
    // GPU host is active and this process is not excluded (--gpu-not) so frames
    // take the zero-copy AHardwareBuffer display link, SwapEnd stays asynchronous,
    // frame_hint gets queued_ns, and swaps_blank() works.
    if (swap.waits.empty() && swap.signals.empty() && (!gpu::present() || gpu::kept_from_here())) {
      hold.unlock();
      if (uint32_t shown = g_composer.shown(swap)) present(swap.id, shown);
      return;
    }
    g_swaps.clear();
    pthread_t thread;
    if (create_host_thread(&thread, nullptr, show_swaps, nullptr) != 0) {
      logf("ikernel: no thread for the display's swaps (errno %d)", errno);
      hold.unlock();
      if (uint32_t shown = g_composer.shown(swap)) present(swap.id, shown);
      return;
    }
    pthread_detach(thread);
    g_swaps_pid = getpid();
  }
  bool presentable_surface = false;
  if (swap.surface && is_eventless_swap(swap)) {
    const auto held_layer = std::find_if(swap.layers.begin(), swap.layers.end(),
                                         [&](const SwapLayer& l) { return l.surface == swap.surface && l.held; });
    if (held_layer != swap.layers.end()) {
      // A layer's reference moves with the swap and outlives presentation. Only pin the
      // surface again for a short state without layers or if its layer hold failed.
      presentable_surface = held_layer->presentable;
    } else {
      iosurface::Props lay;
      void* base = nullptr;
      swap.held = iosurface::hold(swap.surface, &lay, &base);
      presentable_surface = swap.held && valid_picture_layout(lay);
    }
  }
  swap.queued_ns = frames_now_ns();
  // Eventless swaps return immediately from SwapEnd; drop superseded older ones
  // so hidden-display pacing cannot build a backlog or replay stale frames on resume.
  // Only coalesce when the incoming swap is also eventless so an evented swap's
  // waits cannot overtake an earlier swap that was about to release previous signals,
  // and only displace a queued frame with a valid presentable replacement.
  std::vector<Swap> dropped;
  if (is_eventless_swap(swap)) {
    const bool replaces_frame = presentable_surface || Composer::composes(swap);
    while (!g_swaps.empty() && is_eventless_swap(g_swaps.back()) &&
           (replaces_frame || (!g_swaps.back().surface && !Composer::composes(g_swaps.back())))) {
      dropped.push_back(std::move(g_swaps.back()));
      g_swaps.pop_back();
    }
  }
  g_swaps.push_back(std::move(swap));
  hold.unlock();
  g_swaps_changed.notify_all();
  release_swaps(dropped);
}

extern std::mutex g_hid_lock;  // (input, below)
}  // namespace

uint64_t g_cursor_hash = 0;
uint32_t g_cursor_hash_w = 0;
uint32_t g_cursor_hash_h = 0;

void update_cursor_layer(const std::string& inband, uint32_t sid) {
  const uint32_t panel_w = static_cast<uint32_t>(kPanelWidth);
  const uint32_t panel_h = static_cast<uint32_t>(kPanelHeight);
  int32_t dst[4] = {};
  const size_t delta = (inband.size() >= 0x830) ? 0x40 : 0;
  if (inband.size() >= 0x11c + delta + sizeof dst)
    memcpy(dst, inband.data() + 0x11c + delta, sizeof dst);
  if (!sid || dst[2] <= 0 || dst[3] <= 0) {
    hostlink::cursor_pos(0, 0, 0, 0, panel_w, panel_h, false);
    return;
  }
  iosurface::Props lay{};
  void* base = nullptr;
  if (!iosurface::hold(sid, &lay, &base)) return;
  const uint32_t w = static_cast<uint32_t>(lay.width);
  const uint32_t h = static_cast<uint32_t>(lay.height);
  const size_t min_bytes =
      lay.offset + (h ? (static_cast<size_t>(h - 1) * lay.bytes_per_row + static_cast<size_t>(w) * 4) : 0);
  if (base && w > 0 && h > 0 && w <= 1024 && h <= 1024 &&
      lay.bytes_per_row >= static_cast<uint64_t>(w) * 4 && lay.alloc_size >= min_bytes) {
    iosurface::cpu_reads(sid);
    const uint8_t* pixels = static_cast<const uint8_t*>(base) + lay.offset;
    uint64_t hash = 14695981039346656037ULL;
    for (uint32_t y = 0; y < h; ++y) {
      const uint8_t* row = pixels + static_cast<size_t>(y) * lay.bytes_per_row;
      for (uint32_t x = 0; x < w; ++x) {
        uint32_t px;
        memcpy(&px, row + static_cast<size_t>(x) * 4, sizeof px);
        hash ^= px;
        hash *= 1099511628211ULL;
      }
    }
    if (hash != g_cursor_hash || w != g_cursor_hash_w || h != g_cursor_hash_h) {
      std::vector<uint8_t> rgba(static_cast<size_t>(w) * h * 4);
      const bool bgra = lay.pixel_format != 0x52474241u;
      for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* src = pixels + static_cast<size_t>(y) * lay.bytes_per_row;
        uint8_t* out = rgba.data() + static_cast<size_t>(y) * w * 4;
        for (uint32_t x = 0; x < w; ++x) {
          if (bgra) {
            out[x * 4 + 0] = src[x * 4 + 2];
            out[x * 4 + 1] = src[x * 4 + 1];
            out[x * 4 + 2] = src[x * 4 + 0];
            out[x * 4 + 3] = src[x * 4 + 3];
          } else {
            memcpy(out + x * 4, src + x * 4, 4);
          }
        }
      }
      hostlink::cursor_image(w, h, rgba.data());
      g_cursor_hash = hash;
      g_cursor_hash_w = w;
      g_cursor_hash_h = h;
    }
    hostlink::cursor_pos(dst[0], dst[1], static_cast<uint32_t>(dst[2]), static_cast<uint32_t>(dst[3]),
                         panel_w, panel_h, true);
  }
  iosurface::unhold(sid);
}

void reset_after_fork() {
  g_iters.reset_after_fork();
  g_conns.reset_after_fork();
  // A child has none of its parent's connections (its ports are not the child's): what it
  // would send to a package's daemon would mix with the parent's.
  for (std::mutex& m : g_package_locks) new (&m) std::mutex();
  for (uint64_t i = 0; Connection* c = g_conns.at(i); ++i) close_package(*c);
  new (&g_load_lock) Lock();
  if (!g_loaded.load(std::memory_order_relaxed)) {  // another thread of the parent's was at it, perhaps
    new (&g_nodes) std::vector<Node>();
    new (&g_default_serial) std::string();
    g_dt_root = g_battery = -1;
  }
  // The frame info's client is the parent: its queue, its port, its thread.
  new (&g_frame_info) FrameInfo();
  // Held, perhaps, by a thread that is not here; the swaps in it are the parent's to show.
  new (&g_swaps_lock) std::mutex();
  new (&g_iter_lock) std::mutex();
  g_matching.clear();
  g_interest.clear();
  new (&g_swaps_changed) std::condition_variable();
  // (Left, not cleared: the references their layers hold are the parent's to give back.)
  new (&g_swaps) std::deque<Swap>();
  g_swaps_pid = 0;
  g_cursor_hash = 0;
  g_cursor_hash_w = 0;
  g_cursor_hash_h = 0;
  // (Its surfaces are the parent's: the child makes its own, should it show swaps.)
  new (&g_composer) Composer();
  // Held, perhaps, by the parent's panel link and button threads, which are not here.
  new (&g_front.lock) std::mutex();
  new (&g_hid_lock) std::mutex();
}

namespace {

// ---- input: the touch sensor and the buttons -------------------------------------------------
//
// IOHIDEventServices, as IOHIDFamily's event drivers are to user space: the client
// (IOHIDEventServicePlugin in the HID event system, backboardd) opens a user client of
// type 'esuc', maps the service's event queue (an IODataQueue) and gives a port that is
// sent a message when the queue goes from empty to not. Each queue entry is one
// IOHIDEvent with its children as IOHIDEventCreateWithBytes reads it from a queue: per
// event a header (u64 timestamp, u64 sender, u32 options, u32 attribute length, u32
// event count) and its data, a child after its parent (tests/guest/hidparse.c checks the
// layout against the firmware). What happens to the sensor and the buttons comes from
// the host over the panel link.

constexpr uint32_t kHidEventServiceClientType = 0x65737563;  // 'esuc'
constexpr uint32_t kHidQueueBytes = 0x10000;                // the whole mapping
// IODataQueueMemory: u32 queueSize, u32 head, u32 tail, entries (u32 size, data). After
// the queue an IODataQueueAppendix (u32 version, mach_msg_header_t) the client ignores.
constexpr uint32_t kHidQueueSize = kHidQueueBytes - 12 - 28;
constexpr uint32_t kUsagePageConsumer = 0x0C, kUsagePageDigitizer = 0x0D;
constexpr uint32_t kUsagePointer = 0x02, kUsageConsumerControl = 0x01, kUsageTouchScreen = 0x04;
constexpr uint32_t kUsageStylus = 0x20;
// The motion sensors, as the DeviceTree describes them (device-usage-page and device-usage
// of accel, gyro and compass under the AOP): Apple's vendor page. Device motion and which
// way up the phone is held, which the AOP works out itself, as locationd looks them up:
// Apple's motion page, and the sensor page's device orientation.
constexpr uint32_t kUsagePageAppleVendor = 0xFF00, kUsagePageAppleVendorMotion = 0xFF0C, kUsagePageSensor = 0x20;
constexpr uint32_t kUsageAccel = 0x03, kUsageGyro = 0x09, kUsageCompass = 0x0A;
constexpr uint32_t kUsageDeviceMotion = 0x05, kUsageDeviceOrientation = 0x8A;
// The ring/silent switch: a key of the telephony page (Ringer) on a telephony device, down
// when the switch is at ring. backboardd reads its position at start with copyEvent and
// takes a phone that gives none for one at silent.
constexpr uint32_t kUsagePageTelephony = 0x0B, kUsageTelephonyPhone = 0x01, kUsageRinger = 0x2E;

struct HidService {
  int node = -1;
  uint32_t usage_page = 0, usage = 0;  // PrimaryUsagePage, PrimaryUsage: which of the host's events it reports
  uint32_t* queue = nullptr;     // mapped in the guest (this process is its only client)
  uint32_t notify_port = 0;      // the client's receive right, by name
  uint64_t owner = UINT64_MAX;   // connection index, claimed by map or notification registration
  uint64_t input_time = 0;       // the mach time of its latest event: its queue's times do not go back
  uint32_t pointer_buttons = 0;
};
std::mutex g_hid_lock;
std::vector<HidService> g_hid;   // the services with a client
bool g_ringer_on = true;         // the switch's position: at ring until the host says otherwise
struct { bool down, from_edge; int source; float x, y; } g_fingers[5];
struct { bool in_range, touching; int source; float x, y; } g_stylus;
struct {
  bool down[2];
  bool moved, two_finger, tap_drag, dragging, scrolling;
  int source;
  float start_x[2], start_y[2], last_x[2], last_y[2];
  uint32_t pending_finger;
  uint64_t sample_ns;
  bool pending;
  double scroll_x, scroll_y;
  uint64_t down_ns, last_tap_ns;
} g_trackpad{};
constexpr uint32_t kPointerButtonCount = 5;  // IDPT: left, right, middle, back, forward
constexpr uint32_t kPointerButtonMask = (1u << kPointerButtonCount) - 1;
struct PointerButtons { int source; uint32_t mask; };
std::vector<PointerButtons> g_pointer_buttons;  // only connections holding physical buttons

// The service of a node (made on first use), or of a usage page. Lock held.
HidService* hid_service(int node) {
  for (auto& h : g_hid)
    if (h.node == node) return &h;
  HidService h;
  h.node = node;
  if (const Value* v = g_nodes[node].props.get("PrimaryUsagePage")) h.usage_page = static_cast<uint32_t>(v->num);
  if (const Value* v = g_nodes[node].props.get("PrimaryUsage")) h.usage = static_cast<uint32_t>(v->num);
  g_hid.push_back(h);
  return &g_hid.back();
}

HidService* hid_service_for(uint32_t page, uint32_t usage) {
  for (auto& h : g_hid)
    if (h.usage_page == page && h.usage == usage && g_nodes[h.node].keyboard < 0) return &h;
  return nullptr;
}

uint64_t now_ns() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

// The mach time of a moment of the host's monotonic clock, for an input event that says
// when it happened (0, or a time that cannot be one: now). Never before floor, the one
// given last to the same queue, which it becomes: a queue's times do not go back, while
// each sensor's are its own. Lock held.
uint64_t mach_time_of(uint64_t& floor, uint64_t host_ns) {
  uint64_t at = commpage::absolute_time();
  if (host_ns) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now_ns = static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
    constexpr uint64_t rate = commpage::kFrequency;
    // An app that was held up hands on what it has late: a quarter of a second is believed.
    if (host_ns <= now_ns && now_ns - host_ns < 250000000ull) at -= (now_ns - host_ns) * rate / 1000000000ull;
  }
  if (at < floor) at = floor;
  floor = at;
  return at;
}

// --log frames: once a second while a finger moves, how its samples were spaced as they
// arrived and as the times they carry say (the link's 'IDTM'): how many came within a
// millisecond of the one before, and the longest gap. Lock held.
void touches_note(uint64_t arrived, uint64_t stamped) {
  static uint64_t since = 0, moves = 0, last[2], close[2], longest[2];
  constexpr uint64_t rate = commpage::kFrequency;
  const uint64_t at[2] = {arrived, stamped};
  if (moves && arrived - last[0] > rate / 4) moves = 0;  // another touch: its first sample has no gap
  if (!moves) since = arrived, close[0] = close[1] = longest[0] = longest[1] = 0;
  for (int k = 0; k < 2; ++k) {
    const uint64_t gap = moves ? (at[k] - last[k]) * 1000000 / rate : 0;  // microseconds
    if (moves && gap < 1000) ++close[k];
    if (gap > longest[k]) longest[k] = gap;
    last[k] = at[k];
  }
  ++moves;
  if (arrived - since < rate) return;
  logf("touches: %llu moves in %llu ms; as they arrived %llu within 1 ms of the one before, longest gap %.1f ms; "
       "by their times %llu, %.1f ms",
       (unsigned long long)moves, (unsigned long long)((arrived - since) * 1000 / rate), (unsigned long long)close[0],
       longest[0] / 1000.0, (unsigned long long)close[1], longest[1] / 1000.0);
  moves = 0;
}

// The service's queue (data_queue_put). Lock held. Nothing before the client has given its
// port: the reader is only told when the queue goes from empty to not, so an event queued
// before then would leave every later one unread.
void hid_enqueue(HidService& d, const void* data, uint32_t size) {
  if (!d.queue || !d.notify_port) return;
  data_queue_put(d.queue, kHidQueueSize, d.notify_port, data, size);  // full: the event is lost
}

struct HidEventHeader {
  uint64_t timestamp, sender;
  uint32_t options, attribute_length, event_count;
} __attribute__((packed));

struct HidDigitizerEventData {  // IOHIDDigitizerEventData, 160 bytes
  uint32_t size, type, options;
  uint8_t depth, reserved[3];
  double x, y, z;  // 0..1 across the surface
  uint32_t transducer_index, transducer_type, identity, event_mask, child_event_mask, button_mask;
  double tip_pressure, barrel_pressure, twist;
  uint32_t orientation_type, pad;
  double quality, density, irregularity, major_radius, minor_radius, accuracy;
  uint32_t generation, will_update_mask, did_update_mask, pad2;
};
static_assert(sizeof(HidDigitizerEventData) == 160);

struct HidKeyboardEventData {  // IOHIDKeyboardEventData, 32 bytes
  uint32_t size, type, options;
  uint8_t depth, reserved[3];
  uint16_t usage_page, usage;
  uint32_t down, flags, press_count;
};
static_assert(sizeof(HidKeyboardEventData) == 32);

struct HidPointerEventData {  // IOHIDPointerEventData, 48 bytes
  uint32_t size, type, options;
  uint8_t depth, reserved[3];
  double x, y, z;
  uint32_t button_mask, pad;
};
static_assert(sizeof(HidPointerEventData) == 48);

// IOHIDEventCreateButtonEvent serialized by IOHIDEventCreateData on macOS 26B131.
struct HidButtonEventData {
  uint32_t size, type, options;
  uint8_t depth, reserved[3];
  uint32_t mask, pressure;
  uint8_t number, clicks, pad[2];
  uint32_t state;
};
static_assert(sizeof(HidButtonEventData) == 32);

constexpr uint32_t kHidOptAbsolute = 1;

// A touch becomes what a digitizer driver reports: a hand event (the collection) with one
// finger event per contact.
void touch_from_host(HidService& d, uint32_t finger, uint32_t phase, float x, float y, uint64_t time_ns) {
  if (finger >= 5 || phase > 3) return;
  auto& f = g_fingers[finger];
  if ((phase == 0) == f.down) return;  // a second down, or a move or up with no contact
  f.x = x < 0 ? 0 : x > 1 ? 1 : x;
  f.y = y < 0 ? 0 : y > 1 ? 1 : y;
  f.down = phase < 2;
  enum : uint32_t { kRange = 1, kTouch = 2, kPosition = 4, kCancel = 1u << 7, kFromEdgeTip = 1u << 11 };  // kIOHIDDigitizerEvent*
  constexpr uint32_t kOptRange = 1u << 16, kOptTouch = 1u << 17, kOptDisplayIntegrated = 1u << 19;
  constexpr uint32_t kDigitizer = 11, kHand = 3, kFinger = 2;
  uint32_t change = phase == 1 ? kPosition : (kRange | kTouch);
  // A contact that begins at the rim of the sensor is a finger coming in over the edge
  // of the glass; the sensor says so, and edge swipes (Home, Control Center, back) are
  // only recognized for touches that began that way. 2 mm of the panel count as the rim.
  const float kRimX = 2.0f / 25.4f * kPanelPpi / kPanelWidth, kRimY = 2.0f / 25.4f * kPanelPpi / kPanelHeight;
  // The sensor keeps saying so for every report of that contact, to its lift: UIKit's edge pan
  // recognizers read the flag from each sample, and one that needs some travel before it
  // begins (the Home gesture from the bottom edge) fails on moves without it.
  if (phase == 0) f.from_edge = f.x < kRimX || f.x > 1 - kRimX || f.y < kRimY || f.y > 1 - kRimY;
  if (phase == 3) change |= kCancel;
  if (f.from_edge) change |= kFromEdgeTip;
  const bool mac = identity::mac();

  struct Element {
    HidEventHeader h;
    HidDigitizerEventData e;
  } __attribute__((packed));
  Element q[6] = {};
  HidEventHeader head{};
  const bool trace_move = phase == 1 && log_on(Log::kFrames);
  const uint64_t arrived = trace_move ? commpage::absolute_time() : 0;
  head.timestamp = mach_time_of(d.input_time, time_ns);
  if (trace_move) touches_note(arrived, head.timestamp);
  head.sender = g_nodes[d.node].id;
  HidDigitizerEventData hand{};
  hand.size = sizeof hand;
  hand.type = kDigitizer;
  // IOHIDEventOptionIsCollection (IOHIDFamily's IOHIDEventTypes.h, also observed
  // by setting DigitizerCollection in macOS 26B131). Without it, macOS uses the
  // parent as a single contact and ignores the identities of its finger children.
  constexpr uint32_t kOptCollection = 1u << 1;
  hand.transducer_type = kHand;
  hand.event_mask = change & ~kFromEdgeTip;
  unsigned active = 0;
  double sum_x = 0, sum_y = 0;
  uint32_t n = 1;
  for (uint32_t k = 0; k < 5; ++k) {
    auto& g = g_fingers[k];
    bool changed = k == finger;
    if (!g.down && !changed) continue;
    if (g.down) {
      ++active;
      if (mac) {
        sum_x += g.x;
        sum_y += g.y;
      }
    }
    HidDigitizerEventData e{};
    e.size = sizeof e;
    e.type = kDigitizer;
    e.options = kHidOptAbsolute | (g.down ? kOptRange | kOptTouch : 0);
    e.depth = 1;
    e.x = g.x;
    e.y = g.y;
    e.transducer_index = k + 1;
    e.transducer_type = kFinger;
    e.identity = k + 2;
    e.event_mask = changed ? change : 0;
    e.orientation_type = 2;  // quality: the values the firmware gives a finger event
    e.quality = e.density = e.irregularity = 1.0;
    e.major_radius = e.minor_radius = 5.0;
    hand.child_event_mask |= e.event_mask;
    q[n].h = head;
    q[n].h.options = e.options;
    q[n++].e = e;
  }
  head.options = kHidOptAbsolute | (active ? kOptRange | kOptTouch : 0);
  hand.options = head.options | kOptDisplayIntegrated | (mac ? kOptCollection : 0);
  hand.x = mac && active ? sum_x / active : f.x;
  hand.y = mac && active ? sum_y / active : f.y;
  q[0].h = head;
  q[0].e = hand;
  for (uint32_t k = 0; k < n; ++k) q[k].h.event_count = n;
  hid_enqueue(d, q, n * static_cast<uint32_t>(sizeof(Element)));
}

// Apple Pencil stylus digitizer event (transducer_type = 0, orientation_type = 1 Polar).
// Verified against IOHIDEventCreateDigitizerStylusEventWithPolarOrientation in IOKit and
// UITouch in UIKitCore (iOS 27.2.1):
// - tip_pressure (+0x40, 0xb000a): raw force units divided by 120.0 in -[UITouch force]
//   (120.0 -> force 1.0 nominal; 500.0 -> force 4.1667 Apple Pencil max).
// - quality (+0x60, 0xb000f): polar tilt from vertical in radians [0, pi/2]; UIKitCore
//   computes UITouch.altitudeAngle = (pi/2) - quality.
// - density (+0x68, 0xb0010): polar azimuth in radians [0, 2*pi); UIKitCore stores it
//   directly as UITouch._azimuthAngleInWindow.
void stylus_from_host(HidService& d, uint32_t phase, uint32_t flags, float x, float y,
                      float pressure, float altitude, float azimuth, uint64_t time_ns) {
  const float cx = x < 0.f ? 0.f : x > 1.f ? 1.f : x;
  const float cy = y < 0.f ? 0.f : y > 1.f ? 1.f : y;
  const bool in_range = (flags & 1u) != 0 && phase != 2 && phase != 6;
  const bool touch = in_range && ((flags & 2u) != 0) && phase != 0 && phase != 1 && phase != 5;
  const bool eraser = (flags & 4u) != 0;
  const bool barrel = (flags & 8u) != 0;

  enum : uint32_t {
    kRange = 1u,
    kTouch = 2u,
    kPosition = 4u,
    kAttribute = 1u << 6,
    kCancel = 1u << 7,
  };
  constexpr uint32_t kOptRange = 1u << 16, kOptTouch = 1u << 17, kOptInvert = 1u << 18,
                     kOptDisplayIntegrated = 1u << 19;
  constexpr uint32_t kDigitizer = 11, kStylus = 0;

  uint32_t change = 0;
  if (in_range != g_stylus.in_range) change |= kRange;
  if (touch != g_stylus.touching) change |= kTouch;
  if (phase == 1 || phase == 4 || (in_range && (cx != g_stylus.x || cy != g_stylus.y)))
    change |= kPosition | kAttribute;
  if (phase == 6) change |= kCancel;
  if (!change) change = kPosition | kAttribute;

  g_stylus.in_range = in_range;
  g_stylus.touching = touch;
  g_stylus.x = cx;
  g_stylus.y = cy;

  struct Element {
    HidEventHeader h;
    HidDigitizerEventData e;
  } __attribute__((packed));
  Element q[2] = {};

  HidEventHeader head{};
  head.timestamp = mach_time_of(d.input_time, time_ns);
  head.sender = g_nodes[d.node].id;
  head.options = kHidOptAbsolute | (in_range ? kOptRange : 0) | (touch ? kOptTouch : 0);
  head.event_count = 2;

  HidDigitizerEventData parent{};
  parent.size = sizeof parent;
  parent.type = kDigitizer;
  parent.options = head.options | kOptDisplayIntegrated;
  parent.x = cx;
  parent.y = cy;
  parent.transducer_type = kStylus;
  parent.event_mask = change;
  parent.child_event_mask = change;

  HidDigitizerEventData tip{};
  tip.size = sizeof tip;
  tip.type = kDigitizer;
  tip.options = head.options | (eraser ? kOptInvert : 0);
  tip.depth = 1;
  tip.x = cx;
  tip.y = cy;
  tip.transducer_index = 1;
  tip.transducer_type = kStylus;
  tip.identity = 1;
  tip.event_mask = change;
  tip.button_mask = (touch ? 1u : 0u) | (barrel ? 2u : 0u);
  constexpr double kMaxPencilPressure = 500.0;      // 500 / 120 = 4.1667 UITouch.force
  constexpr double kNominalPencilPressure = 120.0;  // 120 / 120 = 1.0 UITouch.force
  constexpr double kHalfPi = 1.5707963267948966;
  constexpr double kTwoPi = 6.2831853071795865;
  tip.tip_pressure =
      touch ? (pressure > 0.f ? (pressure > 1.f ? kMaxPencilPressure
                                                : static_cast<double>(pressure) * kMaxPencilPressure)
                              : kNominalPencilPressure)
            : 0.0;
  tip.barrel_pressure = barrel ? 1.0 : 0.0;
  tip.orientation_type = 1;  // kIOHIDDigitizerOrientationTypePolar
  tip.quality = altitude < 0.f ? 0.0 : altitude > kHalfPi ? kHalfPi : static_cast<double>(altitude);
  tip.density = azimuth < 0.f ? 0.0 : azimuth >= kTwoPi ? 0.0 : static_cast<double>(azimuth);
  tip.irregularity = 1.0;  // +0x70: quality
  tip.major_radius = tip.minor_radius = 0.5;

  q[0].h = head;
  q[0].e = parent;
  q[1].h = head;
  q[1].h.options = tip.options;
  q[1].e = tip;
  hid_enqueue(d, q, sizeof q);
}

// A button is a key of the consumer page (0x30 power: the side button, 0xE9 and 0xEA
// volume), down or up.
void enqueue_key(HidService& d, uint32_t usage_page, uint32_t usage, bool down, uint64_t timestamp = 0) {
  struct {
    HidEventHeader h;
    HidKeyboardEventData e;
  } __attribute__((packed)) q{};
  q.h.timestamp = timestamp ? timestamp : mach_time_of(d.input_time, 0);
  q.h.sender = registry_id(object_data(d.node));
  q.h.options = kHidOptAbsolute;
  q.h.event_count = 1;
  q.e.size = sizeof q.e;
  q.e.type = 3;  // keyboard
  q.e.options = kHidOptAbsolute;
  q.e.usage_page = static_cast<uint16_t>(usage_page);
  q.e.usage = static_cast<uint16_t>(usage);
  q.e.down = down;
  q.e.press_count = 1;
  hid_enqueue(d, &q, sizeof q);
}

// Lift held keys on the old queue before retiring it, even when the panel
// disappears without sending individual releases. g_hid_lock held.
void release_keyboard(unsigned slot) {
  auto& k = g_keyboards[slot];
  HidService& d = *hid_service(k.node);
  for (auto it = k.held.rbegin(); it != k.held.rend(); ++it)
    enqueue_key(d, *it >> 16, *it & 0xffff, false);
  k.held.clear();
  k.leds = 0;
  enqueue_key(d, kUsagePageKeyboard, kUsageKeyboardPower, false);
}

bool valid_key(uint32_t key) {
  uint32_t page = key >> 16, usage = key & 0xffff;
  return (page == kUsagePageKeyboard && usage >= 4 && usage <= 0xe7 && usage != kUsageKeyboardPower) ||
         (page == kUsagePageConsumer && usage && usage <= 0x2ff) || (page == 0xff && usage == 3);
}

void keyboard_key(const hostlink::Input& in) {
  auto& k = g_keyboards[in.slot];
  uint32_t page = in.a >> 16, usage = in.a & 0xffff;
  auto it = std::find(k.held.begin(), k.held.end(), in.a);
  if (in.b) {
    if (it != k.held.end()) return;  // iOS generates repeats from the initial down
    k.held.push_back(in.a);
  } else {
    if (it == k.held.end()) return;
    k.held.erase(it);
  }
  HidService& d = *hid_service(k.node);
  enqueue_key(d, page, usage, in.b, mach_time_of(d.input_time, in.time_ns));
}

// A game controller's state is a game controller event (IOHIDGameControllerEventData, 112
// bytes, type 35) of an extended gamepad, in 16.16 fixed point: buttons 0..1, sticks -1..1.
// Wire order verified against GCExtendedGamepad with independent values for every axis.
struct HidGameControllerEventData {
  uint32_t size, type, options;
  uint8_t depth, reserved[3];
  uint32_t controller_type;  // 1: extended
  int32_t dpad_up, dpad_down, dpad_left, dpad_right;
  int32_t face_x, face_y, face_a, face_b;
  int32_t stick_x, stick_y, stick_z, stick_rz;
  int32_t l1, l2, r1, r2;
  uint32_t stick_buttons;                       // bit 0 left, bit 1 right
  int32_t l4, r4, m1, m2, m3, m4;
};
static_assert(sizeof(HidGameControllerEventData) == 112);

// The buttons of 'IDGP' that a gamepad reports as keys of the consumer page, as
// GameController reads an MFi gamepad's: Menu (AC Exit), Options (AC
// Properties), Home (AC Home), Share (Record).
struct GamepadKey {
  uint32_t bit, usage;
};
constexpr GamepadKey kGamepadKeys[] = {{16, 0x204}, {17, 0x209}, {18, 0x223}, {19, 0xb2}};

struct PadVendorEvent {
  HidEventHeader h;
  uint32_t size, type, options;
  uint8_t depth, reserved[3];
  uint16_t page, usage;
  uint32_t version, length;
} __attribute__((packed));

// GameController's extended event (FF00:43) is a child of the ordinary type 35
// event. Its parser reads the entire vector in preference to the parent, even
// when only a finger moved. Keep every held button and axis in the snapshot.
struct PadReport {
  HidEventHeader h;
  HidGameControllerEventData e;
  PadVendorEvent child;
  uint64_t valid;
  float fields[49];
} __attribute__((packed));

void enqueue_gamepad(HidService& d, const GamepadSlot& pad, uint32_t buttons, const float* axes, uint64_t timestamp) {
  PadReport q{};
  q.h.timestamp = timestamp;
  q.h.sender = registry_id(object_data(d.node));
  q.h.options = kHidOptAbsolute;
  q.h.event_count = 1;
  q.e.size = sizeof q.e;
  q.e.type = 35;
  q.e.options = kHidOptAbsolute;
  q.e.controller_type = 1;
  auto fixed = [](float v, float lo) { return static_cast<int32_t>(lrintf((v < lo ? lo : v > 1 ? 1 : v) * 65536)); };
  auto bit = [&](uint32_t b) { return static_cast<int32_t>(buttons >> b & 1) << 16; };
  q.e.face_a = bit(0);
  q.e.face_b = bit(1);
  q.e.face_x = bit(2);
  q.e.face_y = bit(3);
  q.e.l1 = bit(4);
  q.e.r1 = bit(5);
  q.e.stick_buttons = (buttons >> 8 & 1) | (buttons >> 9 & 1) << 1;
  q.e.dpad_up = bit(12);
  q.e.dpad_down = bit(13);
  q.e.dpad_left = bit(14);
  q.e.dpad_right = bit(15);
  q.e.stick_x = fixed(axes[0], -1);
  q.e.stick_y = fixed(axes[1], -1);
  q.e.stick_z = fixed(axes[2], -1);
  q.e.stick_rz = fixed(axes[3], -1);
  q.e.l2 = fixed(axes[4], 0);
  q.e.r2 = fixed(axes[5], 0);
  q.e.m1 = bit(20);
  q.e.m2 = bit(21);
  q.e.m3 = bit(22);
  q.e.m4 = bit(23);
  const auto& info = g_inputs->gamepads[g_nodes[d.node].gamepad];
  bool surface = info.flags & kPadSurface;
  bool paddles = info.flags & kPadPaddles;
  if (!surface && !paddles) return hid_enqueue(d, &q, offsetof(PadReport, child));
  q.h.event_count = 2;
  q.child.h = q.h;
  q.child.h.event_count = 1;
  q.child.size = sizeof q - offsetof(PadReport, child.size);
  q.child.type = 1;
  q.child.depth = 1;
  q.child.page = kUsagePageAppleVendor;
  q.child.usage = 0x43;
  q.child.length = sizeof q.valid + sizeof q.fields;
  auto field = [&](unsigned i, float v) {
    q.fields[i] = std::clamp(v, 0.f, 1.f);
    q.valid |= 1ull << i;
  };
  auto directions = [&](unsigned i, float x, float y) {
    field(i, y);
    field(i + 1, -y);
    field(i + 2, -x);
    field(i + 3, x);
  };
  for (unsigned i = 0; i < 4; ++i) field(i, buttons >> (12 + i) & 1);
  for (unsigned i = 0; i < 6; ++i) field(4 + i, buttons >> i & 1);
  directions(10, axes[0], axes[1]);
  directions(14, axes[2], axes[3]);
  field(18, axes[4]);
  field(19, axes[5]);
  field(20, buttons >> 8 & 1);
  field(21, buttons >> 9 & 1);
  if (surface) {
    directions(25, pad.touch[0], pad.touch[1]);
    directions(29, pad.touch[2], pad.touch[3]);
    field(33, pad.contacts >> 2 & 1);
  }
  if (paddles) {
    for (unsigned i = 0; i < 4; ++i) {
      field(43 + i, buttons >> (20 + i) & 1);  // M1..M4
      if (info.vendor == 0x045e) field(25 + i, buttons >> (20 + i) & 1);
    }
  }
  hid_enqueue(d, &q, sizeof q);
}

// Share and the other system buttons are consumer keys, not extra stick samples.
// On open, replay held controls relative to neutral, not the last sent state.
void gamepad_report(GamepadSlot& pad, uint32_t buttons, const float* axes, uint64_t time_ns,
                    bool opening = false, bool touch_changed = false) {
  constexpr float neutral[6] = {};
  HidService& d = *hid_service(pad.node);
  uint64_t timestamp = mach_time_of(d.input_time, time_ns);
  uint32_t changed = buttons ^ (opening ? 0 : pad.buttons);
  if ((changed & 0xf0ffff) || touch_changed || (opening && pad.contacts) ||
      memcmp(axes, opening ? neutral : pad.axes, sizeof pad.axes)) {
    enqueue_gamepad(d, pad, buttons, axes, timestamp);
    if (!opening && axes != pad.axes) memcpy(pad.axes, axes, sizeof pad.axes);
  }
  for (const auto& k : kGamepadKeys) {
    if (!(changed >> k.bit & 1)) continue;
    bool down = buttons >> k.bit & 1;
    ILOG(kMissing, "gamepad consumer %#x %s at %llu", k.usage, down ? "down" : "up", (unsigned long long)timestamp);
    enqueue_key(d, kUsagePageConsumer, k.usage, down, timestamp);
  }
  pad.buttons = buttons;
}

// A wheel's turn is a scroll event along y (a watch's Digital Crown: UIKit makes its wheel
// event of one). The event's data is an axis event's: the three axes as 16.16 fixed point,
// as IOHIDEventCreateScrollEvent of this firmware stores them.
struct HidScrollEventData {  // IOHIDScrollEventData, 28 bytes
  uint32_t size, type, options;
  uint8_t depth, reserved[3];
  int32_t x, y, z;
};
static_assert(sizeof(HidScrollEventData) == 28);

void scroll_event(HidService& d, float x, float y, uint64_t timestamp) {
  if (!(fabsf(x) < 32768 && fabsf(y) < 32768)) return;
  struct {
    HidEventHeader h;
    HidScrollEventData e;
  } __attribute__((packed)) q{};
  q.h.timestamp = timestamp;
  q.h.sender = registry_id(object_data(d.node));
  q.h.event_count = 1;
  q.e.size = sizeof q.e;
  q.e.type = 6;  // scroll
  q.e.x = static_cast<int32_t>(roundf(x * 65536.f));
  q.e.y = static_cast<int32_t>(roundf(y * 65536.f));
  hid_enqueue(d, &q, sizeof q);
}

struct HidMotionEventData {  // IOHIDMotionEventData, 40 bytes (tests/guest/hidmotion.c)
  uint32_t size, type, options;
  uint8_t depth, reserved[3];
  int32_t x, y, z;  // 16.16
  uint32_t motion_type, motion_subtype, sequence;
};
static_assert(sizeof(HidMotionEventData) == 40);

// _GCMotionEventHIDAdapter accepts motion only under the controller's FF00:3B
// collection. Unlike CoreMotion, it consumes angular velocity in radians/s.
void pad_sensor(GamepadSlot& pad, const hostlink::Input& in) {
  auto& d = *hid_service(pad.node);
  struct {
    PadVendorEvent parent;
    HidEventHeader h;
    HidMotionEventData e;
  } __attribute__((packed)) q{};
  q.parent.h = {mach_time_of(d.input_time, in.time_ns), registry_id(object_data(d.node)), 0, 0, 2};
  q.parent.size = sizeof(PadVendorEvent) - sizeof(HidEventHeader);
  q.parent.type = 1;
  q.parent.page = kUsagePageAppleVendor;
  q.parent.usage = 0x3b;
  q.h = q.parent.h;
  q.h.event_count = 1;
  q.e.size = sizeof q.e;
  q.e.type = in.a == hostlink::kAccelerometer ? 13 : 20;
  q.e.depth = 1;
  auto fixed = [](float v) { return static_cast<int32_t>(std::clamp(v, -32768.f, 32767.f) * 65536); };
  q.e.x = fixed(in.motion[0]);
  q.e.y = fixed(in.motion[1]);
  q.e.z = fixed(in.motion[2]);
  q.e.sequence = ++pad.sequence;
  hid_enqueue(d, &q, sizeof q);
}

// A sample of a motion sensor: type 13 accelerometer (g), 20 gyro (degrees a second: CoreMotion
// gives its clients radians), 21 compass (µT); x, y, z on the device's axes as iOS has them.
void motion_from_host(HidService& d, uint32_t type, double x, double y, double z, uint64_t time_ns) {
  static uint32_t sequence;
  struct {
    HidEventHeader h;
    HidMotionEventData e;
  } __attribute__((packed)) q{};
  q.h.timestamp = mach_time_of(d.input_time, time_ns);
  q.h.sender = g_nodes[d.node].id;
  q.h.event_count = 1;
  q.e.size = sizeof q.e;
  q.e.type = type;
  auto fixed = [](double v) { return static_cast<int32_t>(v * 65536.0); };
  q.e.x = fixed(x);
  q.e.y = fixed(y);
  q.e.z = fixed(z);
  q.e.sequence = ++sequence;
  hid_enqueue(d, &q, sizeof q);
}

struct HidOrientationEventData {  // IOHIDOrientationEventData, 36 bytes (tests/guest/hidmotion.c)
  uint32_t size, type, options;
  uint8_t depth, reserved[3];
  uint32_t usage, unused[3];  // orientation_type 1: the device orientation, as a usage
  uint32_t orientation_type;
};
static_assert(sizeof(HidOrientationEventData) == 36);

// Which way up the phone is held, as UIDeviceOrientation numbers it (1 portrait .. 6 face
// down): locationd takes usage 100 + it. The AOP's time of the sample comes in a child, a
// vendor-defined event (Apple's page 0xFF15, usage 2, a u64): locationd skips an orientation
// whose time is not after the last one's. Each event of a queue entry has its own header.
void orientation_from_host(HidService& d, uint32_t orientation, uint64_t time_ns) {
  if (orientation < 1 || orientation > 6) return;
  struct {
    HidEventHeader h;
    HidOrientationEventData e;
    HidEventHeader child_h;
    uint32_t size, type, options;
    uint8_t depth, reserved[3];
    uint16_t usage_page, usage;
    uint32_t version, length;
    uint64_t time;
  } __attribute__((packed)) q{};
  q.h.timestamp = mach_time_of(d.input_time, time_ns);
  q.h.sender = g_nodes[d.node].id;
  q.h.event_count = 2;
  q.e.size = sizeof q.e;
  q.e.type = 10;  // kIOHIDEventTypeOrientation
  q.e.usage = 100 + orientation;
  q.e.orientation_type = 1;
  q.child_h = q.h;
  q.child_h.event_count = 1;
  q.size = sizeof q - offsetof(decltype(q), size);
  q.type = 1;  // kIOHIDEventTypeVendorDefined
  q.depth = 1;
  q.usage_page = 0xFF15;
  q.usage = 2;
  q.length = sizeof q.time;
  q.time = q.h.timestamp;
  hid_enqueue(d, &q, sizeof q);
}

// Device motion as the AOP reports it: CoreMotion's report, version 3, in a vendor-defined
// event of the motion page.
struct DeviceMotionReport {
  uint8_t version, status_low, status_high, reserved[9];
  float attitude[4];  // quaternion x, y, z, w
  float rotation_rate[3], user_acceleration[3];
  uint8_t trailer[8];
};
static_assert(sizeof(DeviceMotionReport) == 60);

struct HidDeviceMotionEvent {
  HidEventHeader h;
  uint32_t size, type, options;
  uint8_t depth, reserved[3];
  uint16_t usage_page, usage;
  uint32_t version, length;
  DeviceMotionReport report;
} __attribute__((packed));
static_assert(sizeof(HidDeviceMotionEvent) == 116);

// The latest device motion, for the FastPath clients of every process (shared memory, made
// before the first fork). time_ns: when, on the host's monotonic clock.
struct LatestMotion {
  shm::Lock lock;
  uint64_t time_ns;
  HidDeviceMotionEvent event;
};
LatestMotion* g_latest_motion;

void device_motion_from_host(int node, const float* m, uint64_t time_ns) {
  static uint64_t floor;  // its queue's, and the FastPath clients': one service reports device motion
  HidDeviceMotionEvent e{};
  e.h = {mach_time_of(floor, time_ns), g_nodes[node].id, 1, 0, 1};
  e.size = sizeof e - sizeof e.h;
  e.type = 1;  // kIOHIDEventTypeVendorDefined
  e.options = 1;
  e.usage_page = kUsagePageAppleVendorMotion;
  e.usage = kUsageDeviceMotion;
  e.length = sizeof e.report;
  e.report.version = 3;
  e.report.status_high = 1;  // the attitude is known
  memcpy(e.report.attitude, m, 16);
  memcpy(e.report.rotation_rate, m + 4, 12);
  memcpy(e.report.user_acceleration, m + 7, 12);
  {
    shm::Hold hold(g_latest_motion->lock);
    g_latest_motion->time_ns = time_ns ? time_ns : now_ns();
    g_latest_motion->event = e;
  }
  for (auto& h : g_hid)
    if (h.node == node) hid_enqueue(h, &e, sizeof e);
}

// The host's motion sensors: their services' usages and the events they report.
struct MotionSensor {
  hostlink::Sensor sensor;
  uint32_t page, usage, event_type;
};
constexpr MotionSensor kMotionSensors[] = {
    {hostlink::kAccelerometer, kUsagePageAppleVendor, kUsageAccel, 13},
    {hostlink::kGyro, kUsagePageAppleVendor, kUsageGyro, 20},
    {hostlink::kMagnetometer, kUsagePageAppleVendor, kUsageCompass, 21},
    {hostlink::kDeviceMotion, kUsagePageAppleVendorMotion, kUsageDeviceMotion, 1},
    {hostlink::kOrientation, kUsagePageSensor, kUsageDeviceOrientation, 10}};

const MotionSensor* motion_sensor_of(uint32_t page, uint32_t usage) {
  for (const auto& m : kMotionSensors)
    if (m.page == page && m.usage == usage) return &m;
  return nullptr;
}

// The registry's HID service of a usage pair, or -1.
int hid_node_of(uint32_t page, uint32_t usage) {
  for (size_t n = 0; n < g_nodes.size(); ++n) {
    const Value* p = g_nodes[n].props.get("PrimaryUsagePage");
    const Value* u = g_nodes[n].props.get("PrimaryUsage");
    if (p && u && p->num == page && u->num == usage && conforms(g_nodes[n], "IOHIDEventService"))
      return static_cast<int>(n);
  }
  return -1;
}

const MotionSensor* motion_sensor_of(int node) {
  const Value* page = g_nodes[node].props.get("PrimaryUsagePage");
  const Value* usage = g_nodes[node].props.get("PrimaryUsage");
  if (!page || !usage) return nullptr;
  return motion_sensor_of(static_cast<uint32_t>(page->num), static_cast<uint32_t>(usage->num));
}

// Properties set on a HID or backlight service (io_registry_entry_set_properties or
// io_connect_set_properties: one OOL descriptor, serialized properties). On a motion sensor
// its ReportInterval, in microseconds, is how often its clients want samples, together (the
// most often any of them does), and 0 when none wants any: the host's sensor is turned on
// and off by it.
void service_properties(int node, uint32_t generation, const Request& rq) {
  uint32_t count = 0;
  if (rq.bits & 0x80000000u /*MACH_MSGH_BITS_COMPLEX*/) memcpy(&count, rq.body, 4);
  if (!count || rq.size < 24 + 4 + 16 || rq.body[4 + 11] != 1 /*MACH_MSG_OOL_DESCRIPTOR*/) return;
  uint64_t addr;
  uint32_t size;
  memcpy(&addr, rq.body + 4, 8);
  memcpy(&size, rq.body + 4 + 12, 4);
  Value v;
  if (!vm::range_in_guest(addr, size) || !parse_matching(std::string(reinterpret_cast<const char*>(addr), size), &v))
    return;
  if (int slot = g_nodes[node].gamepad; slot >= 0) {
    std::lock_guard<std::mutex> hold(g_hid_lock);
    if (!current_input(g_nodes[node], generation)) return;
    if (const Value* motor = v.get("iDroidGamepadMotor"); motor && motor->t == Value::kNumber) {
      hostlink::gamepad_motor(slot, motor->num);
      return;
    }
    if (const Value* rgb = v.get("iDroidGamepadColor"); rgb && rgb->t == Value::kNumber) {
      shm::Hold guard(g_inputs->lock);
      if (g_inputs->gamepads[slot].flags & kPadRGB) {
        auto& color = g_inputs->settings[slot].color;
        color = rgb->num & 0xffffff;
        hostlink::gamepad_color(slot, color);
      }
      return;
    }
    if (const Value* motion = v.get("iDroidGamepadMotion"); motion && motion->t == Value::kNumber) {
      shm::Hold guard(g_inputs->lock);
      if (g_inputs->gamepads[slot].flags & (kPadAccel | kPadGyro)) {
        g_inputs->settings[slot].motion = motion->num != 0;
        hostlink::gamepad_motion(slot, motion->num != 0);
      }
      return;
    }
    if (const Value* lights = v.get("JoyConPlayerLights")) {
      // Players 1..4 light the first one, two, three or four LEDs.
      if (const Value* leds = lights->get("LED"); leds && leds->arr.size() == 4) {
        unsigned player = 0;
        for (const auto& led : leds->arr) {
          if (led.s == "OFF") break;
          if (led.s != "ON-SOLID" && led.s != "ON") return;
          ++player;
        }
        hostlink::player_light(slot, 15, player ? 1u << (player - 1) : 0);
      }
      return;
    }
    ILOG(kMissing, "gamepad output: %s", describe(v).c_str());
    // The Xbox profile selects a player by LEDMode 6..9.
    if (const Value* mode = v.get("LEDMode"); mode && mode->t == Value::kNumber)
      hostlink::player_light(slot, 15, mode->num >= 6 && mode->num <= 9 ? 1u << (mode->num - 6) : 0);
    return;
  }
  if (g_nodes[node].cls == "AppleARMBacklight") {
    // CoreBrightness writes a 16.16 slider position independently of physical nits.
    const Value* level = v.get("DisplayBrightnessSliderPosition");
    if (level && level->t == Value::kNumber && !level->is_float() && level->num <= 65536)
      hostlink::brightness(static_cast<uint32_t>(level->num));
    return;
  }
  const Value* interval = v.get("ReportInterval");
  if (!interval || interval->t != Value::kNumber) return;
  const MotionSensor* m = motion_sensor_of(node);
  if (!m) return;
  ILOG(kMissing, "motion sensor %d: every %llu us", m->sensor, (unsigned long long)interval->integer());
  hostlink::sensor_interval(m->sensor, static_cast<uint32_t>(interval->integer()));
}

// IOHIDEventCreateWithBytesInternal reads doubles and a header per child,
// unlike IOHIDEventCreateData's compact external format.
void pointer_event(HidService& d, uint32_t previous, uint32_t buttons, double x, double y, uint64_t timestamp) {
  struct {
    HidEventHeader h;
    HidPointerEventData e;
    struct Button {
      HidEventHeader h;
      uint32_t size, type, options, depth, mask, pressure, clicks, state;
    } children[8];
  } __attribute__((packed)) q{};
  q.h.timestamp = timestamp;
  q.h.sender = registry_id(object_data(d.node));
  q.h.event_count = 1;
  q.e.size = sizeof q.e;
  q.e.type = 17;
  q.e.x = x;
  q.e.y = y;
  q.e.button_mask = buttons;
  // IOHIDEventCreateRelativePointerEvent appends a type 2 child for each changed button.
  for (unsigned i = 0; i < std::size(q.children); ++i) {
    if (!((buttons ^ previous) & (1u << i))) continue;
    uint32_t down = (buttons >> i) & 1;
    // Low byte: one-based button number. Next byte: click count.
    decltype(q)::Button b{q.h, sizeof b - sizeof b.h, 2, kHidOptAbsolute, 1, buttons, down << 16, 0x101 + i, down};
    b.h.options = kHidOptAbsolute;
    b.h.event_count = 1;
    q.children[q.h.event_count - 1] = b;
    ++q.h.event_count;
  }
  hid_enqueue(d, &q, sizeof q.h + sizeof q.e + (q.h.event_count - 1) * sizeof q.children[0]);
}

void mouse_report(ButtonSlot& m, uint32_t buttons, float dx, float dy, float sx, float sy, uint64_t ns) {
  HidService& d = *hid_service(m.node);
  uint64_t timestamp = mach_time_of(d.input_time, ns);
  if (buttons != m.buttons || dx || dy) pointer_event(d, m.buttons, buttons, dx, dy, timestamp);
  m.buttons = buttons;
  // Android HSCROLL follows the HID AC Pan usage (positive right). An
  // IOHIDEventDriver negates AC Pan for Scroll X, but passes Wheel Y through.
  if (sx || sy) scroll_event(d, -sx, sy, timestamp);
}

// A report may generate several queue entries. Admit the whole report or none,
// reserving space for a disconnect even if the reader stops immediately. One
// extra entry covers the unused tail when the circular queue wraps. The reader
// can only increase our free space while g_hid_lock excludes other producers.
bool report_fits(const HidService& d) {
  if (!d.queue || !d.notify_port) return false;
  uint32_t head = __atomic_load_n(d.queue + 1, __ATOMIC_ACQUIRE);
  uint32_t tail = __atomic_load_n(d.queue + 2, __ATOMIC_RELAXED);
  uint32_t free = head > tail ? head - tail : kHidQueueSize - tail + head;
  const Node& n = g_nodes[d.node];
  constexpr size_t key = 4 + sizeof(HidEventHeader) + sizeof(HidKeyboardEventData);
  if (n.keyboard >= 0) {
    // One new down, all ups, power off/on during handoff, and wrap padding.
    return free > (g_keyboards[n.keyboard].held.size() + 5) * key;
  }
  if (n.gamepad >= 0) {
    constexpr size_t pad = 4 + sizeof(PadReport);
    return free > 3 * pad + 2 * std::size(kGamepadKeys) * key;
  }
  // Pointer with eight button children (560 bytes), plus a wheel entry.
  return free > 3 * 560 + 4 + sizeof(HidEventHeader) + sizeof(HidScrollEventData);
}

void deliver_report(const hostlink::Input& in) {
  if (in.kind == hostlink::Input::kKeyboardKey) return keyboard_key(in);
  if (in.kind == hostlink::Input::kGamepad)
    return gamepad_report(g_gamepads[in.slot], in.a, in.motion, in.time_ns);
  if (in.kind == hostlink::Input::kPadTouch) {
    auto& pad = g_gamepads[in.slot];
    pad.contacts = in.a;
    for (int i = 0; i < 4; ++i) pad.touch[i] = (in.a >> (i / 2) & 1) ? in.motion[i] : 0;
    return gamepad_report(pad, pad.buttons, pad.axes, in.time_ns, false, true);
  }
  mouse_report(g_mice[in.slot], in.a, in.motion[0], in.motion[1], in.motion[2], in.motion[3], in.time_ns);
}

// IODataQueue advances head in user space, without a kernel call. Retry only
// while a mapped reader is behind, including a final up with no later input.
bool drain_reports(HidService& d) {
  auto& pending = input_slot(g_nodes[d.node]).pending;
  while (!pending.empty() && report_fits(d)) {
    deliver_report(pending.front());
    pending.pop_front();
  }
  return !pending.empty() && d.queue && d.notify_port;
}

pid_t g_drain_pid;
void* retry_reports(void*) {
  for (unsigned delay = 1000;; delay = std::min(delay * 2, 16000u)) {
    usleep(delay);
    std::lock_guard<std::mutex> hold(g_hid_lock);
    bool blocked = false;
    for (auto& d : g_hid) if (g_nodes[d.node].hotplug()) blocked |= drain_reports(d);
    if (!blocked) {
      g_drain_pid = 0;
      return nullptr;
    }
  }
}

void schedule_drain() {
  if (g_drain_pid == getpid()) return;
  pthread_t thread;
  int err = create_host_thread(&thread, nullptr, retry_reports, nullptr);
  if (err) {
    logf("ikernel: cannot start HID queue recovery (%d)", err);
    return;
  }
  pthread_detach(thread);
  g_drain_pid = getpid();
}

void submit_report(InputSlot& slot, const hostlink::Input& in) {
  if (slot.source != in.source) return;
  HidService& d = *hid_service(slot.node);
  auto& pending = slot.pending;
  if (!pending.empty()) drain_reports(d);
  if (pending.empty() && report_fits(d)) return deliver_report(in);

  // Keep short taps in order during discovery and transient stalls. Beyond the
  // burst budget retain the final state per usage (the valid set is finite),
  // the latest pad snapshot, and net mouse travel rather than a stale position.
  constexpr size_t burst = 256;
  if (pending.size() < burst) pending.push_back(in);
  else if (in.kind == hostlink::Input::kKeyboardKey) {
    // Preserve the ordered prefix and only compact the overflow suffix.
    auto it = std::find_if(pending.begin() + burst, pending.end(), [&](const auto& old) { return old.a == in.a; });
    if (it != pending.end()) pending.erase(it);
    pending.push_back(in);
  } else if (in.kind == hostlink::Input::kGamepad || in.kind == hostlink::Input::kPadTouch) {
    // Touch and buttons are independent absolute snapshots; neither may erase
    // the other's final release when the guest stops draining.
    auto it = std::find_if(pending.begin() + burst, pending.end(), [&](const auto& old) { return old.kind == in.kind; });
    if (it != pending.end()) pending.erase(it);
    pending.push_back(in);
  } else if (pending.back().a != in.a && pending.size() < 2 * burst) {
    pending.push_back(in);  // do not move a drag across a button transition
  } else {
    auto& last = pending.back();
    last.time_ns = in.time_ns;
    last.a = in.a;
    for (int i = 0; i < 4; ++i) last.motion[i] += in.motion[i];
  }
  if (d.queue && d.notify_port) schedule_drain();
}

// Either the mapping or the notification port can arrive first. A reopened
// reader starts at the last delivered state, then receives every pending edge.
void open_input(HidService& d) {
  const Node& n = g_nodes[d.node];
  if (!n.hotplug() || !d.queue || !d.notify_port || !published(n)) return;
  if (n.mouse >= 0) {
    auto& m = g_mice[n.mouse];
    if (m.buttons) pointer_event(d, 0, m.buttons, 0, 0, mach_time_of(d.input_time, 0));
  } else if (n.gamepad >= 0) {
    auto& p = g_gamepads[n.gamepad];
    gamepad_report(p, p.buttons, p.axes, 0, true);
  } else {
    enqueue_key(d, kUsagePageKeyboard, kUsageKeyboardPower, true);
    for (uint32_t key : g_keyboards[n.keyboard].held) enqueue_key(d, key >> 16, key & 0xffff, true);
  }
  if (drain_reports(d)) schedule_drain();
}

// Boot identities are visible before the first panel snapshot. A replacement
// connection can take over a slot; only its owner may subsequently release it.
void hotplug_device(InputSlot& m, int source, const hostlink::DeviceInfo* next, uint32_t generation = 0) {
  bool present = next && (next->flags & 1);
  if (m.node < 0 || (!present && m.source != source && (m.source != -1 || !next))) return;
  std::lock_guard<std::mutex> hold(g_iter_lock);
  const Node& node = g_nodes[m.node];
  auto& info = g_inputs->device(node);
  bool had, same;
  {
    shm::Hold guard(g_inputs->lock);
    had = info.flags & 1;
    same = had && present && info.vendor == next->vendor && info.product == next->product &&
           !strcmp(info.uuid, next->uuid) && !strcmp(info.name, next->name);
  }
  if (!had && !present) return;
  bool owner_changed = m.source != source;
  if (!same || owner_changed) {
    m.pending.clear();
    if (node.keyboard >= 0) {
      if (had && (!same || m.source >= 0)) release_keyboard(node.keyboard);
      hostlink::keyboard_leds(node.keyboard, present ? source : -1, g_keyboards[node.keyboard].leds);
    } else if (node.gamepad >= 0) {
      const float neutral[6] = {};
      auto& pad = g_gamepads[node.gamepad];
      bool touched = pad.contacts != 0;
      pad.contacts = pad.sequence = 0;
      std::fill_n(pad.touch, 4, 0.f);
      if (m.source >= 0) gamepad_report(pad, 0, neutral, 0, false, touched);
      if (had && !same) hostlink::gamepad_owner(node.gamepad, -1);
      if (present) {
        hostlink::gamepad_owner(node.gamepad, source, generation);
        if (same) {
          shm::Hold guard(g_inputs->lock);
          const auto& settings = g_inputs->settings[node.gamepad];
          if (settings.color >= 0) hostlink::gamepad_color(node.gamepad, settings.color);
          if (!settings.motion) hostlink::gamepad_motion(node.gamepad, false);
        }
      }
    } else {
      auto& mouse = g_mice[node.mouse];
      if (mouse.buttons) mouse_report(mouse, 0, 0, 0, 0, 0, 0);
      mouse.buttons = 0;
    }
  }
  if (had && !same) {
    // Keep the departing client's mapping readable until it closes. A new
    // occupant must never inherit an unread release or the old wake port.
    HidService& d = *hid_service(m.node);
    d.queue = nullptr;
    d.notify_port = 0;
    d.owner = UINT64_MAX;
    service_changed(m.node, false);
  }
  {
    shm::Hold guard(g_inputs->lock);
    if (had && !same) {
      ++g_inputs->generation(node);
    }
    if (node.gamepad >= 0 && had && !same) {
      g_inputs->settings[node.gamepad] = {};
    }
    info = present ? *next : hostlink::DeviceInfo{};
  }
  // A new service announces power on open. Only a live ownership handoff
  // reuses an open queue; the boot snapshot needs no second power event.
  if (node.keyboard >= 0 && same && owner_changed && m.source >= 0)
    enqueue_key(*hid_service(m.node), kUsagePageKeyboard, kUsageKeyboardPower, true);
  m.source = present ? source : -1;
  if (present && !same) service_changed(m.node, true);
  if (!same || owner_changed)
    ILOG(kMissing, "%s %d %s (VID %04x PID %04x)",
         node.keyboard >= 0 ? "keyboard" : node.gamepad >= 0 ? "gamepad" : "mouse",
         node.keyboard >= 0 ? node.keyboard : node.gamepad >= 0 ? node.gamepad : node.mouse,
         !present ? "detached" : same ? "synced" : "attached",
         present ? next->vendor : 0, present ? next->product : 0);
}

// Lock held. Motion from another connection must not release buttons held by this one.
bool set_pointer_buttons(int source, uint32_t mask) {
  for (auto it = g_pointer_buttons.begin(); it != g_pointer_buttons.end(); ++it) {
    if (it->source != source) continue;
    if (mask) it->mask = mask;
    else g_pointer_buttons.erase(it);
    return true;
  }
  if (mask) g_pointer_buttons.push_back({source, mask});
  return false;
}

void pointer_from_host(HidService& d, double dx, double dy, uint64_t time_ns, bool absolute = false,
                       uint32_t tap = 0) {
  uint32_t button_mask = tap | (g_trackpad.dragging ? 1u : 0u);
  for (const auto& p : g_pointer_buttons) button_mask |= p.mask;
  struct Child {
    HidEventHeader h;
    HidButtonEventData e;
  } __attribute__((packed));
  struct {
    HidEventHeader h;
    HidPointerEventData e;
    Child children[kPointerButtonCount];
  } __attribute__((packed)) q{};
  q.h.timestamp = mach_time_of(d.input_time, time_ns);
  q.h.sender = g_nodes[d.node].id;
  q.h.options = absolute ? kHidOptAbsolute : 0;
  q.h.event_count = 1;
  q.e.size = sizeof q.e;
  q.e.type = 17;  // kIOHIDEventTypePointer
  q.e.options = absolute ? kHidOptAbsolute : 0;
  q.e.x = absolute ? (dx < 0.0 ? 0.0 : dx > 1.0 ? 1.0 : dx) : dx;
  q.e.y = absolute ? (dy < 0.0 ? 0.0 : dy > 1.0 ? 1.0 : dy) : dy;
  q.e.z = 0.0;
  q.e.button_mask = button_mask;
  const uint32_t changed = d.pointer_buttons ^ button_mask;
  d.pointer_buttons = button_mask;
  // IOHIDEvent::relativePointerEvent reports one button child per transition.
  uint32_t n = 0;
  for (uint32_t bit = 0; bit < kPointerButtonCount && (changed >> bit); ++bit) {
    const uint32_t mask = 1u << bit;
    if (!(changed & mask)) continue;
    HidButtonEventData button{};
    button.size = sizeof button;
    button.type = 2;
    button.options = kHidOptAbsolute;
    button.depth = 1;
    button.mask = button_mask;
    button.number = bit + 1;
    button.clicks = 1;
    button.state = (button_mask & mask) != 0;
    button.pressure = button.state << 16;
    q.children[n++].e = button;
  }
  q.h.event_count += n;
  for (uint32_t i = 0; i < n; ++i) {
    q.children[i].h = q.h;
    q.children[i].h.options = kHidOptAbsolute;
  }
  hid_enqueue(d, &q, sizeof q.h + sizeof q.e + n * sizeof(Child));
}

// User devices and the event system live in different guest processes. Deliver reports
// in order to the process that owns the consumer service's IODataQueue and Mach port.
struct ButtonReport { uint64_t timestamp; bool down; };
struct ButtonReports {
  shm::Lock lock;
  std::atomic<uint32_t> changed;
  std::atomic<uint32_t> orientation;  // latest UIDeviceOrientation (1..6, 0=unset -> 1)
  uint32_t head, count;
  ButtonReport pending[32];
};
ButtonReports* g_buttons;
pid_t g_button_reader;

// Under g_hid_lock. The ringer is a persistent switch, handled separately.
std::map<uint32_t, std::set<int>> g_key_sources;

void panel_key(uint32_t key, bool down) {
  const uint32_t page = key >> 16, usage = key & 0xffff;
  HidService* d = (page == kUsagePageKeyboard)
                      ? hid_service_for(kUsagePageGenericDesktop, kUsageKeyboard)
                      : nullptr;
  if (!d) d = hid_service_for(kUsagePageConsumer, kUsageConsumerControl);
  if (d) enqueue_key(*d, page, usage, down);
}

void input_from_host(const hostlink::Input& in) {
  std::lock_guard<std::mutex> hold(g_hid_lock);
  if (in.kind == hostlink::Input::kKeyboard) return hotplug_device(g_keyboards[in.slot], in.source, in.device);
  if (in.kind == hostlink::Input::kKeyboardKey) {
    if (valid_key(in.a)) submit_report(g_keyboards[in.slot], in);
    return;
  }
  if (in.kind == hostlink::Input::kMouseDevice) return hotplug_device(g_mice[in.slot], in.source, in.device);
  if (in.kind == hostlink::Input::kGamepadDevice) return hotplug_device(g_gamepads[in.slot], in.source, in.device, in.a);
  if (in.kind == hostlink::Input::kGamepad || in.kind == hostlink::Input::kPadTouch ||
      in.kind == hostlink::Input::kPadSensor) {
    auto& pad = g_gamepads[in.slot];
    if (pad.source != in.source) return;
    unsigned flags = g_inputs->gamepads[in.slot].flags;
    if (in.kind == hostlink::Input::kPadTouch && (!(flags & kPadSurface) || in.a > 7)) return;
    int count = in.kind == hostlink::Input::kGamepad ? 6 : in.kind == hostlink::Input::kPadTouch ? 4 : 3;
    for (int i = 0; i < count; ++i) if (!std::isfinite(in.motion[i])) return;
    if (in.kind == hostlink::Input::kPadSensor) {
      unsigned sensor = in.a == hostlink::kAccelerometer ? kPadAccel : in.a == hostlink::kGyro ? kPadGyro : 0;
      // Don't queue stale IMU samples ahead of button edges while a client is stalled.
      if ((flags & sensor) && g_inputs->settings[in.slot].motion && pad.pending.empty() && report_fits(*hid_service(pad.node)))
        pad_sensor(pad, in);
      return;
    }
    return submit_report(pad, in);
  }
  if (in.kind == hostlink::Input::kMouse) {
    for (int i = 0; i < 4; ++i) if (!std::isfinite(in.motion[i])) return;
    return submit_report(g_mice[in.slot], in);
  }
  if (in.kind == hostlink::Input::kDisconnected) {
    for (auto it = g_key_sources.begin(); it != g_key_sources.end();) {
      it->second.erase(in.source);
      if (it->second.empty()) {
        panel_key(it->first, false);
        it = g_key_sources.erase(it);
      } else {
        ++it;
      }
    }
    if ((g_stylus.in_range || g_stylus.touching) && g_stylus.source == in.source) {
      HidService* s = hid_service_for(kUsagePageDigitizer, kUsageStylus);
      if (!s) s = hid_service_for(kUsagePageDigitizer, kUsageTouchScreen);
      if (s) stylus_from_host(*s, 6, 0, g_stylus.x, g_stylus.y, 0.f, 0.f, 0.f, 0);
      else g_stylus = {};
    }
    for (auto& k : g_keyboards) hotplug_device(k, in.source, nullptr);
    for (auto& m : g_mice) hotplug_device(m, in.source, nullptr);
    for (auto& pad : g_gamepads) hotplug_device(pad, in.source, nullptr);
    if (HidService* d = hid_service_for(kUsagePageDigitizer, kUsageTouchScreen)) {
      for (uint32_t i = 0; i < 5; ++i) {
        auto& f = g_fingers[i];
        if (f.down && f.source == in.source) touch_from_host(*d, i, 3, f.x, f.y, 0);
      }
    }
    bool release = false;
    if (g_trackpad.source == in.source) {
      release = g_trackpad.dragging;
      g_trackpad = {};
    }
    if (set_pointer_buttons(in.source, 0) || release) {
      if (HidService* p = hid_service_for(kUsagePageGenericDesktop, kUsagePointer))
        pointer_from_host(*p, 0.0, 0.0, 0);
    }
    return;
  }
  if (in.kind == hostlink::Input::kStylus) {
    HidService* s = hid_service_for(kUsagePageDigitizer, kUsageStylus);
    if (!s) s = hid_service_for(kUsagePageDigitizer, kUsageTouchScreen);
    if (!s || !s->queue || !s->notify_port) return;
    if (in.a == 3) {  // STYLUS_DOWN
      if (g_stylus.touching || (g_stylus.in_range && g_stylus.source != in.source)) {
        stylus_from_host(*s, 6, 0, g_stylus.x, g_stylus.y, 0.f, 0.f, 0.f, in.time_ns);
      }
      g_stylus.source = in.source;
    } else if (in.a == 0) {  // STYLUS_HOVER_ENTER
      if ((g_stylus.in_range || g_stylus.touching) && g_stylus.source != in.source) {
        stylus_from_host(*s, 6, 0, g_stylus.x, g_stylus.y, 0.f, 0.f, 0.f, in.time_ns);
      }
      g_stylus.source = in.source;
    } else if (g_stylus.source != in.source) {
      return;
    }
    stylus_from_host(*s, in.a, in.b, in.x, in.y, in.pressure, in.altitude, in.azimuth, in.time_ns);
    return;
  }
  if (in.kind == hostlink::Input::kTouch || in.kind == hostlink::Input::kTrackpad) {
    HidService* d = in.kind == hostlink::Input::kTouch
                        ? hid_service_for(kUsagePageDigitizer, kUsageTouchScreen) : nullptr;
    if (d) {
      if (!d->queue || !d->notify_port || in.a >= 5) return;
      auto& f = g_fingers[in.a];
      if (in.b == 0) {
        // A new panel may already be taking input while the old connection is closing.
        if (f.down) touch_from_host(*d, in.a, 3, f.x, f.y, in.time_ns);
        f.source = in.source;
      } else if (f.source != in.source) return;
      touch_from_host(*d, in.a, in.b, in.x, in.y, in.time_ns);
    } else {
      if (in.kind == hostlink::Input::kTouch) {
        // The registry, not client open order, decides whether direct touches can fall back.
        // Otherwise a down can reach the trackpad and its up be lost to the touchscreen.
        static const int touchscreen = hid_node_of(kUsagePageDigitizer, kUsageTouchScreen);
        if (touchscreen >= 0) return;
      }
      HidService* p = hid_service_for(kUsagePageGenericDesktop, kUsagePointer);
      // Relative trackpad: tap-to-click, drag, two-finger right-click and scroll.
      if (!p || in.a > 1) return;
      const uint32_t fi = in.a;
      const float cx = in.x < 0 ? 0 : in.x > 1 ? 1 : in.x;
      const float cy = in.y < 0 ? 0 : in.y > 1 ? 1 : in.y;
      auto rotate_delta = [](double raw_dx, double raw_dy, double* out_dx, double* out_dy) {
        if (g_touch_rotate == 90) { *out_dx = -raw_dy; *out_dy = raw_dx; }
        else if (g_touch_rotate == 180) { *out_dx = -raw_dx; *out_dy = -raw_dy; }
        else if (g_touch_rotate == 270) { *out_dx = raw_dy; *out_dy = -raw_dx; }
        else { *out_dx = raw_dx; *out_dy = raw_dy; }
      };
      const uint64_t when = in.time_ns ? in.time_ns : now_ns();
      auto finish_sample = [&] {
        g_trackpad.pending = false;
        const double sx = g_trackpad.scroll_x, sy = g_trackpad.scroll_y;
        const double slop = g_trackpad.scrolling ? 0.5 : 4.0;
        if (sx * sx + sy * sy <= slop * slop) return;
        g_trackpad.moved = g_trackpad.scrolling = true;
        // One Mac wheel unit moves a WebKit document by 40 points.
        constexpr double kWheelPerPixel = -1.0 / 40.0;
        scroll_event(*p, static_cast<float>(sx * kWheelPerPixel), static_cast<float>(sy * kWheelPerPixel),
                     mach_time_of(p->input_time, g_trackpad.sample_ns));
        g_trackpad.scroll_x = g_trackpad.scroll_y = 0.0;
      };
      if (in.b == 0) {  // finger down
        if (!g_trackpad.down[0] && !g_trackpad.down[1]) {
          // The first contact of a scroll can look like the second tap of
          // a drag. Wait for motion before pressing the primary button.
          g_trackpad.tap_drag = fi == 0 && g_trackpad.source == in.source && g_trackpad.last_tap_ns &&
                                when > g_trackpad.last_tap_ns && when - g_trackpad.last_tap_ns < 300'000'000ULL;
          g_trackpad.down_ns = when;
          g_trackpad.source = in.source;
          g_trackpad.moved = false;
          g_trackpad.two_finger = false;
          g_trackpad.dragging = false;
          g_trackpad.pending = false;
        } else if (g_trackpad.source != in.source) {
          return;
        } else {
          if (g_trackpad.dragging) {
            g_trackpad.dragging = false;
            pointer_from_host(*p, 0.0, 0.0, in.time_ns);
          }
          g_trackpad.two_finger = true;
          g_trackpad.scrolling = false;
          g_trackpad.scroll_x = g_trackpad.scroll_y = 0.0;
        }
        g_trackpad.start_x[fi] = cx;
        g_trackpad.start_y[fi] = cy;
        g_trackpad.down[fi] = true;
        g_trackpad.last_x[fi] = cx;
        g_trackpad.last_y[fi] = cy;
      } else if (!g_trackpad.down[fi] || g_trackpad.source != in.source) {
        return;
      } else if (in.b == 1) {  // finger move
        const double raw_dx = static_cast<double>(cx - g_trackpad.last_x[fi]) * kPanelWidth;
        const double raw_dy = static_cast<double>(cy - g_trackpad.last_y[fi]) * kPanelHeight;
        g_trackpad.last_x[fi] = cx;
        g_trackpad.last_y[fi] = cy;
        double dx = 0.0, dy = 0.0;
        rotate_delta(raw_dx, raw_dy, &dx, &dy);
        if (g_trackpad.two_finger) {
          if (!g_trackpad.down[1 - fi]) return;
          // Opposing fingers can move far without moving their midpoint.
          // Suppress tap-to-click independently of the scroll threshold.
          const double tx = (cx - g_trackpad.start_x[fi]) * kPanelWidth;
          const double ty = (cy - g_trackpad.start_y[fi]) * kPanelHeight;
          if (tx * tx + ty * ty > 8 * 8) g_trackpad.moved = true;

          // PanelView gives both contacts in a sample the same timestamp.
          // Decide on the combined movement, also accepting a client that
          // sends only the changed contact (flush at next sample or lift).
          if (g_trackpad.pending && (g_trackpad.sample_ns != in.time_ns || g_trackpad.pending_finger == fi))
            finish_sample();
          g_trackpad.scroll_x += dx * 0.5;
          g_trackpad.scroll_y += dy * 0.5;
          if (g_trackpad.pending) {
            finish_sample();
          } else {
            g_trackpad.pending = true;
            g_trackpad.pending_finger = fi;
            g_trackpad.sample_ns = in.time_ns;
            // Without IDTM each contact is a separate arrival.
            if (!in.time_ns) finish_sample();
          }
          return;
        }
        if (fi == 0 && !g_trackpad.moved) {
          const double tx = static_cast<double>(cx - g_trackpad.start_x[fi]) * kPanelWidth;
          const double ty = static_cast<double>(cy - g_trackpad.start_y[fi]) * kPanelHeight;
          if (tx * tx + ty * ty <= 64.0) {
            if (g_trackpad.tap_drag) return;
          } else {
            // Start a tap-and-drag at the click, including the withheld motion.
            if (g_trackpad.tap_drag) rotate_delta(tx, ty, &dx, &dy);
            // A title bar can consume tap-and-drag as a double click. Start a
            // single press only when a stationary hold turns into motion.
            if (g_trackpad.tap_drag ||
                (when >= g_trackpad.down_ns && when - g_trackpad.down_ns >= 350'000'000ULL)) {
              g_trackpad.dragging = true;
              pointer_from_host(*p, 0.0, 0.0, in.time_ns);
            }
            g_trackpad.moved = true;
          }
        }
        if (fi == 0 && (dx != 0.0 || dy != 0.0)) {
          pointer_from_host(*p, dx * 0.85, dy * 0.85, in.time_ns);
        }
      } else {  // finger up / cancel
        if (g_trackpad.pending && in.b == 2) finish_sample();
        g_trackpad.pending = false;
        if (in.b == 3) g_trackpad.moved = true;  // a later up cannot complete a cancelled tap
        g_trackpad.down[fi] = false;
        if (!g_trackpad.down[0] && !g_trackpad.down[1]) {
          const bool tap = (in.b == 2 && !g_trackpad.moved);
          if (g_trackpad.dragging) {
            g_trackpad.dragging = false;
            pointer_from_host(*p, 0.0, 0.0, in.time_ns);
            g_trackpad.last_tap_ns = 0;
          } else if (tap) {
            const uint32_t btn = g_trackpad.two_finger ? 2 : 1;
            pointer_from_host(*p, 0.0, 0.0, in.time_ns, false, btn);
            pointer_from_host(*p, 0.0, 0.0, in.time_ns);
            g_trackpad.last_tap_ns = g_trackpad.two_finger ? 0 : when;
          } else {
            g_trackpad.last_tap_ns = 0;
          }
          g_trackpad.two_finger = false;
        }
      }
    }
  } else if (in.kind == hostlink::Input::kKey && in.a == (kUsagePageTelephony << 16 | kUsageRinger)) {
    // Only emit a HID transition when the switch actually moves: PanelLink sends the
    // current ringer position on every reconnect (such as reopening the app), and
    // re-enqueuing an unchanged position injects a spurious ringer event into iOS (#1103).
    const bool ring = in.b != 0;
    if (ring != g_ringer_on) {
      g_ringer_on = ring;
      if (HidService* d = hid_service_for(kUsagePageTelephony, kUsageTelephonyPhone))
        enqueue_key(*d, kUsagePageTelephony, kUsageRinger, g_ringer_on);
    }
  } else if (in.kind == hostlink::Input::kKey) {
    const uint32_t page = in.a >> 16, usage = in.a & 0xffff;
    // Track the keyboard and consumer ranges sent by panel clients. Keep repeated
    // downs, but don't release a key still held on another connection.
    if ((page == kUsagePageKeyboard && usage <= 0xff) ||
        (page == kUsagePageConsumer && usage <= 0x3ff)) {
      if (in.b) {
        g_key_sources[in.a].insert(in.source);
      } else if (auto it = g_key_sources.find(in.a); it != g_key_sources.end()) {
        it->second.erase(in.source);
        if (!it->second.empty()) return;
        g_key_sources.erase(it);
      }
    }
    panel_key(in.a, in.b != 0);
  } else if (in.kind == hostlink::Input::kPointer) {
    if (HidService* p = hid_service_for(kUsagePageGenericDesktop, kUsagePointer)) {
      set_pointer_buttons(in.source, in.a & kPointerButtonMask);
      pointer_from_host(*p, in.x, in.y, in.time_ns, (in.b & 1) != 0);
    }
  } else if (in.kind == hostlink::Input::kWheel) {
    HidService* d = hid_service_for(kUsagePageGenericDesktop, kUsagePointer);
    if (!d) d = hid_service_for(kUsagePageConsumer, kUsageConsumerControl);
    if (d && fabsf(in.x) < 4096 && fabsf(in.y) < 4096)
      scroll_event(*d, in.x, in.y, mach_time_of(d->input_time, 0));
  } else if (in.kind == hostlink::Input::kSensor) {
    for (const auto& m : kMotionSensors) {
      if (m.sensor != static_cast<int>(in.a)) continue;
      if (m.sensor == hostlink::kOrientation) {
        uint32_t orient = static_cast<uint32_t>(in.x);
        const bool synthetic = in.y != 0.f;
        const bool seed_only = in.z != 0.f;
        if (!synthetic && orient >= 1 && orient <= 6 && g_buttons)
          g_buttons->orientation.store(orient, std::memory_order_release);
        if (!seed_only) {
          if (HidService* d = hid_service_for(m.page, m.usage))
            orientation_from_host(*d, orient, in.time_ns);
        }
        return;
      }
      HidService* d = hid_service_for(m.page, m.usage);
      if (!d) return;
      const double k = m.sensor == hostlink::kGyro ? 180 / M_PI : 1;
      motion_from_host(*d, m.event_type, in.x * k, in.y * k, in.z * k, in.time_ns);
    }
  } else if (in.kind == hostlink::Input::kDeviceMotion) {
    static const int node = hid_node_of(kUsagePageAppleVendorMotion, kUsageDeviceMotion);
    if (node >= 0) device_motion_from_host(node, in.motion, in.time_ns);
  }
}

int32_t submit_button(ButtonReport report) {
  shm::Hold hold(g_buttons->lock);
  const size_t capacity = std::size(g_buttons->pending);
  if (g_buttons->count == capacity) return kIOReturnNoSpace;
  g_buttons->pending[(g_buttons->head + g_buttons->count) % capacity] = report;
  ++g_buttons->count;
  shm::wake_all(&g_buttons->changed);
  return 0;
}

void* deliver_buttons(void*) {
  for (;;) {
    ButtonReport report;
    const uint32_t seen = g_buttons->changed.load();
    bool have;
    {
      shm::Hold hold(g_buttons->lock);
      have = g_buttons->count != 0;
      if (have) {
        report = g_buttons->pending[g_buttons->head];
        g_buttons->head = (g_buttons->head + 1) % std::size(g_buttons->pending);
        --g_buttons->count;
      }
    }
    if (!have) {
      shm::wait(&g_buttons->changed, seen, -1);
      continue;
    }
    std::lock_guard<std::mutex> hold(g_hid_lock);
    if (auto* d = hid_service_for(kUsagePageConsumer, kUsageConsumerControl))
      enqueue_key(*d, kUsagePageConsumer, 0x40, report.down, report.timestamp);
  }
}

int32_t button_method(Connection& cn, uint32_t selector, const std::vector<uint64_t>& scalars,
                      const std::string& input) {
  switch (selector) {
    case 0: {  // Create: consumer control, one Menu bit followed by seven padding bits.
      constexpr uint8_t descriptor[] = {
        0x05, 0x0c, 0x09, 0x01, 0xa1, 0x01, 0x09, 0x40, 0x15, 0x00, 0x25, 0x01, 0x75,
        0x01, 0x95, 0x01, 0x81, 0x02, 0x75, 0x07, 0x95, 0x01, 0x81, 0x01, 0xc0,
      };
      Value props;
      if (!parse_matching(input, &props)) return kIOReturnBadArgument;
      const Value* d = props.get("ReportDescriptor");
      if (!d || d->t != Value::kData || d->s.size() != sizeof descriptor ||
          memcmp(d->s.data(), descriptor, sizeof descriptor)) return kIOReturnUnsupported;
      cn.home_button = true;
      return 0;
    }
    case 1: cn.home_button = false; return 0;  // Terminate
    case 2:  // HandleReport
      if (!cn.home_button) return kIOReturnNoDevice;
      if (input.size() != 1 || scalars.size() != 1) return kIOReturnBadArgument;
      return submit_button({scalars[0], (input[0] & 1) != 0});
    case 4: return cn.home_button ? 0 : kIOReturnNoDevice;  // RegisterService
    default: return kIOReturnUnsupported;
  }
}

// User clients: services that accept io_connect_method without doing anything need a
// class name here; the rest answer kIOReturnUnsupported.
// Accepting clients answer success with zeroed outputs of the sizes asked for.
bool accepting(const std::string& cls) {
  return cls == "AppleMobileFileIntegrity" || cls == "IOKitDiagnostics" || cls == "AppleSEPManager" ||
         cls == "AppleKeyStore" || cls == "IOPMrootDomain" || cls == "IOMobileFramebufferShim" ||
         cls == "IOHIDSystem";
}

// The layout properties of an IOSurface creation dictionary.
uint64_t num_of(const Value& d, const char* key) {
  const Value* v = d.get(key);
  return v && v->t == Value::kNumber ? v->integer() : 0;
}

// Plane extended-pixel counts are non-negative 32-bit values; reject negative or out-of-range
// numbers before narrowing so upper bits are never silently truncated.
bool ext_pixels_of(const Value& d, const char* key, uint32_t* out) {
  const Value* v = d.get(key);
  if (!v || v->t != Value::kNumber) return true;
  if (v->is_float()) {
    double r = v->real();
    if (!(r >= 0.0) || r > static_cast<double>(INT32_MAX)) return false;
    *out = static_cast<uint32_t>(r);
    return true;
  }
  if (v->num > static_cast<uint64_t>(INT32_MAX)) return false;
  *out = static_cast<uint32_t>(v->num);
  return true;
}

bool extended_pixels(const Value& d, iosurface::Plane& plane) {
  return ext_pixels_of(d, "IOSurfacePlaneExtendedPixelsOnLeft", &plane.ext_left) &&
         ext_pixels_of(d, "IOSurfacePlaneExtendedPixelsOnRight", &plane.ext_right) &&
         ext_pixels_of(d, "IOSurfacePlaneExtendedPixelsOnTop", &plane.ext_top) &&
         ext_pixels_of(d, "IOSurfacePlaneExtendedPixelsOnBottom", &plane.ext_bottom);
}

bool surface_props(const std::string& ser, iosurface::Props* p) {
  Value d;
  if (!parse_matching(ser, &d, /*surface=*/true) || d.t != Value::kDict) return false;
  *p = {};
  p->width = num_of(d, "IOSurfaceWidth");
  p->height = num_of(d, "IOSurfaceHeight");
  p->bytes_per_row = num_of(d, "IOSurfaceBytesPerRow");
  p->offset = num_of(d, "IOSurfaceOffset");
  p->alloc_size = num_of(d, "IOSurfaceAllocSize");
  p->pixel_format = static_cast<uint32_t>(num_of(d, "IOSurfacePixelFormat"));
  p->cache_mode = static_cast<uint32_t>(num_of(d, "IOSurfaceCacheMode"));
  p->bytes_per_element = static_cast<uint16_t>(num_of(d, "IOSurfaceBytesPerElement"));
  p->element_width = static_cast<uint8_t>(num_of(d, "IOSurfaceElementWidth"));
  p->element_height = static_cast<uint8_t>(num_of(d, "IOSurfaceElementHeight"));
  if (const Value* planes = d.get("IOSurfacePlaneInfo"); planes && planes->t == Value::kArray) {
    for (const Value& pl : planes->arr) {
      if (p->plane_count >= 4 || pl.t != Value::kDict) break;
      iosurface::Plane& o = p->planes[p->plane_count++];
      o.width = num_of(pl, "IOSurfacePlaneWidth");
      o.height = num_of(pl, "IOSurfacePlaneHeight");
      if (const Value* bv = pl.get("IOSurfacePlaneBase"); bv && bv->t == Value::kNumber) {
        o.base = bv->integer();
        o.has_base = true;
      }
      if (const Value* ov = pl.get("IOSurfacePlaneOffset"); ov && ov->t == Value::kNumber) {
        o.offset = ov->integer();
        o.has_offset = true;
      }
      o.bytes_per_row = num_of(pl, "IOSurfacePlaneBytesPerRow");
      o.size = num_of(pl, "IOSurfacePlaneSize");
      o.bytes_per_element = static_cast<uint16_t>(num_of(pl, "IOSurfacePlaneBytesPerElement"));
      o.element_width = static_cast<uint8_t>(num_of(pl, "IOSurfacePlaneElementWidth"));
      o.element_height = static_cast<uint8_t>(num_of(pl, "IOSurfacePlaneElementHeight"));
      if (!extended_pixels(pl, o)) return false;
    }
  }
  return p->plane_count || extended_pixels(d, p->planes[0]);
}

}  // namespace

void init_input() {
  g_buttons = shm::make<ButtonReports>();
  g_inputs = shm::make<InputRegistry>();
  // shm::make supplies zeroed storage, not C++ member initializers.
  for (auto& settings : g_inputs->settings) settings = {};
  std::copy_n(hostlink::boot_mice, hostlink::kMice, g_inputs->mice);
  std::copy_n(hostlink::boot_gamepads, hostlink::kGamepads, g_inputs->gamepads);
  std::copy_n(hostlink::boot_keyboards, hostlink::kKeyboards, g_inputs->keyboards);
}

bool disk_node(const char* name, bool* raw, uint32_t* rdev) {
  *raw = name[0] == 'r';
  if (*raw) ++name;
  if (strncmp(name, "disk", 4) != 0) return false;
  load();
  for (const Node& n : g_nodes) {
    // The media object: the node with the device number (drivers above it repeat the name).
    const Value* bsd = n.props.get("BSD Name");
    const Value* major = n.props.get("BSD Major");
    const Value* minor = n.props.get("BSD Minor");
    if (!bsd || bsd->s != name || !major || !minor) continue;
    *rdev = static_cast<uint32_t>(major->num << 24 | minor->num);
    return true;
  }
  return false;
}

uint64_t user_client_trap(const uint64_t* a) {
  load();
  uint64_t data = 0;
  const Connection* conn = ipc::kobject_of(static_cast<uint32_t>(a[0]), &data) == Kobj::kIoConnect ? g_conns.at(data) : nullptr;
  if (!conn) return static_cast<uint32_t>(kIOReturnBadArgument);
  const std::string& cls = g_nodes[conn->node].cls;
  if (cls == "IOSurfaceRoot") return iosurface::trap(static_cast<uint32_t>(a[1]), a + 2);
  ILOG(kMissing, "IOConnectTrap %s index %llu", cls.c_str(), (unsigned long long)a[1]);
  return static_cast<uint32_t>(kIOReturnUnsupported);
}

bool serve(Kobj kind, const Request& rq, ReplySpec& out) {
  load();
  Reader rd(rq);
  int node = kind == Kobj::kIoObject ? static_cast<int>(rq.kobj_data) : -1;
  const uint32_t object_generation = rq.kobj_data >> 32;
  if (node >= static_cast<int>(g_nodes.size())) node = -1;
  Connection* const conn = kind == Kobj::kIoConnect ? g_conns.at(rq.kobj_data) : nullptr;
  Iterator* const iter = kind == Kobj::kIoIterator ? g_iters.at(rq.kobj_data) : nullptr;
  auto need_node = [&]() {
    if (node < 0) { out.ret = kIOReturnBadArgument; return false; }
    return true;
  };
  switch (rq.id) {
    case 2877: {  // io_server_version
      out.u64(0x0000000013480000ull);
      return true;
    }
    case 2800: {  // io_object_get_class
      if (kind == Kobj::kIoIterator) { out.cstr("IOUserIterator", 15); return true; }
      if (kind == Kobj::kIoConnect) { out.cstr("IOUserClient", 13); return true; }
      if (!need_node()) return true;
      const std::string& c = g_nodes[node].cls;
      out.cstr(c.c_str(), c.size() + 1);
      return true;
    }
    case 2801: {  // io_object_conforms_to
      std::string cls = rd.cstr();
      out.u32(node >= 0 && conforms(g_nodes[node], cls) ? 1 : 0);
      return true;
    }
    case 2860: {  // io_object_get_superclass(main, obj_name)
      std::string cls = rd.cstr();
      std::string sup;
      for (const auto& nd : g_nodes)
        for (size_t k = 0; k + 1 < nd.chain.size(); ++k)
          if (nd.chain[k] == cls) { sup = nd.chain[k + 1]; break; }
      if (sup.empty()) { out.ret = kIOReturnNotFound; return true; }
      out.cstr(sup.c_str(), sup.size() + 1);
      return true;
    }
    case 2802: {  // io_iterator_next
      std::lock_guard<std::mutex> hold(g_iter_lock);
      uint32_t port = 0;
      if (iter) {
        Iterator& it = *iter;
        if (it.pos < it.items.size()) port = ipc::io_object_port(it.items[it.pos++]);
        else if (it.live) {
          it.items.clear();
          it.pos = 0;
        }
      }
      out.ports.push_back(port);
      return true;
    }
    case 2803: {  // io_iterator_reset
      std::lock_guard<std::mutex> hold(g_iter_lock);
      if (iter) iter->pos = 0;
      return true;
    }
    case 2834:  // io_iterator_is_valid
      out.u32(1);
      return true;
    case 2844: case 2882: {  // io_service_match_property_table(_bin): does this entry match?
      if (!need_node()) return true;
      std::string ms = rq.id == 2844 ? rd.cstr() : rd.inband();
      Value m;
      if (!parse_matching(ms, &m)) { out.ret = kIOReturnBadArgument; return true; }
      out.u32(current_input(g_nodes[node], object_generation) && matches(node, m) ? 1 : 0);
      return true;
    }
    case 2873: case 2804: case 2880: case 2881: {
      // get_matching_service(s): XML c_string (2873/2804) or binary inband (2880/2881)
      std::string ms = (rq.id == 2873 || rq.id == 2804) ? rd.cstr() : rd.inband();
      Value m;
      if (!parse_matching(ms, &m)) { out.ret = kIOReturnBadArgument; return true; }
      std::vector<uint64_t> found = match_all(m);
      ILOG(kMissing, "IOKit match %s -> %zu", describe(m).c_str(), found.size());
      if (rq.id == 2873 || rq.id == 2880) out.ports.push_back(found.empty() ? 0 : ipc::io_object_port(found[0]));
      else out.ports.push_back(ipc::kobject_port(Kobj::kIoIterator, g_iters.add(std::move(found))));
      return true;
    }
    case 2883: case 2884: case 2849: case 2868: {  // io_service_add_notification(_bin, _64)
      std::string type = rd.cstr();
      std::string ms = (rq.id == 2849 || rq.id == 2868) ? rd.cstr() : rd.inband();
      Value m;
      NotificationHeader header{};
      if (type == "IOServiceFirstPublish" || type == "IOServicePublish") header.type = 100;
      if (type == "IOServiceFirstMatch" || type == "IOServiceMatched") header.type = 101;
      if (type == "IOServiceTerminate") header.type = 102;
      if (!header.type || !parse_matching(ms, &m)) {
        out.ports.push_back(iterator_port({}));
        return true;
      }
      std::lock_guard<std::mutex> hold(g_iter_lock);
      std::vector<uint64_t> found;
      if (header.type != 102) found = match_all(m);
      ILOG(kMissing, "IOKit notification %s %s -> %zu", type.c_str(), describe(m).c_str(), found.size());
      size_t index = g_iters.add(std::move(found));
      const Value* provider = m.get("IOProviderClass");
      int hid = g_keyboards[0].node >= 0 ? g_keyboards[0].node :
                g_mice[0].node >= 0 ? g_mice[0].node : g_gamepads[0].node;
      if (hid >= 0 && (!provider || conforms(g_nodes[hid], provider->s)) &&
          rq.nports == 1 && rd.references(header.refs, rq.id == 2884 || rq.id == 2868)) {
        out.reply_notifier = ipc::io_matching_create(rq.ports[0], index);
        if (out.reply_notifier) {
          g_iters.at(index)->live = true;
          g_matching.push_back({out.reply_notifier, index, header, std::move(m)});
        }
      }
      out.ports.push_back(out.reply_notifier ? 0 : ipc::kobject_port(Kobj::kIoIterator, index));
      return true;
    }
    case 2850: case 2869: {  // io_service_add_interest_notification(_64)(type, wake_port, reference)
      // A null notifier reads as a failure (IORegisterForSystemPower's callers give up).
      std::string type;
      uint64_t refs[8] = {};
      if (rq.nports != 1 || !rd.interest(type, refs, rq.id == 2869)) {
        out.ret = kIOReturnBadArgument;
        return true;
      }
      if (node >= 0 && g_nodes[node].hotplug() && type == "IOGeneralInterest") {
        std::lock_guard<std::mutex> hold(g_iter_lock);
        if (!current_input(g_nodes[node], rq.kobj_data >> 32)) { out.ret = kIOReturnNoDevice; return true; }
        out.reply_notifier = ipc::io_interest_create(rq.ports[0], rq.kobj_data);
        if (!out.reply_notifier) { out.ret = kIOReturnBadArgument; return true; }
        Interest c{out.reply_notifier, node, {12, 160, {}}};
        memcpy(c.header.refs, refs, sizeof refs);
        g_interest.push_back(c);
        out.ports.push_back(0);
        return true;
      }
      if (node >= 0 && node == g_battery && type == "IOGeneralInterest") {
        battery::Report rep{};
        int64_t fc = 0;
        if (battery::enabled() || battery::current(&rep, &fc)) {
          uint64_t notifier = battery::add_interest(rq.ports[0], refs, static_cast<uint64_t>(node));
          if (!notifier) {
            out.ret = kIOReturnBadArgument;
            return true;
          }
          out.ports.push_back(0);  // IPC transfers the kernel-owned right into this descriptor.
          out.reply_notifier = notifier;
          return true;
        }
      }
      out.ports.push_back(iterator_port({}));
      return true;
    }
    case 2809: {  // io_registry_entry_from_path
      std::string p = rd.cstr();
      int i = from_path(p);
      ILOG(kMissing, "IOKit path %s -> %d", p.c_str(), i);
      out.ports.push_back(object_port(i));
      return true;
    }
    case 2827:  // io_registry_get_root_entry
      out.ports.push_back(object_port(0));
      return true;
    case 2887: {  // io_device_tree_entry_exists_with_name
      std::string nm = rd.cstr();
      bool any = false;
      for (const auto& nd : g_nodes)
        if ((nd.planes & 2) && nd.name == nm) any = true;
      out.u32(any);
      return true;
    }
    case 2810: case 2843: {  // get_name(_in_plane)
      if (!need_node()) return true;
      const std::string& nm = g_nodes[node].name;
      out.cstr(nm.c_str(), nm.size() + 1);
      return true;
    }
    case 2854: {  // io_registry_entry_get_location_in_plane(plane): position among siblings
      if (!need_node()) return true;
      std::string plane = rd.cstr();
      int parent = g_nodes[node].parent;
      if (parent < 0) { out.ret = kIOReturnNotFound; return true; }
      std::vector<int> sib = children_in(parent, plane_bit(plane));
      size_t k = 0;
      while (k < sib.size() && sib[k] != node) ++k;
      char loc[16];
      snprintf(loc, sizeof loc, "%zu", k + 1);
      out.cstr(loc, strlen(loc) + 1);
      return true;
    }
    case 2826: {  // io_registry_entry_get_path(plane)
      if (!need_node()) return true;
      std::string p = path_of(node, rd.cstr());
      out.cstr(p.c_str(), p.size() + 1);
      return true;
    }
    case 2829: {  // io_registry_entry_in_plane
      std::string plane = rd.cstr();
      out.u32(node >= 0 && (g_nodes[node].planes & plane_bit(plane)) ? 1 : 0);
      return true;
    }
    case 2871:  // io_registry_entry_get_registry_entry_id
      out.u64(node >= 0 ? registry_id(rq.kobj_data) : 0);
      return true;
    case 2813: case 2814: case 2833: case 2806: {
      // child / parent iterator (plane), create_iterator(plane, options), registry_create_iterator
      std::string plane = rd.cstr();
      int bit = plane_bit(plane);
      std::vector<int> items;
      if (rq.id == 2813 && node >= 0) items = children_in(node, bit);
      if (rq.id == 2814 && node >= 0 && g_nodes[node].parent >= 0) items.push_back(g_nodes[node].parent);
      if (rq.id == 2833 || rq.id == 2806) {
        uint32_t options = rd.u32();
        int start = rq.id == 2806 ? (bit == 2 ? g_dt_root : 0) : node;
        if (start >= 0) {
          std::vector<int> stack = children_in(start, bit);
          while (!stack.empty()) {
            int c = stack.front();
            stack.erase(stack.begin());
            items.push_back(c);
            if (options & 1)
              for (int k : children_in(c, bit)) stack.push_back(k);
          }
        }
      }
      out.ports.push_back(iterator_port(items));
      return true;
    }
    case 2812: {  // io_registry_entry_get_property_bytes(name, dataCnt)
      if (!need_node()) return true;
      std::string nm = rd.cstr();
      uint32_t cap = rd.u32();
      Value snapshot;
      const Value* v = node_properties(node, snapshot, &object_generation).get(nm.c_str());
      if (!v) { out.ret = kIOReturnNoResources; return true; }
      std::string bytes;
      if (!prop_bytes(*v, &bytes)) { out.ret = kIOReturnBadArgument; return true; }
      // Too small a buffer gets nothing, as XNU copies nothing into it and says so.
      if (bytes.size() > cap) { out.ret = kIOReturnIPCError; return true; }
      out.inband(bytes.data(), static_cast<uint32_t>(bytes.size()));
      return true;
    }
    case 2805: case 2879: case 2889: case 2855: {
      // get_property (XML, by name), get_property_bin(plane, name, options),
      // get_property_bin_buf(plane, name, options, buf, bufsize), get_property_recursively
      if (!need_node()) return true;
      std::string plane, nm;
      uint32_t options = 0;
      if (rq.id == 2805) {
        nm = rd.cstr();
      } else {
        plane = rd.cstr();
        nm = rd.cstr();
        options = rd.u32();
      }
      Value snapshot;
      const Value* v = node_properties(node, snapshot, &object_generation).get(nm.c_str());
      if (options & 2) {
        for (int c = g_nodes[node].parent; c >= 0 && !v; c = g_nodes[c].parent)
          v = node_properties(c, snapshot).get(nm.c_str());
      } else if (options & 1) {
        const int bit = registered_plane_bit(plane);
        if (!v && bit && (g_nodes[node].planes & bit)) {
          std::vector<uint8_t> visited(g_nodes.size(), 0);
          std::deque<int> q;
          q.push_back(node);
          visited[static_cast<size_t>(node)] = 1;
          while (!q.empty() && !v) {
            int c = q.front();
            q.pop_front();
            for (int ch : children_in(c, bit)) {
              if (visited[static_cast<size_t>(ch)]) continue;
              visited[static_cast<size_t>(ch)] = 1;
              v = node_properties(ch, snapshot).get(nm.c_str());
              if (v) break;
              q.push_back(ch);
            }
          }
        }
      }
      // Once a process for each: the compositor asks its display for two of them (underrun,
      // IdleState) every few frames.
      if (log_on(Log::kMissing) &&
          (log_on(Log::kTrap) || !said_before(std::hash<std::string>()(nm) * 31 + static_cast<uint64_t>(node))))
        logf("IOKit property %s of %s: %s", nm.c_str(), g_nodes[node].name.c_str(), v ? "found" : "not found");
      if (!v) { out.ret = kIOReturnNotFound; return true; }
      std::vector<uint8_t> bytes;
      if (rq.id == 2805 || rq.id == 2855) {
        std::string x;
        xml(x, *v);
        bytes.assign(x.begin(), x.end());
        bytes.push_back(0);
      } else {
        bytes = serialize(*v);
      }
      if (rq.id == 2889) {
        uint64_t buf = rd.u64(), bufsize = rd.u64();
        if (buf && bufsize >= bytes.size()) {
          memcpy(reinterpret_cast<void*>(buf), bytes.data(), bytes.size());
          ool_reply(out, {});
          out.u64(bytes.size());
          out.u32(0);
          return true;
        }
        ool_reply(out, bytes);
        out.u64(0);
        out.u32(static_cast<uint32_t>(bytes.size()));
        return true;
      }
      ool_reply(out, bytes);
      out.u32(static_cast<uint32_t>(bytes.size()));
      return true;
    }
    case 2811: case 2878: case 2888: {  // get_properties (XML), _bin, _bin_buf(buf, bufsize)
      if (!need_node()) return true;
      Value snapshot;
      Value all = node_properties(node, snapshot, &object_generation);
      if (all.t != Value::kDict) all.t = Value::kDict;
      std::vector<uint8_t> bytes;
      if (rq.id == 2811) {
        std::string x;
        xml(x, all);
        bytes.assign(x.begin(), x.end());
        bytes.push_back(0);
      } else {
        bytes = serialize(all);
      }
      if (rq.id == 2888) {
        uint64_t buf = rd.u64(), bufsize = rd.u64();
        if (buf && bufsize >= bytes.size()) {
          memcpy(reinterpret_cast<void*>(buf), bytes.data(), bytes.size());
          ool_reply(out, {});
          out.u64(bytes.size());
          out.u32(0);
          return true;
        }
        ool_reply(out, bytes);
        out.u64(0);
        out.u32(static_cast<uint32_t>(bytes.size()));
        return true;
      }
      ool_reply(out, bytes);
      out.u32(static_cast<uint32_t>(bytes.size()));
      return true;
    }
    case 2863: {  // io_connect_map_memory_into_task(memory_type, task, address, size, flags)
      if (!conn) {
        out.ret = kIOReturnUnsupported;
        return true;
      }
      Connection& c = *conn;
      const Node& n = g_nodes[c.node];
      uint32_t mtype = rd.u32();
      if (c.type == kHidFastPathClientType) {
        if (mtype != 0) { out.ret = kIOReturnUnsupported; return true; }
        if (!c.fast_path) {
          uint64_t addr = 0;
          if (vm::map_anon(&addr, kFastPathBytes, 0, 1 /*ANYWHERE*/, PROT_READ | PROT_WRITE) != 0) {
            out.ret = kIOReturnNoMemory;
            return true;
          }
          c.fast_path = reinterpret_cast<uint32_t*>(addr);
        }
        out.u64(reinterpret_cast<uint64_t>(c.fast_path));
        out.u64(kFastPathBytes);
        return true;
      }
      if (conforms(n, "IOHIDSystem")) {
        // Shared EvGlobals memory page for WindowServer's IOHIDCreateSharedMemory.
        static uint64_t g_hid_sys_mem = 0;
        constexpr uint64_t kHidSysBytes = 64 * 1024;
        if (!g_hid_sys_mem) {
          if (vm::map_anon(&g_hid_sys_mem, kHidSysBytes, 0, 1 /*ANYWHERE*/, PROT_READ | PROT_WRITE) != 0) {
            out.ret = kIOReturnNoMemory;
            return true;
          }
        }
        out.u64(g_hid_sys_mem);
        out.u64(kHidSysBytes);
        return true;
      }
      if (n.cls == "IOMobileFramebufferShim" && mtype == kFrameInfoType) {
        // The frame info's queue, where there is any to tell.
        std::lock_guard<std::mutex> hold(g_frame_info.lock);
        if (!frame_info_told()) {
          out.ret = kIOReturnUnsupported;
          return true;
        }
        if (!g_frame_info.queue) {
          uint64_t addr = 0;
          if (vm::map_anon(&addr, kFrameInfoQueueBytes, 0, 1 /*ANYWHERE*/, PROT_READ | PROT_WRITE) != 0) {
            out.ret = kIOReturnNoMemory;
            return true;
          }
          g_frame_info.queue = reinterpret_cast<uint32_t*>(addr);
          g_frame_info.queue[0] = kFrameInfoQueueSize;
        }
        out.u64(reinterpret_cast<uint64_t>(g_frame_info.queue));
        out.u64(kFrameInfoQueueBytes);
        return true;
      }
      if (mtype != 0) {
        out.ret = kIOReturnUnsupported;
        return true;
      }
      if (c.home_button) {
        // An input-only user device never receives get/set-report requests.
        if (!c.report_queue) {
          if (vm::map_anon(&c.report_queue, kHidQueueBytes, 0, 1, PROT_READ | PROT_WRITE) != 0) {
            out.ret = kIOReturnNoMemory;
            return true;
          }
          *reinterpret_cast<uint32_t*>(c.report_queue) = kHidQueueSize;
        }
        out.u64(c.report_queue);
        out.u64(kHidQueueBytes);
        return true;
      }
      if (!conforms(n, "IOHIDEventService")) {
        out.ret = kIOReturnUnsupported;
        return true;
      }
      // The event queue.
      std::lock_guard<std::mutex> hold(g_hid_lock);
      if (!current_input(n, c.generation)) {
        out.ret = kIOReturnNoDevice;
        return true;
      }
      HidService* h = hid_service(c.node);
      if (n.hotplug() && h->owner != UINT64_MAX && h->owner != rq.kobj_data) {
        out.ret = kIOReturnExclusiveAccess;
        return true;
      }
      if (!h->queue) {
        uint64_t addr = 0;
        if (vm::map_anon(&addr, kHidQueueBytes, 0, 1 /*ANYWHERE*/, PROT_READ | PROT_WRITE) != 0) {
          out.ret = kIOReturnNoMemory;
          return true;
        }
        h->queue = reinterpret_cast<uint32_t*>(addr);
        h->queue[0] = kHidQueueSize;
        open_input(*h);
      }
      if (n.hotplug()) {
        h->owner = rq.kobj_data;
        c.report_queue = reinterpret_cast<uint64_t>(h->queue);
      }
      out.u64(reinterpret_cast<uint64_t>(h->queue));
      out.u64(kHidQueueBytes);
      return true;
    }
    case 2864:  // io_connect_unmap_memory_from_task: the queue stays (one client, one mapping)
      if (conn) release_fast_path(*conn);
      return true;
    case 2818: case 2867:  // io_connect_set_notification_port(_64)(type, port, reference)
      if (conn && conforms(g_nodes[conn->node], "IOHIDEventService")) {
        std::lock_guard<std::mutex> hold(g_hid_lock);
        int index = conn->node;
        HidService& d = *hid_service(index);
        const auto& cn = *conn;
        if (!current_input(g_nodes[index], cn.generation)) { out.ret = kIOReturnNoDevice; return true; }
        if (g_nodes[index].hotplug()) {
          if (d.owner != UINT64_MAX && d.owner != rq.kobj_data) {
            out.ret = kIOReturnExclusiveAccess;
            return true;
          }
          if (rq.nports && rq.ports[0]) d.owner = rq.kobj_data;
        }
        bool opening = !d.notify_port;
        d.notify_port = rq.nports ? rq.ports[0] : 0;
        if (opening) open_input(d);
      } else if (conn && g_nodes[conn->node].cls == "IOMobileFramebufferShim" && rd.u32() == kFrameInfoType) {
        std::lock_guard<std::mutex> hold(g_frame_info.lock);
        g_frame_info.notify_port = rq.nports ? rq.ports[0] : 0;
      }
      return true;
    case 2828: case 2821: case 2816: case 2832: case 2890: case 2851:
      // set_properties, connect_set_properties,
      // service_close, wait_quiet(_with_options), acknowledge_notification
      if (rq.id == 2816 && conn && g_nodes[conn->node].cls == "IOHIDResource") {
        if (conn->report_queue) vm::deallocate(conn->report_queue, kHidQueueBytes);
        conn->report_queue = 0;
        conn->home_button = false;
      }
      if (rq.id == 2816 && conn) {
        auto& cn = *conn;
        if (g_nodes[cn.node].hotplug()) {
          std::lock_guard<std::mutex> hold(g_hid_lock);
          HidService& d = *hid_service(cn.node);
          if (d.owner == rq.kobj_data) {
            d.owner = UINT64_MAX;
            d.queue = nullptr;
            d.notify_port = 0;
          }
          if (cn.report_queue) vm::deallocate(cn.report_queue, kHidQueueBytes);
          cn.report_queue = 0;
        }
        if (conforms(g_nodes[conn->node], gpu::kServiceClass)) gpu::close(conn->type);
        release_fast_path(*conn);
        if (!g_nodes[conn->node].socket.empty()) {
          std::lock_guard<std::mutex> hold(package_lock(rq.kobj_data));
          close_package(*conn);  // which its daemon sees as the client's end
        }
      }
      if (rq.id == 2828 || rq.id == 2821) {
        const int n = rq.id == 2828 ? node : conn ? conn->node : -1;
        if (n >= 0 && (g_nodes[n].cls == "AppleARMBacklight" || conforms(g_nodes[n], "IOHIDEventService"))) {
          uint32_t generation = rq.id == 2828 ? rq.kobj_data >> 32 : conn->generation;
          service_properties(n, generation, rq);
        }
        out.u32(0);  // result
      }
      return true;
    case 2831:  // io_service_get_busy_state
      out.u32(0);
      return true;
    case 2856:  // io_service_get_state: state, busy_state, accumulated_busy_time
      out.u64(0);
      out.u32(0);
      out.u64(0);
      return true;
    case 2862: {  // io_service_open_extended(owningTask, connect_type, ndr, properties)
      if (!need_node()) return true;
      uint32_t type = rd.u32();
      ILOG(kMissing, "IOServiceOpen %s type %u", g_nodes[node].cls.c_str(), type);
      if (conforms(g_nodes[node], gpu::kServiceClass) && type == gpu::kEventClient) {
        // A shared event's port: no connection of this process's, an object every process
        // that is handed it reads the same.
        const uint64_t name = gpu::event_port_open();
        if (!name) { out.ret = kIOReturnUnsupported; return true; }
        out.ports.push_back(ipc::kobject_port(Kobj::kIoConnect, gpu::kEventPortTag | name));
        out.u32(0);  // result
        return true;
      }
      if (conforms(g_nodes[node], gpu::kServiceClass)) {
        if (int32_t r = gpu::open(type)) { out.ret = r; return true; }
      }
      uint32_t generation = rq.kobj_data >> 32;
      if (!current_input(g_nodes[node], generation)) {
        out.ret = kIOReturnNoDevice;
        return true;
      }
      if (conforms(g_nodes[node], "IO80211Controller") || conforms(g_nodes[node], "IO80211Interface")) {
        out.ret = kIOReturnUnsupported;
        return true;
      }
      int package_fd = -1;
      if (!g_nodes[node].socket.empty()) {
        // The daemon may refuse the client, and is asked before there is a connection.
        int32_t result = 0;
        package_fd = iokit_package::open(g_nodes[node].socket.c_str(), g_nodes[node].cls,
                                         static_cast<uint32_t>(proc::self_pid()), type, &result);
        if (package_fd < 0) {
          ILOG(kMissing, "IOServiceOpen %s: its package's daemon answers %#x", g_nodes[node].cls.c_str(), result);
          out.ret = result;
          return true;
        }
      }
      const uint64_t opened = g_conns.add(node, type, generation);
      g_conns.at(opened)->package_fd = package_fd;
      if (conforms(g_nodes[node], "IOHIDEventService") && type == kHidFastPathClientType) {
        const MotionSensor* m = motion_sensor_of(node);
        if (!m || m->sensor != hostlink::kDeviceMotion) { out.ret = kIOReturnUnsupported; return true; }
      } else if (conforms(g_nodes[node], "IOHIDEventService")) {
        if (type != kHidEventServiceClientType) { out.ret = kIOReturnUnsupported; return true; }
        std::lock_guard<std::mutex> hold(g_hid_lock);
        HidService* h = hid_service(node);
        if (h->usage_page == kUsagePageConsumer && g_button_reader != getpid()) {
          pthread_t reader;
          if (create_host_thread(&reader, nullptr, deliver_buttons, nullptr) == 0) {
            pthread_detach(reader);
            g_button_reader = getpid();
          }
        }
        hostlink::set_input_sink(input_from_host);
        hostlink::start();
      }
      out.ports.push_back(ipc::kobject_port(Kobj::kIoConnect, opened));
      out.u32(0);  // result
      return true;
    }
    case 2820: {  // io_connect_add_client(connect_to)
      // The GPU bundle asks its own connection whether a port it was handed is a shared
      // event's port of the accelerator's, before it calls on it.
      uint64_t data = 0;
      const bool ours = conn && conn->type == gpu::kBundleClient &&
                        conforms(g_nodes[conn->node], gpu::kServiceClass);
      if (!ours || !rq.nports || ipc::kobject_of(rq.ports[0], &data) != Kobj::kIoConnect ||
          !(data & gpu::kEventPortTag))
        out.ret = kIOReturnBadArgument;
      return true;
    }
    case 2817: {  // io_connect_get_service
      if (conn) {
        const auto& c = *conn;
        out.ports.push_back(ipc::io_object_port(uint64_t(c.generation) << 32 | c.node));
      } else out.ret = kIOReturnBadArgument;
      return true;
    }
    case 2865: case 2866: {  // io_connect_method, io_connect_async_method
      // The GPU bundle's calls are every frame's: in the log only with the traps.
      const bool event_port = kind == Kobj::kIoConnect && (rq.kobj_data & gpu::kEventPortTag);
      const bool gpu_client = conn && conn->type != kHidFastPathClientType &&
                              g_nodes[conn->node].socket.empty() && conforms(g_nodes[conn->node], gpu::kServiceClass);
      const bool gpu_call = (event_port || (gpu_client && conn->type == gpu::kBundleClient)) && !log_on(Log::kTrap);
      if (!event_port && !conn) {
        out.ret = kIOReturnBadArgument;
        return true;
      }
      bool async = rq.id == 2866;
      if (async) {
        // (wake_port, reference[*:8], ...): the completion would go to wake_port with
        // the reference; nothing here completes later, so both are dropped.
        uint32_t nref = rd.u32();
        for (uint32_t k = 0; k < nref && k < 8; ++k) rd.u64();
      }
      uint32_t selector = rd.u32();
      // GPU calls carry at most kScalars words on the link. Copy from the (possibly
      // unaligned) message as before, keeping larger calls on the ordinary path.
      const uint32_t input_count = rd.u32();
      uint64_t words[gpulink::kScalars];
      std::vector<uint64_t> scalars;
      const bool local = (event_port || gpu_client) && input_count <= gpulink::kScalars;
      if (!local) scalars.resize(input_count);
      std::span<uint64_t> inputs(local ? words : scalars.data(), input_count);
      rd.scalars(inputs);
      std::string inband = rd.inband();
      uint64_t ool_in = rd.u64(), ool_in_size = rd.u64();
      uint32_t inband_out = rd.u32(), scalar_out = rd.u32();
      // A struct output of more than 4096 bytes is written at ool_output, in the caller.
      uint64_t ool_addr = rd.u64();
      uint64_t ool_out = rd.u64();
      uint64_t ool_written = 0;
      auto method_reply = [&](const void* data, uint32_t size, std::span<const uint64_t> values) {
        // Swaps and GPU calls take this path every frame. Reserve both counts, the padded
        // in-band result, the scalars and the OOL size once, after the method sized its reply.
        const size_t padded = (size_t{size} + 3) & ~size_t{3};
        out.payload.reserve(4 + padded + 4 + 8 * scalar_out + 8);
        out.inband(data, size);
        out.u32(scalar_out);
        if (scalar_out) out.append(values.data(), 8 * scalar_out);
        out.u64(ool_written);
      };
      if (event_port) {
        scalar_out = std::min(scalar_out, gpulink::kScalars);
        uint64_t result[gpulink::kScalars] = {};
        std::span<uint64_t> oscal(result, scalar_out);
        int32_t r = gpu::event_method(rq.kobj_data & ~gpu::kEventPortTag, selector, inputs, oscal);
        if (r) {
          ILOG(kMissing, "GPU event port %llu method %u -> %#x",
               (unsigned long long)(rq.kobj_data & ~gpu::kEventPortTag), selector, r);
          out.ret = r;
          return true;
        }
        method_reply(nullptr, 0, oscal);
        return true;
      }
      if (ool_in_size) {
        // Validate the guest range before resizing inband (up to 64 MiB) on an invalid pointer.
        if (!ool_in || ool_in_size > (64u << 20) || !vm::range_in_guest(ool_in, ool_in_size)) {
          out.ret = kIOReturnBadArgument;
          return true;
        }
        inband.resize(ool_in_size);
        if (!trap::copy_in(inband.data(), ool_in, ool_in_size)) {
          out.ret = kIOReturnBadArgument;
          return true;
        }
      }
      const Connection cn = *conn;
      const std::string& cls = g_nodes[cn.node].cls;
      // So are the display's calls of a swap and a method of IOSurface's that is not here,
      // which the compositor calls four times a frame: seven calls a frame, a hundred and
      // fifty megabytes of log an hour at 120 frames a second.
      const bool frame_call = !log_on(Log::kTrap) &&
                              ((cls == "IOMobileFramebufferShim" && selector >= 4 && selector <= 6) ||
                               (cls == "IOSurfaceRoot" && selector == 58));
      // Exclude sensitive AppleKeyStore key/plaintext payloads from the raw 120-byte body hex
      // dump so keychain secrets never enter diagnostic logs.
      // A request to the credential manager can carry a credential: its own branch below logs
      // the command's id, and the body stays out of the log.
      const bool redact_body = (cls == "AppleKeyStore" &&
                                (selector == 10 || selector == 11 || selector == 43)) ||
                               cls == "AppleCredentialManager";
      if (log_on(Log::kMissing) && !gpu_call && !frame_call) {
        if (!redact_body) {
          char hex[400] = {};
          uint32_t n = rq.size > 24 + 120 ? 120 : rq.size - 24;
          for (uint32_t k = 0; k < n; ++k) snprintf(hex + 3 * k, 4, "%02x ", rq.body[k]);
          logf("  io_connect_method body(%u): %s", rq.size, hex);
        }
        logf("IOConnectCall %s type %u selector %u (in %zu/%zu, out %u/%u/%llu)", cls.c_str(), cn.type,
             selector, inputs.size(), inband.size(), scalar_out, inband_out, (unsigned long long)ool_out);
      }
      if (inband_out > 4096) inband_out = 4096;
      scalar_out = std::min(scalar_out, gpulink::kScalars);
      if (gpu_client) {
        // Serialize the actual GPU reply without first allocating the caller's maximum.
        uint64_t result[gpulink::kScalars] = {};
        std::span<uint64_t> oscal(result, scalar_out);
        std::vector<uint8_t> so;
        int32_t r = gpu::method(cn.type, selector, inputs, inband, ool_addr && ool_out ? ool_out : inband_out,
                                oscal, so);
        if (r) {
          ILOG(kMissing, "GPU client %#x method %u -> %#x", cn.type, selector, r);
          out.ret = r;
          return true;
        }
        if (ool_addr && ool_out) {
          if (so.size() > ool_out || !vm::range_in_guest(ool_addr, so.size())) {
            out.ret = kIOReturnBadArgument;
            return true;
          }
          memcpy(reinterpret_cast<void*>(ool_addr), so.data(), so.size());
          ool_written = so.size();
          inband_out = 0;
        } else {
          inband_out = static_cast<uint32_t>(so.size());
        }
        method_reply(so.data(), inband_out, oscal);
        return true;
      }
      std::vector<uint8_t> obytes(inband_out);
      std::vector<uint64_t> oscal(scalar_out);
      if (!g_nodes[cn.node].socket.empty()) {
        // A package's service: its daemon answers (iokit_package.h).
        if (async) { out.ret = kIOReturnUnsupported; return true; }
        const bool ool = ool_addr && ool_out;
        std::vector<uint8_t> so;
        {
          std::lock_guard<std::mutex> hold(package_lock(rq.kobj_data));
          Connection* live = g_conns.at(rq.kobj_data);
          if (!live || live->package_fd < 0) { out.ret = iokit_package::kNotAttached; return true; }
          bool broken = false;
          out.ret = iokit_package::exchange(live->package_fd, iokit_package::kMethod,
                                            static_cast<uint32_t>(proc::self_pid()), selector, scalars, inband,
                                            scalar_out, ool ? static_cast<uint32_t>(std::min<uint64_t>(ool_out, iokit_package::kMaxBytes)) : inband_out,
                                            &oscal, &so, &broken);
          if (broken) {
            logf("ikernel: IOKit service %s of a package: its daemon did not answer selector %u (%#x)", cls.c_str(),
                 selector, static_cast<uint32_t>(out.ret));
            close_package(*live);
          }
        }
        if (out.ret) return true;
        oscal.resize(scalar_out);
        if (ool) {
          if (so.size() > ool_out || !vm::range_in_guest(ool_addr, so.size())) {
            out.ret = kIOReturnBadArgument;
            return true;
          }
          memcpy(reinterpret_cast<void*>(ool_addr), so.data(), so.size());
          ool_written = so.size();
          inband_out = 0;
        } else {
          obytes = so;
          inband_out = static_cast<uint32_t>(so.size());
        }
      } else if (cls == "IOHIDResource") {
        out.ret = async ? kIOReturnUnsupported : button_method(*conn, selector, scalars, inband);
        if (out.ret) return true;
      } else if (cls == "AppleAPFSContainer" && selector == 9 && inband.size() >= 4 && inband_out >= 2) {
        // volume role (APFS_VOL_ROLE_*, u16) by 0-based volume index, in the volumes' order
        uint32_t idx;
        memcpy(&idx, inband.data(), 4);
        static const uint16_t kRoles[] = {0x1, 0x40, 0x10, 0x8, 0xC0, 0x100, 0x140};
        if (idx >= 7) { out.ret = kIOReturnNotFound; return true; }
        memcpy(obytes.data(), &kRoles[idx], 2);
      } else if (cn.type == kHidFastPathClientType) {
        // 0 opens, 1 closes, 2 copies the latest event into the mapping (u32 size, the
        // event), none when the host's device motion is not on (a quarter of a second old).
        if (selector > 2) { out.ret = kIOReturnUnsupported; return true; }
        if (selector == 2 && cn.fast_path) {
          shm::Hold hold(g_latest_motion->lock);
          const uint64_t now = now_ns();
          if (g_latest_motion->time_ns && now - g_latest_motion->time_ns < 250000000ull) {
            memcpy(cn.fast_path + 1, &g_latest_motion->event, sizeof g_latest_motion->event);
            __atomic_store_n(cn.fast_path, static_cast<uint32_t>(sizeof g_latest_motion->event), __ATOMIC_RELEASE);
          } else {
            __atomic_store_n(cn.fast_path, 0u, __ATOMIC_RELEASE);
          }
        }
      } else if (cls == "AppleM2ScalerCSCDriver" && !async) {
        // CPU scaler::transfer does not wait on or signal IOSurfaceSharedEvent ports carried in
        // IOSurfaceAccelerator requests. Returning success without signaling leaves CARenderServer
        // (backboardd virtualframebuffer / external displays) deadlocked in
        // commitAndWaitUntilSubmitted on the unsignaled event while holding the render server
        // mutex, freezing the display. Refuse calls that reference any GPU shared-event port, or
        // come from backboardd when Metal is available to it (so it falls back to Metal GPU blit,
        // while main-display YCbCr composition uses Composer::shown directly and --gpu-not
        // backboardd retains CPU scaler transfers).
        const char* exe_base = strrchr(g_exe_path, '/');
        // Unknown extensions may carry events. Never scan an arbitrary out-of-line body.
        constexpr size_t kTransferSize = 0x1b0;
        if (scalars.size() > 16 || (selector == 1 && inband.size() > kTransferSize) ||
            (strcmp(exe_base ? exe_base + 1 : g_exe_path, "backboardd") == 0 &&
             !gpu::kept_from_here() && gpu::has_host())) {
          out.ret = kIOReturnUnsupported;
          return true;
        }
        bool has_event_port = false;
        for (uint64_t s : scalars) {
          if (s && s <= 0xffffffffu && swap_event_name(static_cast<uint32_t>(s))) {
            has_event_port = true;
            break;
          }
        }
        if (!has_event_port && selector == 1 && inband.size() == kTransferSize) {
          for (size_t o = 0x70; o + 4 <= inband.size(); o += 4) {
            uint32_t w = 0;
            memcpy(&w, inband.data() + o, 4);
            if (w && swap_event_name(w)) {
              has_event_port = true;
              break;
            }
          }
        }
        if (has_event_port) {
          out.ret = kIOReturnUnsupported;
          return true;
        }
        out.ret = scaler::method(selector, inband);
        if (out.ret) return true;
      } else if (cls == "IOSurfaceRoot" && async) {
        // Notification registrations (surface events for this client): accepted, never
        // fired.
        ILOG(kMissing, "IOSurface async method %u: accepted", selector);
      } else if (cls == "IOSurfaceRoot") {
        iosurface::Props props;
        bool have = selector == 0 && surface_props(inband, &props);
        if (selector == 0 && !have) { out.ret = kIOReturnBadArgument; return true; }
        std::vector<uint8_t> so;
        int32_t r = iosurface::method(selector, scalars, inband, have ? &props : nullptr, oscal, so);
        if (r) {
          if (!frame_call) ILOG(kMissing, "IOSurface method %u -> %#x", selector, r);
          out.ret = r;
          return true;
        }
        if (ool_addr && ool_out) {
          if (so.size() > ool_out) {
            out.ret = kIOReturnNoSpace;
            return true;
          }
          if (!so.empty() && !trap::copy_out(ool_addr, so.data(), so.size())) {
            out.ret = kIOReturnBadArgument;
            return true;
          }
          ool_written = so.size();
          inband_out = 0;
        } else {
          if (selector == 10 && so.size() > inband_out) {
            out.ret = kIOReturnNoSpace;
            return true;
          }
          if (so.size() > inband_out) so.resize(inband_out);
          if (!so.empty() || selector == 0 || selector == 4 || selector == 13 || selector == 34) {
            obytes = so;
            inband_out = static_cast<uint32_t>(so.size());
          }
        }
      } else if (cls == "IOMobileFramebufferShim") {
        // The panel geometry (CLI --panel override or identity::get()). Everything else answers
        // success with zeros.
        if (selector == 8 && scalar_out >= 2) {  // GetDisplaySize
          oscal[0] = kPanelWidth;
          oscal[1] = kPanelHeight;
        } else if (selector == 28 && scalar_out >= 1) {  // GetDotPitch
          oscal[0] = kPanelPpi;
        } else if (selector == 29 && inband_out >= 8) {  // GetDisplayArea: inches, {height, width}
          const uint32_t ppi = kPanelPpi ? kPanelPpi : 227;
          float area_in[2] = {static_cast<float>(kPanelHeight) / ppi,
                              static_cast<float>(kPanelWidth) / ppi};
          memcpy(obytes.data(), area_in, 8);
        } else if (selector == 12 && !scalars.empty()) {  // RequestPowerChange(on)
          const bool on = scalars[0] != 0;
          g_panel_on->store(on, std::memory_order_release);
          hostlink::power(on);
          if (!on) {
            swaps_blank();
            if (identity::mac()) hostlink::cursor_pos(0, 0, 0, 0, kPanelWidth, kPanelHeight, false);
          }
        } else if (selector == 18 && scalar_out >= 1) {  // IsMainDisplay
          // The virtual framebuffer drives the sole built-in panel.
          oscal[0] = 1;
        } else if (selector == 25 && scalar_out >= 1) {  // GetPowerState
          oscal[0] = g_panel_on->load(std::memory_order_acquire);
        } else if (selector == 74 && !scalars.empty() && scalar_out >= 2) {  // frame info: a name
          // None where nothing tells when a swap was on the glass: the compositor's timer
          // then runs free, as it does on a display that reports no timing.
          if (frame_info_told() && scalars[0] < kFrameInfoCount) {
            oscal[0] = kFrameInfoCount;
            oscal[1] = 1;  // by a data queue
            const char* name = kFrameInfoNames[scalars[0]];
            if (strlen(name) < inband_out) memcpy(obytes.data(), name, strlen(name));
          } else if (scalars[0] != 0) {
            out.ret = kIOReturnBadArgument;
            return true;
          }
        } else if (selector == 73 && scalars.size() >= 2 && scalars[0] == kFrameInfoType) {  // frame info: the values wanted
          std::lock_guard<std::mutex> hold(g_frame_info.lock);
          g_frame_info.mask = static_cast<uint32_t>(scalars[1]) & ((1u << kFrameInfoCount) - 1);
        } else if (selector == 72 && scalars.size() >= 3 && scalars[2] == kFrameInfoType) {  // frame info: on or off
          frame_info_enable(scalars[0] != 0);
        } else if (selector == 4 && scalar_out >= 1) {  // SwapBegin -> swap id
          static uint32_t swap_id = 0;
          oscal[0] = ++swap_id;
        } else if (selector == 5 && inband.size() >= 0xac) {  // SwapEnd(swap state)
          // The thread that gives the swaps renders the compositor's frames: the GPU's host
          // puts it under the frame's performance hint (gpu.h), once.
          static thread_local bool frame_thread = false;
          if (!frame_thread) {
            frame_thread = true;
            gpu::frame_thread(true);
          }
          if (log_on(Log::kMissing)) {
            // The whole state, as non-zero 32-bit words (to learn its layout).
            char line[1024];
            int n = 0;
            for (size_t o = 0; o + 4 <= inband.size() && n < 980; o += 4) {
              uint32_t v;
              memcpy(&v, inband.data() + o, 4);
              if (v) n += snprintf(line + n, sizeof line - n, "%zx:%x ", o, v);
            }
            logf("  SwapEnd state: %s", line);
          }
          // The state IOMobileFramebuffer.framework builds between SwapBegin and SwapEnd:
          // the swap id at 0x98, then the IOSurface id of each of the 4 layers.
          // Where it names events (its 5 slots of them: the value to wait for at 0x50 and
          // the value to signal at 0x78, 8 bytes each; the two events' ports at 0x2a8 and
          // 0x2bc, 4 bytes each), the swap is shown once those it waits on are there.
          // On macOS 27.3 (sz >= 0x830), swap id / layer ids / rects / active_mask / event ports
          // are shifted by +0x40 relative to 27.2.1 (sz < 0x830).
          const size_t delta = (inband.size() >= 0x830) ? 0x40 : 0;
          // Before them the swap's timestamps, 8 bytes each from 0, as the framework's
          // IOMobileFramebufferSwapSetTimestamps leaves them by their type (1 first): mach
          // continuous times. The first is the presentation time the compositor asks for
          // (measured in the 27.2.1 layout; none is taken from the shifted one).
          uint32_t ids[5];
          memcpy(ids, inband.data() + 0x98 + delta, sizeof ids);
          uint64_t stamps[7];
          memcpy(stamps, inband.data(), sizeof stamps);
          if (log_on(Log::kFrames)) {
            const long long now = static_cast<long long>(commpage::absolute_time());
            char line[200];
            int n = 0;
            for (uint64_t t : stamps)
              n += snprintf(line + n, sizeof line - n, " %lld",
                            t ? (static_cast<long long>(t) - now) * 1000000 / static_cast<long long>(commpage::kFrequency) : 0);
            logf("frame info: swap %u given with timestamps (us from now):%s", ids[0], line);
          }
          const bool mac = identity::mac();
          constexpr uint32_t kCursorLayer = 1u << 1;
          uint32_t active_mask = 0;
          if (mac && inband.size() >= 0x150 + delta) {
            memcpy(&active_mask, inband.data() + 0x14c + delta, sizeof active_mask);
          }
          // A cursor-only update can still name the previous desktop surface. Leave it
          // on screen instead of submitting another present for it. Keep the existing
          // surface selection for other masks, including requests without a mask.
          const bool cursor_only = active_mask == kCursorLayer;
          Swap swap;
          swap.id = ids[0];
          swap.requested = delta ? 0 : stamps[0];
          for (int l = 1; !cursor_only && l <= 4 && !swap.surface; ++l) {
            if (!ids[l]) continue;
            if (mac && l == 2) continue;
            if (l > 1) {
              // Skip small overlay/cursor layers so they do not replace the primary scanout surface.
              iosurface::Props lay;
              void* base = nullptr;
              if (!iosurface::hold(ids[l], &lay, &base)) continue;
              const bool full = lay.width >= kPanelWidth / 2 && lay.height >= kPanelHeight / 2;
              if (!full && !said_before(0xC0500000ull | (static_cast<uint64_t>(l) << 16) | lay.width)) {
                logf("iokit: SwapEnd skipped overlay layer %d surf=%u (%lux%lu bpr=%lu)",
                     l, ids[l], (unsigned long)lay.width, (unsigned long)lay.height,
                     (unsigned long)lay.bytes_per_row);
              }
              iosurface::unhold(ids[l]);
              if (!full) continue;
            }
            swap.surface = ids[l];
          }
          // Each layer's rectangles: the part of its surface shown at 0xac and where on the
          // panel at 0x10c, 16 bytes a layer (x, y, width, height).
          if (!cursor_only && inband.size() >= 0x14c + delta)
            for (int l = 0; l < 4; ++l) {
              if (!ids[l + 1]) continue;
              if (mac && l == 1) continue;
              SwapLayer layer{ids[l + 1], {}, {}, nullptr, false};
              memcpy(layer.src, inband.data() + 0xac + delta + 0x10 * l, 16);
              memcpy(layer.dst, inband.data() + 0x10c + delta + 0x10 * l, 16);
              iosurface::Props lp;
              void* base;
              const uint32_t id = layer.surface;
              if (iosurface::hold(id, &lp, &base)) {
                layer.held = std::shared_ptr<void>(base, [id](void*) { iosurface::unhold(id); });
                layer.ycbcr = lp.plane_count != 0 && scaler::knows(lp);
                layer.presentable = valid_picture_layout(lp);
              }
              swap.layers.push_back(layer);
            }
          if (inband.size() >= 0x2d0 + delta) {
            for (int slot = 0; slot < 5; ++slot) {
              uint32_t ports[2];
              uint64_t values[2];
              memcpy(&ports[0], inband.data() + 0x2a8 + delta + 4 * slot, 4);
              memcpy(&ports[1], inband.data() + 0x2bc + delta + 4 * slot, 4);
              memcpy(&values[0], inband.data() + 0x50 + 8 * slot, 8);
              memcpy(&values[1], inband.data() + 0x78 + 8 * slot, 8);
              if (uint64_t name = swap_event_name(ports[0])) swap.waits.push_back({name, values[0]});
              if (uint64_t name = swap_event_name(ports[1])) swap.signals.push_back({name, values[1]});
            }
          }
          if (active_mask & kCursorLayer) update_cursor_layer(inband, ids[2]);
          if (!mac || swap.surface || Composer::composes(swap) || !swap.waits.empty() || !swap.signals.empty()) {
            swap_end(std::move(swap));
          }
        }
      } else if (conforms(g_nodes[cn.node], "AppleSMC")) {
        // AppleSMCClient: 0 open, 1 close, 2 a command in libSMC's parameter block (0xa8
        // bytes: the command at 0x2a, its index at 0x2c, the SMC's result at 0x28). An SMC
        // without keys: listing them by index ends at once (kSMCKeyIndexRangeError), and
        // every other command names a key it does not have (kSMCKeyNotFound).
        constexpr size_t kBlock = 0xa8, kResult = 0x28, kCommand = 0x2a;
        constexpr uint8_t kGetKeyFromIndex = 8, kKeyNotFound = 0x84, kKeyIndexRangeError = 0xb8;
        if (selector > 2) { out.ret = kIOReturnUnsupported; return true; }
        if (selector == 2) {
          if (inband.size() < kBlock || inband_out < kBlock) { out.ret = kIOReturnBadArgument; return true; }
          inband_out = kBlock;  // the reply is the block, whatever room the caller gave
          memcpy(obytes.data(), inband.data(), kBlock);
          const uint8_t command = static_cast<uint8_t>(inband[kCommand]);
          obytes[kResult] = command == kGetKeyFromIndex ? kKeyIndexRangeError : kKeyNotFound;
        }
      } else if (cls == "AppleKeyStore" && selector == 7 && scalar_out >= 1) {
        // aks_get_lock_state(handle) -> keybag state bits: locked 1, no passcode set 2,
        // has been unlocked since boot 4. A phone without a passcode: its keybag is open
        // from boot on (what waits for "first unlock" goes ahead).
        oscal[0] = 2 | 4;
      } else if (cls == "AppleKeyStore" && selector == 10) {
        // aks_wrap_key(handle, class, [flags]; inband=key) -> wrapped key, class.
        const int32_t handle = !scalars.empty() ? static_cast<int32_t>(scalars[0]) : 0;
        const uint32_t cls_id = scalars.size() > 1 ? static_cast<uint32_t>(scalars[1]) : 0;
        std::vector<uint8_t> wrapped;
        const int32_t r = aks::wrap_key(handle, cls_id,
                                        reinterpret_cast<const uint8_t*>(inband.data()),
                                        inband.size(), wrapped);
        if (r) { out.ret = r; return true; }
        if (inband_out < wrapped.size()) { out.ret = kIOReturnNoSpace; return true; }
        inband_out = static_cast<uint32_t>(wrapped.size());
        obytes.assign(wrapped.begin(), wrapped.end());
        if (scalar_out >= 1) oscal[0] = cls_id;
      } else if (cls == "AppleKeyStore" && selector == 11) {
        // aks_unwrap_key(handle, class; inband=wrapped) -> key
        const int32_t handle = !scalars.empty() ? static_cast<int32_t>(scalars[0]) : 0;
        const uint32_t cls_wanted = scalars.size() > 1 ? static_cast<uint32_t>(scalars[1]) : 0;
        std::vector<uint8_t> plain;
        const int32_t r = aks::unwrap_key(handle, cls_wanted,
                                          reinterpret_cast<const uint8_t*>(inband.data()),
                                          inband.size(), plain);
        if (r) { out.ret = r; return true; }
        if (inband_out < plain.size()) { out.ret = kIOReturnNoSpace; return true; }
        inband_out = static_cast<uint32_t>(plain.size());
        obytes.assign(plain.begin(), plain.end());
        aks::crypto::secure_zero(plain.data(), plain.size());
      } else if (cls == "AppleKeyStore" && (selector == 17 || selector == 35)) {
        // selector 35 (aks_get_extended_device_state) is read by SpringBoard's MobileKeyBag
        // (-[SBFMobileKeyBag _queue_aksDeviceState]) with the same parser as 17; zeros parse as
        // sls 0, which SpringBoard takes for a device with a passcode, and cancelling Settings >
        // General > Shut Down then shows the passcode keypad.
        // aks_get_device_state(handle) returns a DER SET of key/value SEQUENCEs.
        // MobileKeyBag reads the integer "sls" as the device lock state. On a device
        // without a passcode that state is 3 (disabled), distinct from selector 7's flags.
        constexpr uint8_t state[] = {0x31, 10, 0x30, 8, 0x0c, 3, 's', 'l', 's', 0x02, 1, 3};
        if (scalars.size() != 1 || !inband.empty() || scalar_out != 0) {
          out.ret = kIOReturnBadArgument;
          return true;
        }
        if (inband_out < sizeof state) { out.ret = kIOReturnNoSpace; return true; }
        inband_out = sizeof state;
        memcpy(obytes.data(), state, sizeof state);
      } else if (cls == "AppleKeyStore" && selector == 43) {
        // aks_ref_key_* multiplexer: scalar[0] is the keybag handle, input struct is a DER
        // dictionary with operation "o", output struct (often 32 KiB OOL) is DER-encoded.
        if (async) {
          out.ret = kIOReturnUnsupported;
          return true;
        }
        if (scalars.size() != 1 || inband.empty() || scalar_out != 0) {
          out.ret = kIOReturnBadArgument;
          return true;
        }
        std::vector<uint8_t> resp;
        int32_t r = aks::ref_key_method(static_cast<int32_t>(scalars[0]),
                                        reinterpret_cast<const uint8_t*>(inband.data()), inband.size(), resp);
        if (r) {
          ILOG(kMissing, "AppleKeyStore ref_key -> %#x (in %zu)", r, inband.size());
          out.ret = r;
          return true;
        }
        if (ool_out) {
          if (!ool_addr) {
            out.ret = kIOReturnBadArgument;
            return true;
          }
          if (resp.size() > ool_out) {
            out.ret = kIOReturnNoSpace;
            return true;
          }
          if (!resp.empty() && !trap::copy_out(ool_addr, resp.data(), resp.size())) {
            out.ret = kIOReturnBadArgument;
            return true;
          }
          ool_written = resp.size();
          inband_out = 0;
        } else {
          if (resp.size() > inband_out) {
            out.ret = kIOReturnNoSpace;
            return true;
          }
          obytes.assign(resp.begin(), resp.end());
          inband_out = static_cast<uint32_t>(resp.size());
        }
      } else if (cls == "IOPMrootDomain" && selector == 17 && scalar_out >= 1) {
        // kPMRequestIdleSleepRevert -> bool (1 = awake / revert succeeded).
        // powerd calls this in IOPMAssertionDeclareSystemActivityWithProperties;
        // returning 0 makes powerd report systemState=1 (sleeping), causing
        // SWSystemActivityAssertion (BKBootUIPresenter, BacklightServices) to
        // hang waiting for the next wake instead of activating immediately.
        oscal[0] = 1;
      } else if (conforms(g_nodes[cn.node], "IOHIDEventService")) {
        // IOHIDEventServiceUserClient: 0 open(options), 1 close, 2 copyEvent(type, options;
        // the matching event) -> the event. Only the telephony device answers copyEvent,
        // with the ring/silent switch's position. 3 sets an element (page, usage, value).
        int slot = g_nodes[cn.node].keyboard;
        if (selector == 3 && slot >= 0 && scalars.size() == 3 && scalars[0] == 8 && scalars[1] >= 1 && scalars[1] <= 3) {
          std::lock_guard<std::mutex> hold(g_hid_lock);
          if (current_input(g_nodes[cn.node], cn.generation)) {
            uint32_t bit = 1u << (scalars[1] - 1);
            auto& k = g_keyboards[slot];
            k.leds = scalars[2] ? k.leds | bit : k.leds & ~bit;
            hostlink::keyboard_leds(slot, k.source, k.leds);
          }
        } else if (selector == 3 && g_nodes[cn.node].gamepad >= 0 && scalars.size() == 3 &&
            scalars[0] == 8 && scalars[1] >= 0x4f && scalars[1] <= 0x52) {
          // A late command from a terminated client must not identify its replacement.
          std::lock_guard<std::mutex> hold(g_hid_lock);
          if (current_input(g_nodes[cn.node], cn.generation)) {
            uint32_t bit = 1u << (scalars[1] - 0x4f);
            hostlink::player_light(g_nodes[cn.node].gamepad, bit, scalars[2] ? bit : 0);
          }
        } else if (selector == 2) {
          const auto& n = g_nodes[cn.node].props;
          const Value* page = n.get("PrimaryUsagePage");
          const Value* usage = n.get("PrimaryUsage");
          if (page && page->num == kUsagePageSensor && usage && usage->num == kUsageDeviceOrientation &&
              !scalars.empty() && scalars[0] == 10) {
            struct {
              HidEventHeader h;
              HidOrientationEventData e;
            } __attribute__((packed)) oq{};
            oq.h.timestamp = commpage::absolute_time();
            oq.h.sender = g_nodes[cn.node].id;
            oq.h.options = kHidOptAbsolute;
            oq.h.event_count = 1;
            oq.e.size = sizeof oq.e;
            oq.e.type = 10;  // kIOHIDEventTypeOrientation
            oq.e.orientation_type = 1;
            uint32_t cur_orient = g_buttons ? g_buttons->orientation.load(std::memory_order_acquire) : 1;
            if (cur_orient < 1 || cur_orient > 6) cur_orient = 1;
            oq.e.usage = 100 + cur_orient;
            if (ool_addr && ool_out) {
              if (ool_out < sizeof oq || !vm::range_in_guest(ool_addr, sizeof oq)) { out.ret = kIOReturnBadArgument; return true; }
              memcpy(reinterpret_cast<void*>(ool_addr), &oq, sizeof oq);
              ool_written = sizeof oq;
              inband_out = 0;
            } else {
              if (inband_out < sizeof oq) { out.ret = kIOReturnBadArgument; return true; }
              inband_out = sizeof oq;
              memcpy(obytes.data(), &oq, sizeof oq);
            }
          } else {
            struct {
              HidEventHeader h;
              HidKeyboardEventData e;
            } __attribute__((packed)) q{};
            HidKeyboardEventData match{};
            if (inband.size() >= sizeof q) memcpy(&match, inband.data() + sizeof q.h, sizeof match);
            if (!page || page->num != kUsagePageTelephony || !usage || usage->num != kUsageTelephonyPhone ||
                scalars.empty() || scalars[0] != 3 || match.usage_page != kUsagePageTelephony ||
                match.usage != kUsageRinger) {
              out.ret = kIOReturnUnsupported;
              return true;
            }
            q.h.timestamp = commpage::absolute_time();
            q.h.sender = g_nodes[cn.node].id;
            q.h.options = kHidOptAbsolute;
            q.h.event_count = 1;
            q.e.size = sizeof q.e;
            q.e.type = 3;  // keyboard
            q.e.options = kHidOptAbsolute;
            q.e.usage_page = kUsagePageTelephony;
            q.e.usage = kUsageRinger;
            {
              std::lock_guard<std::mutex> hold(g_hid_lock);
              q.e.down = g_ringer_on;
            }
            if (ool_addr && ool_out) {
              if (ool_out < sizeof q || !vm::range_in_guest(ool_addr, sizeof q)) { out.ret = kIOReturnBadArgument; return true; }
              memcpy(reinterpret_cast<void*>(ool_addr), &q, sizeof q);
              ool_written = sizeof q;
              inband_out = 0;
            } else {
              if (inband_out < sizeof q) { out.ret = kIOReturnBadArgument; return true; }
              inband_out = sizeof q;
              memcpy(obytes.data(), &q, sizeof q);
            }
          }
        } else if (selector > 1) {
          out.ret = kIOReturnUnsupported;
          return true;
        }
      } else if (cls == "AppleCredentialManager") {
        // ACMKernelControl's one method: a command ('DRCS' magic, command id at +4, version
        // 2 at +7, payload from +8) in, its answer out.
        // The command's id only: what follows it can carry a credential.
        ILOG(kMissing, "ACM command %#x, selector %u: %zu bytes in, %u out",
             inband.size() > 4 ? static_cast<uint8_t>(inband[4]) : 0, selector, inband.size(), inband_out);
        if (selector == 2 && scalar_out >= 1) {
          // The library's read of the kext's log level (updateLogLevelFromKext): 0.
          oscal[0] = 0;
        } else if (selector == 0 && inband.size() >= 8 && !memcmp(inband.data(), "DRCS", 4) &&
                   (static_cast<uint8_t>(inband[4]) == 0x24 || static_cast<uint8_t>(inband[4]) == 0x34)) {
          // ACMContextCreate (0x24; 0x34 with the flags): a 21-byte answer, as the library
          // reads it: the new context's 16-byte identifier, a flag byte, and 4 bytes it keeps
          // in the context. Identifiers are only names: the kext's contexts hold no secret
          // here (no passcode is set, and nothing is verified against one).
          if (inband_out < 21) { out.ret = kIOReturnBadArgument; return true; }
          inband_out = 21;
          obytes.assign(21, 0);
          if (getrandom(obytes.data(), 16, 0) != 16) { out.ret = kIOReturnNoResources; return true; }
        } else if (selector == 0 && inband.size() >= 8 && !memcmp(inband.data(), "DRCS", 4)) {
          // The commands of the client library (ACMLib's LibCall_*, by the id at +4; the
          // library's own code says which reply it reads). No passcode is set, so no
          // credential is held and no variable has a value.
          //   0x02 ContextDelete(id), 0x05 ContextAddCredentialWithScope, 0x06 and 0x09
          //   RemoveCredentialsBy..., no output: done;
          //   0x19 GetEnvironmentVariable(id u32) -> kIOReturnNotFound for absent macOS
          //   preboot/SmartCard variables (acm.h), otherwise 4 bytes, 0;
          //   0x29 ContextGetData(id, type, ...) -> the data, raw: 4 bytes, 0;
          //   0x33 SEPControl -> a length (u32) and that many bytes (below);
          //   0x13 ContextGetExternalForm(id), no output: the external form is the
          //   identifier itself, which the library copies once the call succeeds;
          //   0x03 ContextVerifyPolicy(id, policy, ...) -> whether it is satisfied (u32)
          //   and the requirement that would satisfy it (acm.h).
          switch (static_cast<uint8_t>(inband[4])) {
            case 0x02: case 0x05: case 0x06: case 0x09: case 0x13:
              inband_out = 0;
              break;
            case 0x19:
              if (acm::absent_env_variable(inband.data(), inband.size())) {
                out.ret = kIOReturnNotFound;
                return true;
              }
              [[fallthrough]];
            case 0x29:
              if (inband_out < 4) { out.ret = kIOReturnNoSpace; return true; }
              inband_out = 4;
              obytes.assign(4, 0);
              break;
            case 0x03: {
              if (!acm::device_owner_policy(inband.data(), inband.size())) {
                out.ret = kIOReturnUnsupported;
                return true;
              }
              if (inband_out < sizeof acm::kUnsatisfiedPasscode) { out.ret = kIOReturnNoSpace; return true; }
              inband_out = sizeof acm::kUnsatisfiedPasscode;
              obytes.assign(inband_out, 0);
              memcpy(obytes.data(), acm::kUnsatisfiedPasscode, inband_out);
              break;
            }
            case 0x33: {
              // SEPControl (acm.h): a length (u32) and that many bytes, all zero.
              uint32_t length = 0;
              if (!acm::sep_control(inband.data(), inband.size(), length)) {
                out.ret = kIOReturnBadArgument;
                return true;
              }
              if (inband_out < 4 + length) { out.ret = kIOReturnNoSpace; return true; }
              inband_out = 4 + length;
              obytes.assign(inband_out, 0);
              memcpy(obytes.data(), &length, 4);
              break;
            }
            default:
              out.ret = kIOReturnUnsupported;
              return true;
          }
        } else {
          out.ret = kIOReturnUnsupported;
          return true;
        }
      } else if (!accepting(cls)) {
        out.ret = kIOReturnUnsupported;
        return true;
      }
      method_reply(obytes.data(), inband_out, oscal);
      return true;
    }
    default:
      ILOG(kMissing, "IOKit routine %u on kobject %d", rq.id, static_cast<int>(kind));
      return false;
  }
  (void)kIOReturnUnsupported;
  (void)kIOReturnNoDevice;
}

void set_serial(const char* serial) {
  Hold hold(g_load_lock);
  if (!serial || !serial[0]) {
    g_serial_override[0] = '\0';
  } else {
    snprintf(g_serial_override, sizeof g_serial_override, "%s", serial);
  }
  if (g_loaded.load(std::memory_order_acquire)) configure_platform();
}

void init() { g_latest_motion = shm::make<LatestMotion>(); }

}  // namespace idroid::iokit
