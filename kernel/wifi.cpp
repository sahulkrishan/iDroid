// SPDX-License-Identifier: GPL-3.0-or-later

// Clean-room host Wi-Fi bridge for en0:
// - Stores Android's live Wi-Fi snapshot in the shared memory arena.
// - Answers Apple80211 (SIOCGA80211 / SIOCSA80211) ioctls.
// - Delivers Darwin PF_SYSTEM (KEV_IEEE80211_CLASS / KEV_NETWORK_CLASS) events.
//
// Darwin ABI struct layouts and ioctl numbers follow XNU headers (sys/sockio.h,
// net/if.h, sys/kern_event.h) and observed iOS 27.2.1 (24B156) wifid/configd calls.
#include "wifi.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <new>
#include <vector>

#include "darwin.h"
#include "log.h"
#include "shm.h"
#include "signals.h"
#include "vm.h"

namespace idroid::wifi {
namespace {

namespace d = idroid::darwin;
using trap::Sys;

template <typename T>
T* gp(uint64_t addr) { return reinterpret_cast<T*>(addr); }

// ---- Darwin kernel event constants (sys/kern_event.h, net/if_var.h, netinet/in_var.h) ----

constexpr uint32_t kKevVendorApple = 1;
constexpr uint32_t kKevClassNetwork = 1;
constexpr uint32_t kKevClassIeee80211 = 6;
constexpr uint32_t kKevSubclassInet = 1;
constexpr uint32_t kKevSubclassDl = 2;
constexpr uint32_t kKevSubclass80211 = 1;

constexpr uint32_t kKevInetNewAddr = 1;
constexpr uint32_t kKevInetAddrDeleted = 3;

constexpr uint32_t kKevDlLinkOff = 12;
constexpr uint32_t kKevDlLinkOn = 13;

// Apple80211 event codes (KEV_IEEE80211_CLASS, subclass 1).
constexpr uint32_t kEvtPowerChanged = 1;
constexpr uint32_t kEvtSsidChanged = 2;
constexpr uint32_t kEvtBssidChanged = 3;
constexpr uint32_t kEvtLinkChanged = 4;
constexpr uint32_t kEvtAssocDone = 9;
constexpr uint32_t kEvtScanDone = 10;

// Apple80211 channel flags.
constexpr uint32_t kChanFlag20MHz = 0x0002;
constexpr uint32_t kChanFlag2GHz = 0x0008;
constexpr uint32_t kChanFlag5GHz = 0x0010;
constexpr uint32_t kChanFlagActive = 0x0080;
constexpr uint32_t kChanFlag80MHz = 0x0400;

struct KevHeader {
  uint32_t total_size;
  uint32_t vendor_code;
  uint32_t kev_class;
  uint32_t kev_subclass;
  uint32_t id;
  uint32_t event_code;
};
static_assert(sizeof(KevHeader) == 24);

// KEV_NETWORK_CLASS carries interface name ("en") and unit (0) separately; configd joins them.
struct NetEventData {
  uint32_t if_family;
  uint32_t if_unit;
  char if_name[16];
};
static_assert(sizeof(NetEventData) == 24);

// KEV_INET_SUBCLASS (struct kev_in_data): net..subnetmask in host order, addr/broadcast in network order.
struct InetEventData {
  uint32_t if_family;
  uint32_t if_unit;
  char if_name[16];
  uint32_t addr;
  uint32_t net;
  uint32_t netmask;
  uint32_t subnet;
  uint32_t subnetmask;
  uint32_t broadcast;
  uint32_t dst;
};
static_assert(sizeof(InetEventData) == 52);

struct LinkChangedData {
  uint8_t down;
  uint8_t pad0[3];
  int32_t rssi;
  uint16_t snr;
  uint16_t noise;
  uint8_t pad1[4];
  uint8_t involuntary;
  uint8_t pad2[3];
  uint32_t reason;
  uint32_t subreason;
  uint8_t pad3[4];
};
static_assert(sizeof(LinkChangedData) == 32);

struct A80211Req {
  char if_name[16];
  int32_t req_type;
  int32_t req_val;
  uint32_t req_len;
  uint64_t req_data;
};
static_assert(sizeof(A80211Req) == 40);

struct A80211Channel {
  uint32_t version;
  uint32_t channel;
  uint32_t flags;
};
static_assert(sizeof(A80211Channel) == 12);

// Shared arena state across all guest processes.
// Sized to hold 16-byte interface name + 0x21c-byte ASSOC_DONE payload (556 bytes).
constexpr size_t kMaxEventData = 600;
constexpr size_t kEventRingSize = 32;
constexpr size_t kCmdRingSize = 16;
constexpr size_t kMaxScanChannels = 64;

struct SharedEvent {
  uint32_t seq;
  uint32_t kev_class;
  uint32_t kev_subclass;
  uint32_t event_code;
  uint32_t data_len;
  uint8_t data[kMaxEventData];
};

struct Shared {
  shm::Lock lock;
  std::atomic<uint32_t> generation{0};
  std::atomic<uint32_t> event_seq{0};
  std::atomic<uint32_t> cmd_seq{0};
  std::atomic<uint32_t> cmd_wake_gen{0};
  bool enabled = false;
  bool client_connected = false;
  bool has_report = false;
  Report report{};
  uint32_t effective_ipv4_addr = 0;
  uint32_t effective_ipv4_mask = 0;
  uint64_t last_scan_cmd_ms = 0;
  bool has_latest_scans = false;
  uint32_t latest_scan_seq = 0;
  uint32_t latest_scan_count = 0;
  ScanEntry latest_scans[kMaxScanResults]{};
  bool has_active_scans = false;
  bool scan_enumerating = false;
  uint32_t active_scan_count = 0;
  uint32_t scan_index = 0;
  uint32_t scan_channel_count = 0;
  uint32_t scan_channels[kMaxScanChannels]{};
  ScanEntry active_scans[kMaxScanResults]{};
  Command cmds[kCmdRingSize]{};
  SharedEvent events[kEventRingSize]{};
};

Shared* g_shared = nullptr;

// Per-process PF_SYSTEM SYSPROTO_EVENT sockets.
struct KevSocket {
  int guest_fd;
  int write_fd;
  uint32_t vendor;
  uint32_t kev_class;
  uint32_t kev_subclass;
  bool filtered;
};

std::mutex g_kev_lock;
std::vector<KevSocket> g_kev_sockets;
bool g_kev_watching = false;
uint32_t g_kev_id_counter = 1;

uint32_t freq_to_channel(uint32_t freq) {
  if (freq == 2484) return 14;
  if (freq >= 2412 && freq <= 2472) return (freq - 2407) / 5;
  if (freq >= 5180 && freq <= 5885) return (freq - 5000) / 5;
  if (freq >= 5955 && freq <= 7115) return (freq - 5950) / 5;
  return 36;
}

A80211Channel make_channel(uint32_t freq) {
  A80211Channel ch{};
  ch.version = 1;
  ch.channel = freq_to_channel(freq);
  if (freq >= 2400 && freq < 3000)
    ch.flags = kChanFlag2GHz | kChanFlag20MHz | kChanFlagActive;
  else
    ch.flags = kChanFlag5GHz | kChanFlag80MHz | kChanFlagActive;
  return ch;
}

bool give_guest(const A80211Req& req, const void* src, size_t n) {
  if (!req.req_data || req.req_len == 0) return true;
  size_t copy = std::min<size_t>(req.req_len, n);
  if (!vm::range_in_guest(req.req_data, req.req_len)) return false;
  memset(gp<void>(req.req_data), 0, req.req_len);
  memcpy(gp<void>(req.req_data), src, copy);
  return true;
}

Report default_fallback_report() {
  Report r{};
  r.powered = 1;
  r.associated = 0;
  r.rssi = -55;
  r.frequency = 5180;
  r.link_speed = 866;
  static constexpr char kDefaultSsid[] = "Android Wi-Fi";
  r.ssid_len = sizeof(kDefaultSsid) - 1;
  memcpy(r.ssid, kDefaultSsid, r.ssid_len);
  static constexpr uint8_t kDefaultBssid[6] = {0x02, 0xd2, 0x7a, 0x00, 0x00, 0x02};
  memcpy(r.bssid, kDefaultBssid, 6);
  return r;
}

Report effective_report_locked() {
  if (!g_shared->has_report) return default_fallback_report();
  return g_shared->report;
}

uint32_t enqueue_command_locked(CommandOp op, uint32_t arg = 0) {
  uint32_t seq = g_shared->cmd_seq.load(std::memory_order_relaxed) + 1;
  if (seq == 0) seq = 1;
  Command& slot = g_shared->cmds[seq % kCmdRingSize];
  memset(&slot, 0, sizeof slot);
  slot.magic = kCommandMagic;
  slot.seq = seq;
  slot.op = op;
  slot.arg = arg;
  g_shared->cmd_seq.store(seq, std::memory_order_release);
  g_shared->cmd_wake_gen.fetch_add(1, std::memory_order_release);
  return seq;
}

void push_shared_event_locked(uint32_t kev_class, uint32_t kev_subclass, uint32_t code,
                              const void* payload, uint32_t payload_len) {
  uint32_t seq = g_shared->event_seq.load(std::memory_order_relaxed) + 1;
  SharedEvent& slot = g_shared->events[seq % kEventRingSize];
  slot.seq = seq;
  slot.kev_class = kev_class;
  slot.kev_subclass = kev_subclass;
  slot.event_code = code;
  slot.data_len = std::min<uint32_t>(payload_len, sizeof slot.data);
  if (slot.data_len && payload) memcpy(slot.data, payload, slot.data_len);
  g_shared->event_seq.store(seq, std::memory_order_release);
}

void push_80211_event_locked(uint32_t code, const void* extra = nullptr, uint32_t extra_len = 0) {
  uint8_t buf[kMaxEventData] = {};
  memcpy(buf, "en0", 4);
  uint32_t n = 16;
  if (extra && extra_len) {
    uint32_t copy = std::min<uint32_t>(extra_len, sizeof(buf) - n);
    memcpy(buf + n, extra, copy);
    n += copy;
  }
  push_shared_event_locked(kKevClassIeee80211, kKevSubclass80211, code, buf, n);
}

// ASSOC_DONE (event 9): 0x21c-byte payload after 16-byte "en0" name; result at 0x214, given flag at 0x218.
void push_assoc_done_locked(int32_t result) {
  uint8_t b[0x21c] = {};
  const uint32_t given = 1;
  memcpy(b + 0x214, &result, 4);
  memcpy(b + 0x218, &given, 4);
  push_80211_event_locked(kEvtAssocDone, b, sizeof b);
}

void push_dl_event_locked(uint32_t code) {
  NetEventData d{};
  d.if_family = 2;  // IFNET_FAMILY_ETHERNET
  d.if_unit = 0;
  memcpy(d.if_name, "en", 3);
  push_shared_event_locked(kKevClassNetwork, kKevSubclassDl, code, &d, sizeof d);
}

void push_inet_event_locked(uint32_t code, uint32_t addr, uint32_t mask) {
  if (!addr) return;
  const uint32_t m = mask ? mask : htonl(0xffffff00u);
  const uint32_t a_h = ntohl(addr);
  const uint32_t m_h = ntohl(m);
  InetEventData d{};
  d.if_family = 2;
  d.if_unit = 0;
  memcpy(d.if_name, "en", 3);
  d.addr = addr;
  d.net = a_h & m_h;
  d.netmask = m_h;
  d.subnet = a_h & m_h;
  d.subnetmask = m_h;
  d.broadcast = addr | ~m;
  d.dst = 0;
  push_shared_event_locked(kKevClassNetwork, kKevSubclassInet, code, &d, sizeof d);
}

void deliver_event_to_local_sockets(const SharedEvent& ev) {
  uint8_t pkt[sizeof(KevHeader) + sizeof(ev.data)] = {};
  KevHeader hdr{};
  hdr.total_size = sizeof(KevHeader) + ev.data_len;
  hdr.vendor_code = kKevVendorApple;
  hdr.kev_class = ev.kev_class;
  hdr.kev_subclass = ev.kev_subclass;
  hdr.id = g_kev_id_counter++;
  hdr.event_code = ev.event_code;
  memcpy(pkt, &hdr, sizeof hdr);
  if (ev.data_len) memcpy(pkt + sizeof hdr, ev.data, ev.data_len);

  std::lock_guard<std::mutex> hold(g_kev_lock);
  for (const auto& s : g_kev_sockets) {
    if (!s.filtered) continue;
    if (s.vendor != 0 && s.vendor != hdr.vendor_code) continue;
    if (s.kev_class != 0 && s.kev_class != hdr.kev_class) continue;
    if (s.kev_subclass != 0 && s.kev_subclass != hdr.kev_subclass) continue;
    send(s.write_fd, pkt, hdr.total_size, MSG_DONTWAIT | MSG_NOSIGNAL);
  }
}

void* kev_watch_main(void* arg) {
  uint32_t seen = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(arg));
  while (true) {
    shm::wait(&g_shared->event_seq, seen, -1);
    uint32_t now = g_shared->event_seq.load(std::memory_order_acquire);
    if (now == seen) continue;
    if (now - seen > kEventRingSize) seen = now - kEventRingSize;
    while (seen < now) {
      ++seen;
      SharedEvent copy{};
      {
        shm::Hold hold(g_shared->lock);
        copy = g_shared->events[seen % kEventRingSize];
      }
      if (copy.seq == seen) deliver_event_to_local_sockets(copy);
    }
  }
}

void ensure_kev_watcher_locked() {
  if (g_kev_watching || !g_shared) return;
  pthread_t t;
  uint32_t start = g_shared->event_seq.load(std::memory_order_acquire);
  if (create_host_thread(&t, nullptr, kev_watch_main,
                         reinterpret_cast<void*>(static_cast<uintptr_t>(start))) == 0) {
    pthread_detach(t);
    g_kev_watching = true;
  }
}

// Builds minimal IEEE 802.11 Information Elements (SSID + Supported Rates + optional RSN)
// when real ScanResult InformationElements are unavailable.
size_t build_ies(const uint8_t* ssid, uint8_t ssid_len, uint8_t security, uint8_t* dst, size_t cap) {
  size_t pos = 0;
  auto push_ie = [&](uint8_t id, const void* data, uint8_t len) {
    if (pos + 2 + len > cap) return;
    dst[pos++] = id;
    dst[pos++] = len;
    if (len) memcpy(dst + pos, data, len);
    pos += len;
  };
  uint8_t slen = std::min<uint8_t>(ssid_len, 32);
  push_ie(0, ssid, slen);
  static constexpr uint8_t kRates[] = {0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24};
  push_ie(1, kRates, sizeof kRates);
  static constexpr uint8_t kExtRates[] = {0x30, 0x48, 0x60, 0x6c};
  push_ie(50, kExtRates, sizeof kExtRates);
  if (security == kSecWpa2Psk || security == kSecWpa3Sae || security == kSecEap) {
    const uint8_t akm = (security == kSecWpa3Sae) ? 0x08 : (security == kSecEap ? 0x01 : 0x02);
    const uint8_t rsn_cap_lo = (security == kSecWpa3Sae) ? 0xc0 : 0x00;  // MFPC | MFPR for SAE
    const uint8_t rsn[] = {
        0x01, 0x00,              // version 1
        0x00, 0x0f, 0xac, 0x04,  // group cipher: CCMP
        0x01, 0x00,              // pairwise count: 1
        0x00, 0x0f, 0xac, 0x04,  // pairwise cipher: CCMP
        0x01, 0x00,              // AKM count: 1
        0x00, 0x0f, 0xac, akm,   // AKM: 802.1X (1), PSK (2), or SAE (8)
        rsn_cap_lo, 0x00,        // RSN capabilities
    };
    push_ie(48, rsn, sizeof rsn);
  }
  return pos;
}

bool raw_ies_contain_id(const uint8_t* ies, size_t len, uint8_t want_id) {
  size_t pos = 0;
  while (pos + 2 <= len) {
    uint8_t id = ies[pos];
    uint8_t elen = ies[pos + 1];
    if (pos + 2 + elen > len) break;
    if (id == want_id) return true;
    pos += 2 + elen;
  }
  return false;
}

// Copies validated raw 802.11 Information Elements into dst (prepending IE 0 SSID if absent).
size_t copy_raw_ies(const ScanEntry& e, uint8_t* dst, size_t cap) {
  const size_t src_len = std::min<size_t>(e.ie_len, sizeof e.ies);
  if (src_len == 0) return build_ies(e.ssid, e.ssid_len, e.security, dst, cap);

  size_t pos = 0;
  uint8_t slen = std::min<uint8_t>(e.ssid_len, 32);
  if (!raw_ies_contain_id(e.ies, src_len, 0) && pos + 2 + slen <= cap) {
    dst[pos++] = 0;
    dst[pos++] = slen;
    if (slen) memcpy(dst + pos, e.ssid, slen);
    pos += slen;
  }

  size_t in = 0;
  while (in + 2 <= src_len) {
    uint8_t elen = e.ies[in + 1];
    if (in + 2 + elen > src_len) break;
    if (pos + 2 + elen <= cap) {
      memcpy(dst + pos, e.ies + in, 2 + elen);
      pos += 2 + elen;
    }
    in += 2 + elen;
  }
  if (pos == 0) return build_ies(e.ssid, e.ssid_len, e.security, dst, cap);
  return pos;
}

// Fills apple80211_scan_result (iOS 27.2.1 2280-byte layout: elements_length at +0x8a,
// elements data starting at +0x8c).
Sys fill_scan_entry(const A80211Req& req, const ScanEntry& e) {
  if (!req.req_data || req.req_len < 0x90) return Sys::fail(d::EINVAL_);
  if (!vm::range_in_guest(req.req_data, req.req_len)) return Sys::fail(d::EFAULT_);

  std::vector<uint8_t> buf(req.req_len, 0);
  uint16_t caller_ie_room = 0;
  memcpy(&caller_ie_room, gp<uint8_t>(req.req_data) + 0x8a, 2);
  size_t max_ie = req.req_len > 0x8c ? std::min<size_t>(req.req_len - 0x8c, 1024) : 0;
  if (caller_ie_room > 0 && caller_ie_room < max_ie) max_ie = caller_ie_room;

  uint32_t ver = 1;
  A80211Channel ch = make_channel(e.frequency);
  uint16_t noise_known = 1;
  int16_t noise = -95;
  int16_t rssi = static_cast<int16_t>(std::clamp(e.rssi, -100, -20));
  int16_t snr = static_cast<int16_t>(std::max(0, rssi - noise));
  uint16_t beacon_iv = 100;
  // ESS | ShortPreamble | ShortSlot, plus Privacy (0x0010) only when protected.
  const bool protected_net = e.security >= kSecWep;
  uint16_t cap = e.capability ? e.capability : static_cast<uint16_t>(protected_net ? 0x0431 : 0x0421);
  if (protected_net) cap |= 0x0010;
  else cap &= static_cast<uint16_t>(~0x0010u);
  uint8_t rate_count = 12;
  static constexpr uint32_t kRates[12] = {1, 2, 5, 11, 6, 9, 12, 18, 24, 36, 48, 54};
  uint8_t slen = std::min<uint8_t>(e.ssid_len, 32);

  memcpy(buf.data() + 0x00, &ver, 4);
  memcpy(buf.data() + 0x04, &ch, sizeof ch);
  memcpy(buf.data() + 0x10, &noise_known, 2);
  memcpy(buf.data() + 0x12, &noise, 2);
  memcpy(buf.data() + 0x14, &snr, 2);
  memcpy(buf.data() + 0x16, &rssi, 2);
  memcpy(buf.data() + 0x18, &beacon_iv, 2);
  memcpy(buf.data() + 0x1a, &cap, 2);
  memcpy(buf.data() + 0x1c, e.bssid, 6);
  buf[0x22] = rate_count;
  memcpy(buf.data() + 0x24, kRates, sizeof kRates);
  buf[0x60] = slen;
  if (slen) memcpy(buf.data() + 0x61, e.ssid, slen);
  // age_ms = 0 at 0x84, flags = 0 at 0x88
  size_t ie_len = max_ie ? copy_raw_ies(e, buf.data() + 0x8c, max_ie) : 0;
  uint16_t ie_len16 = static_cast<uint16_t>(ie_len);
  memcpy(buf.data() + 0x8a, &ie_len16, 2);

  memcpy(gp<void>(req.req_data), buf.data(), buf.size());
  return Sys::ok();
}

Sys fill_scan_result_from_report(const A80211Req& req, const Report& r) {
  ScanEntry e{};
  e.rssi = r.rssi;
  e.frequency = r.frequency;
  e.security = r.security;
  e.ssid_len = static_cast<uint8_t>(std::min<uint32_t>(r.ssid_len, 32));
  if (e.ssid_len) memcpy(e.ssid, r.ssid, e.ssid_len);
  memcpy(e.bssid, r.bssid, 6);
  // Look up matching AP in latest scan table to preserve real beacon IEs on CURRENT_NETWORK (103).
  // Prefer an exact BSSID match across the whole table; only fall back to an unambiguous SSID
  // match when the associated BSSID is all-zero (unknown).
  if (g_shared) {
    shm::Hold hold(g_shared->lock);
    if (g_shared->has_latest_scans) {
      static constexpr uint8_t kZeroBssid[6] = {};
      const bool have_bssid = memcmp(r.bssid, kZeroBssid, 6) != 0;
      const ScanEntry* matched = nullptr;
      if (have_bssid) {
        for (uint32_t i = 0; i < g_shared->latest_scan_count; ++i) {
          const ScanEntry& cand = g_shared->latest_scans[i];
          if (memcmp(cand.bssid, r.bssid, 6) == 0 && cand.ie_len > 0) {
            matched = &cand;
            break;
          }
        }
      } else if (e.ssid_len > 0) {
        int ssid_matches = 0;
        for (uint32_t i = 0; i < g_shared->latest_scan_count; ++i) {
          const ScanEntry& cand = g_shared->latest_scans[i];
          if (cand.ssid_len == e.ssid_len && memcmp(cand.ssid, e.ssid, e.ssid_len) == 0 &&
              cand.ie_len > 0) {
            matched = &cand;
            if (++ssid_matches > 1) {
              matched = nullptr;
              break;
            }
          }
        }
      }
      if (matched) {
        e.capability = matched->capability;
        e.ie_len = matched->ie_len;
        memcpy(e.ies, matched->ies, std::min<size_t>(matched->ie_len, sizeof e.ies));
      }
    }
  }
  return fill_scan_entry(req, e);
}

static constexpr uint16_t kSupportedFreqs[] = {
    2412, 2417, 2422, 2427, 2432, 2437, 2442, 2447, 2452, 2457, 2462, 2467, 2472,
    5180, 5200, 5220, 5240, 5260, 5280, 5300, 5320,
    5500, 5520, 5540, 5560, 5580, 5600, 5620, 5640, 5660, 5680, 5700,
    5745, 5765, 5785, 5805, 5825,
};
constexpr size_t kNumSupportedFreqs = sizeof(kSupportedFreqs) / sizeof(kSupportedFreqs[0]);

bool channel_matches_scan_locked(uint32_t ch) {
  if (g_shared->scan_channel_count == 0) return true;
  for (uint32_t i = 0; i < g_shared->scan_channel_count; ++i)
    if (g_shared->scan_channels[i] == ch) return true;
  return false;
}

Sys handle_get_a80211(uint64_t arg, A80211Req& req) {
  Report r{};
  current(&r);
  bool assoc = (r.powered != 0 && r.associated != 0);

  switch (req.req_type) {
    case 12: {  // CARD_CAPABILITIES: raw bitmask bytes (no version prefix)
      uint8_t bits[32] = {};
      // AES(2), AES_CCM(3), PMGT(6), SHPREAMBLE(9), SHSLOT(10), WPA2(14), WME(17), SGI20(19), SGI40(20).
      static constexpr uint8_t kCaps[] = {2, 3, 6, 9, 10, 14, 17, 19, 20};
      for (uint8_t bit : kCaps) bits[bit / 8] |= static_cast<uint8_t>(1u << (bit % 8));
      if (!give_guest(req, bits, sizeof bits)) return Sys::fail(d::EFAULT_);
      return Sys::ok();
    }
    case 19: {  // POWER
      struct { uint32_t version, num_radios, state[4]; } ans = {1, 1, {r.powered ? 1u : 0u, 0, 0, 0}};
      if (!give_guest(req, &ans, sizeof ans)) return Sys::fail(d::EFAULT_);
      return Sys::ok();
    }
    case 15:  // OP_MODE: station (APPLE80211_M_STA = 1)
      req.req_val = 1;
      memcpy(gp<void>(arg), &req, sizeof req);
      return Sys::ok();
    case 5:   // POWERSAVE
    case 18:  // INT_MIT
    case 96:  // VIRTUAL_IF_ROLE (0 = primary infrastructure interface)
      req.req_val = 0;
      memcpy(gp<void>(arg), &req, sizeof req);
      return Sys::ok();
    case 97: {  // VIRTUAL_IF_PARENT
      char parent[16] = "en0";
      if (!give_guest(req, parent, sizeof parent)) return Sys::fail(d::EFAULT_);
      return Sys::ok();
    }
    case 7:  // TXPOWER (dBm)
      req.req_val = 20;
      memcpy(gp<void>(arg), &req, sizeof req);
      return Sys::ok();
    case 8:  // RATE (Mbps)
      req.req_val = assoc ? static_cast<int32_t>(r.link_speed ? r.link_speed : 866) : 0;
      memcpy(gp<void>(arg), &req, sizeof req);
      return Sys::ok();
    case 13: {  // STATE: 4=RUN, 0=INIT; also fill {version=1, state} when req_data is given
      int32_t st = assoc ? 4 : 0;
      req.req_val = st;
      memcpy(gp<void>(arg), &req, sizeof req);
      if (req.req_data && req.req_len >= 8) {
        int32_t ans[2] = {1, st};
        if (!give_guest(req, ans, sizeof ans)) return Sys::fail(d::EFAULT_);
      }
      return Sys::ok();
    }
    case 14: {  // PHY_MODE
      uint32_t active = r.frequency < 4000 ? 0x10u : 0x80u;  // 11n / 11ac
      struct { uint32_t version, supported, active; } ans = {1, 0x1ffu, assoc ? active : 0u};
      if (!give_guest(req, &ans, sizeof ans)) return Sys::fail(d::EFAULT_);
      return Sys::ok();
    }
    case 21:  // ASSOCIATE_RESULT: 1=success, 2=failure
      req.req_val = assoc ? 1 : 2;
      memcpy(gp<void>(arg), &req, sizeof req);
      return Sys::ok();
    case 28:  // LOCALE (1 = FCC/US)
      req.req_val = 1;
      memcpy(gp<void>(arg), &req, sizeof req);
      return Sys::ok();
    case 39:  // TX_NSS
      req.req_val = 2;
      memcpy(gp<void>(arg), &req, sizeof req);
      return Sys::ok();
    case 43:  // DRIVER_VERSION
    case 44: {  // HARDWARE_VERSION
      char ver[256] = "iDroid Android Wi-Fi Bridge";
      if (!give_guest(req, ver, sizeof ver)) return Sys::fail(d::EFAULT_);
      return Sys::ok();
    }
    case 50:   // COUNTRY_CODE
    case 51: { // COUNTRY_CODE (short form, 3 bytes)
      char cc[4] = "US";
      if (!give_guest(req, cc, 3)) return Sys::fail(d::EFAULT_);
      req.req_len = 2;
      memcpy(gp<void>(arg), &req, sizeof req);
      return Sys::ok();
    }
    case 57:  // WOW_PARAMETERS / WoW state
      req.req_val = 0;
      memcpy(gp<void>(arg), &req, sizeof req);
      return Sys::ok();
    case 106: {  // RSSI_BOUNDS: {version=1, min, max, threshold}
      int32_t ans[4] = {1, -100, -20, -80};
      if (!give_guest(req, ans, sizeof ans)) return Sys::fail(d::EFAULT_);
      return Sys::ok();
    }
    case 207: {  // CHANNELS_INFO (10016 bytes)
      constexpr size_t kInfoSize = 10016;
      if (req.req_len < kInfoSize) return Sys::fail(d::EINVAL_);
      std::vector<uint8_t> buf(kInfoSize, 0);
      uint16_t count = static_cast<uint16_t>(kNumSupportedFreqs);
      memcpy(buf.data() + 12, &count, 2);
      for (size_t i = 0; i < kNumSupportedFreqs; ++i) {
        A80211Channel ch = make_channel(kSupportedFreqs[i]);
        buf[0x32e + i] = static_cast<uint8_t>(ch.channel);
        memcpy(buf.data() + 0x12d0 + i * 4, &ch.flags, 4);
      }
      if (!give_guest(req, buf.data(), buf.size())) return Sys::fail(d::EFAULT_);
      return Sys::ok();
    }
    case 27:    // SUPPORTED_CHANNELS
    case 254: { // SUPPORTED_CHANNELS_EXT
      std::vector<uint8_t> buf(std::max<size_t>(req.req_len, 8 + kNumSupportedFreqs * sizeof(A80211Channel)), 0);
      uint32_t ver = 1;
      uint32_t count = static_cast<uint32_t>(kNumSupportedFreqs);
      memcpy(buf.data() + 0, &ver, 4);
      memcpy(buf.data() + 4, &count, 4);
      for (size_t i = 0; i < kNumSupportedFreqs; ++i) {
        A80211Channel ch = make_channel(kSupportedFreqs[i]);
        memcpy(buf.data() + 8 + i * sizeof(A80211Channel), &ch, sizeof ch);
      }
      if (!give_guest(req, buf.data(), buf.size())) return Sys::fail(d::EFAULT_);
      return Sys::ok();
    }
    case 1: {  // SSID
      if (!assoc || r.ssid_len == 0) return Sys::fail(d::ENXIO_);
      uint32_t slen = std::min<uint32_t>(r.ssid_len, 32);
      if (!give_guest(req, r.ssid, slen)) return Sys::fail(d::EFAULT_);
      req.req_len = slen;
      memcpy(gp<void>(arg), &req, sizeof req);
      return Sys::ok();
    }
    case 2: {  // AUTH_TYPE: lower OPEN (1), upper matched to host-reported security
      if (!assoc) return Sys::fail(d::ENXIO_);
      uint32_t upper = 0;  // APPLE80211_AUTHTYPE_UPPER_NONE
      if (r.security == kSecWpa2Psk) upper = 8;        // WPA2-PSK
      else if (r.security == kSecWpa3Sae) upper = 64;  // WPA3-SAE
      else if (r.security == kSecEap) upper = 4;       // WPA2-Enterprise
      struct { uint32_t version, lower, upper, extended; } ans = {1, 1, upper, 0};
      if (!give_guest(req, &ans, sizeof ans)) return Sys::fail(d::EFAULT_);
      return Sys::ok();
    }
    case 4: {  // CHANNEL
      if (!assoc) return Sys::fail(d::ENXIO_);
      struct { uint32_t version; A80211Channel ch; } ans = {1, make_channel(r.frequency)};
      if (!give_guest(req, &ans, sizeof ans)) return Sys::fail(d::EFAULT_);
      return Sys::ok();
    }
    case 9: {  // BSSID
      if (!assoc) return Sys::fail(d::ENXIO_);
      if (!give_guest(req, r.bssid, 6)) return Sys::fail(d::EFAULT_);
      return Sys::ok();
    }
    case 16: {  // RSSI (52 bytes on iOS 27; first 44 bytes match classic layout)
      if (!assoc) return Sys::fail(d::ENXIO_);
      int32_t v = std::clamp(r.rssi, -100, -20);
      struct {
        uint32_t version, num_radios, unit;
        int32_t rssi[4], aggregate, rssi_ext[4], aggregate_ext;
        int32_t extra[2];
      } ans = {1, 1, 0 /* APPLE80211_UNIT_DBM */, {v, 0, 0, 0}, v, {v, 0, 0, 0}, v, {0, 0}};
      if (!give_guest(req, &ans, sizeof ans)) return Sys::fail(d::EFAULT_);
      return Sys::ok();
    }
    case 17: {  // NOISE (52 bytes on iOS 27; first 44 bytes match classic layout)
      if (!assoc) return Sys::fail(d::ENXIO_);
      int32_t v = -95;
      struct {
        uint32_t version, num_radios, unit;
        int32_t noise[4], aggregate, noise_ext[4], aggregate_ext;
        int32_t extra[2];
      } ans = {1, 1, 0 /* APPLE80211_UNIT_DBM */, {v, 0, 0, 0}, v, {v, 0, 0, 0}, v, {0, 0}};
      if (!give_guest(req, &ans, sizeof ans)) return Sys::fail(d::EFAULT_);
      return Sys::ok();
    }
    case 11: {  // SCAN_RESULT: iterate real scan table if populated, else yield current network once
      if (!r.powered) {
        if (g_shared) {
          shm::Hold hold(g_shared->lock);
          g_shared->scan_enumerating = false;
        }
        return Sys::fail(d::EIO_);
      }
      ScanEntry found{};
      bool use_scan_table = false;
      bool have_entry = false;
      if (g_shared) {
        shm::Hold hold(g_shared->lock);
        if (g_shared->has_active_scans) {
          use_scan_table = true;
          while (g_shared->scan_index < g_shared->active_scan_count) {
            const ScanEntry& cand = g_shared->active_scans[g_shared->scan_index++];
            if (channel_matches_scan_locked(freq_to_channel(cand.frequency))) {
              found = cand;
              have_entry = true;
              break;
            }
          }
        } else {
          uint32_t cur_ch = freq_to_channel(r.frequency);
          bool matches = channel_matches_scan_locked(cur_ch);
          uint32_t idx = g_shared->scan_index++;
          have_entry = assoc && matches && idx == 0;
        }
        g_shared->scan_enumerating = have_entry;
      }
      if (!have_entry) return Sys::fail(d::EIO_);
      return use_scan_table ? fill_scan_entry(req, found) : fill_scan_result_from_report(req, r);
    }
    case 390:  // BATCH_SCAN_RESULT cursor -> EIO signals end of batch list
      return Sys::fail(d::EIO_);
    case 103: {  // CURRENT_NETWORK
      if (!assoc) return Sys::fail(d::ENXIO_);
      return fill_scan_result_from_report(req, r);
    }
    case 80: {  // LINK_CHANGED_EVENT_DATA
      LinkChangedData lc{};
      lc.down = assoc ? 0 : 1;
      lc.rssi = std::clamp(r.rssi, -100, -20);
      lc.noise = static_cast<uint16_t>(static_cast<int16_t>(-95));
      lc.snr = static_cast<uint16_t>(std::max(0, lc.rssi + 95));
      if (!give_guest(req, &lc, sizeof lc)) return Sys::fail(d::EFAULT_);
      return Sys::ok();
    }
    default:
      ILOG(kMissing, "SIOCGA80211 type=%d val=%d len=%u", req.req_type, req.req_val, req.req_len);
      return Sys::fail(d::EOPNOTSUPP_);
  }
}

Sys handle_set_a80211(const A80211Req& req) {
  switch (req.req_type) {
    case 10:   // SCAN_REQ
    case 86: { // SCAN_REQ_MULTIPLE
      if (!powered()) return Sys::fail(d::ENXIO_);
      uint32_t ch_count = 0;
      uint32_t ch_list[kMaxScanChannels]{};
      // SCAN_REQ (10) carries the channel count at +0x44 and 12-byte A80211Channel entries from +0x48.
      if (req.req_type == 10 && req.req_data && req.req_len >= 0x48 &&
          vm::range_in_guest(req.req_data, req.req_len)) {
        uint32_t n = 0;
        memcpy(&n, gp<uint8_t>(req.req_data) + 0x44, 4);
        uint32_t avail = (req.req_len - 0x48) / sizeof(A80211Channel);
        ch_count = std::min<uint32_t>({n, avail, static_cast<uint32_t>(kMaxScanChannels)});
        for (uint32_t i = 0; i < ch_count; ++i) {
          A80211Channel ch{};
          memcpy(&ch, gp<uint8_t>(req.req_data) + 0x48 + i * sizeof(A80211Channel), sizeof ch);
          ch_list[i] = ch.channel;
        }
      }
      if (g_shared) {
        bool wake_cmd = false;
        bool wake_evt = false;
        {
          shm::Hold hold(g_shared->lock);
          // Snapshot latest Android scan cache at scan-request boundary and keep it pinned until
          // the guest drains SCAN_RESULT through the terminating EIO.
          g_shared->has_active_scans = g_shared->has_latest_scans;
          g_shared->active_scan_count = g_shared->has_latest_scans ? g_shared->latest_scan_count : 0;
          for (uint32_t i = 0; i < g_shared->active_scan_count; ++i) {
            g_shared->active_scans[i] = g_shared->latest_scans[i];
          }
          g_shared->scan_index = 0;
          g_shared->scan_enumerating = true;
          g_shared->scan_channel_count = ch_count;
          if (ch_count) memcpy(g_shared->scan_channels, ch_list, ch_count * sizeof(uint32_t));
          // Always emit SCAN_DONE so guest scan requests complete even when Android denies scan
          // access (falling back to the associated network), and debounce kCmdScan uniformly.
          push_80211_event_locked(kEvtScanDone);
          wake_evt = true;
          const uint64_t now_ms = static_cast<uint64_t>(
              std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now().time_since_epoch()).count());
          if (g_shared->client_connected &&
              (g_shared->last_scan_cmd_ms == 0 ||
               (now_ms >= g_shared->last_scan_cmd_ms &&
                now_ms - g_shared->last_scan_cmd_ms >= 4000))) {
            g_shared->last_scan_cmd_ms = now_ms;
            enqueue_command_locked(kCmdScan);
            wake_cmd = true;
          }
        }
        if (wake_cmd) shm::futex_wake_all(&g_shared->cmd_wake_gen);
        if (wake_evt) shm::futex_wake_all(&g_shared->event_seq);
      }
      return Sys::ok();
    }
    case 19:  // POWER
      // Android owns the radio. Only report() can observe a power change.
      // Echoing the request as POWER_CHANGED makes wifid reassert power in a loop.
      return Sys::ok();
    case 20: {  // ASSOCIATE: report current host state
      Report r{};
      current(&r);
      if (g_shared && r.powered && r.associated) {
        uint32_t eff_addr = 0, eff_mask = 0;
        trap::net_en0_ipv4(&eff_addr, &eff_mask);
        LinkChangedData lc{};
        lc.down = 0;
        lc.rssi = std::clamp(r.rssi, -100, -20);
        lc.noise = static_cast<uint16_t>(static_cast<int16_t>(-95));
        lc.snr = static_cast<uint16_t>(std::max(0, lc.rssi + 95));
        {
          shm::Hold hold(g_shared->lock);
          g_shared->effective_ipv4_addr = eff_addr;
          g_shared->effective_ipv4_mask = eff_mask;
          push_assoc_done_locked(1);
          push_80211_event_locked(kEvtLinkChanged, &lc, sizeof lc);
          push_dl_event_locked(kKevDlLinkOn);
          if (eff_addr) push_inet_event_locked(kKevInetNewAddr, eff_addr, eff_mask);
        }
        shm::futex_wake_all(&g_shared->event_seq);
      }
      return Sys::ok();
    }
    case 22:  // DISASSOCIATE
    case 5:   // POWERSAVE
    case 28:  // LOCALE
    case 50:  // COUNTRY_CODE
      return Sys::ok();
    default:
      ILOG(kMissing, "SIOCSA80211 type=%d val=%d len=%u", req.req_type, req.req_val, req.req_len);
      return Sys::ok();
  }
}

}  // namespace

void init() {
  g_shared = new (shm::alloc(sizeof(Shared))) Shared();
}

void enable() {
  if (g_shared) g_shared->enabled = true;
}

bool enabled() {
  return g_shared && g_shared->enabled;
}

void set_client_connected(bool connected) {
  if (!g_shared) return;
  shm::Hold hold(g_shared->lock);
  g_shared->client_connected = connected;
}

std::atomic<uint32_t>* cmd_generation() {
  return g_shared ? &g_shared->cmd_wake_gen : nullptr;
}

uint32_t latest_command_seq() {
  return g_shared ? g_shared->cmd_seq.load(std::memory_order_acquire) : 0;
}

void wake_cmd_watchers() {
  if (!g_shared) return;
  g_shared->cmd_wake_gen.fetch_add(1, std::memory_order_release);
  shm::futex_wake_all(&g_shared->cmd_wake_gen);
}

bool next_command(uint32_t after_seq, Command* out, uint32_t* new_cursor) {
  if (!g_shared) return false;
  shm::Hold hold(g_shared->lock);
  uint32_t head = g_shared->cmd_seq.load(std::memory_order_acquire);
  if (head == after_seq) return false;
  uint32_t next = after_seq + 1;
  if (head - after_seq > kCmdRingSize) next = head - kCmdRingSize + 1;
  const Command& slot = g_shared->cmds[next % kCmdRingSize];
  if (slot.seq != next || slot.op == kCmdNone) {
    *new_cursor = head;
    return false;
  }
  *out = slot;
  *new_cursor = next;
  return true;
}

bool wait_for_report_until(std::chrono::steady_clock::time_point deadline) {
  using Clock = std::chrono::steady_clock;
  while (g_shared->generation.load(std::memory_order_acquire) == 0) {
    const auto left = std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - Clock::now()).count();
    if (left <= 0) return false;
    shm::wait(&g_shared->generation, 0, left);
  }
  return true;
}

bool wait_for_report() {
  return wait_for_report_until(std::chrono::steady_clock::now() + std::chrono::seconds(2));
}

void report_scans(uint32_t scan_seq, const ScanEntry* entries, size_t count) {
  if (!g_shared) return;
  const size_t n = std::min<size_t>(count, kMaxScanResults);
  bool wake_evt = false;
  {
    shm::Hold hold(g_shared->lock);
    g_shared->latest_scan_seq = scan_seq;
    g_shared->latest_scan_count = static_cast<uint32_t>(n);
    g_shared->has_latest_scans = (n > 0);
    for (size_t i = 0; i < n; ++i) g_shared->latest_scans[i] = entries[i];

    // Keep an active SCAN_RESULT enumeration pinned from SCAN_REQ through the terminating EIO;
    // only replace active_scans and announce SCAN_DONE when no enumeration is in progress.
    if (!g_shared->scan_enumerating) {
      g_shared->has_active_scans = g_shared->has_latest_scans;
      g_shared->active_scan_count = g_shared->has_latest_scans ? g_shared->latest_scan_count : 0;
      g_shared->scan_index = 0;
      for (uint32_t i = 0; i < g_shared->active_scan_count; ++i) {
        g_shared->active_scans[i] = g_shared->latest_scans[i];
      }
      if (n > 0) {
        push_80211_event_locked(kEvtScanDone);
        wake_evt = true;
      }
    }
  }
  if (wake_evt) shm::futex_wake_all(&g_shared->event_seq);
}

void report(const Report& r) {
  uint32_t eff_addr = 0, eff_mask = 0;
  trap::net_en0_ipv4(&eff_addr, &eff_mask);
  bool first = false;
  bool notify_events = false;
  {
    shm::Hold hold(g_shared->lock);
    first = !g_shared->has_report;
    Report prev = effective_report_locked();
    uint32_t prev_eff_addr = g_shared->effective_ipv4_addr;
    uint32_t prev_eff_mask = g_shared->effective_ipv4_mask;

    g_shared->report = r;
    g_shared->effective_ipv4_addr = eff_addr;
    g_shared->effective_ipv4_mask = eff_mask;
    g_shared->has_report = true;
    Report now_eff = effective_report_locked();

    g_shared->generation.fetch_add(1, std::memory_order_release);

    if (!first) {
      bool prev_assoc = prev.powered && prev.associated;
      bool now_assoc = now_eff.powered && now_eff.associated;
      if (prev.powered != now_eff.powered) {
        push_80211_event_locked(kEvtPowerChanged);
        notify_events = true;
      }
      bool link_changed = (prev_assoc != now_assoc) ||
                          (prev.ssid_len != now_eff.ssid_len) ||
                          (memcmp(prev.ssid, now_eff.ssid, std::min<uint32_t>(now_eff.ssid_len, 32)) != 0) ||
                          (memcmp(prev.bssid, now_eff.bssid, 6) != 0) ||
                          (prev.security != now_eff.security);
      if (link_changed) {
        LinkChangedData lc{};
        lc.down = now_assoc ? 0 : 1;
        lc.rssi = std::clamp(now_eff.rssi, -100, -20);
        lc.noise = static_cast<uint16_t>(static_cast<int16_t>(-95));
        lc.snr = static_cast<uint16_t>(std::max(0, lc.rssi + 95));
        push_80211_event_locked(kEvtSsidChanged);
        push_80211_event_locked(kEvtBssidChanged);
        if (now_assoc) push_assoc_done_locked(1);
        push_80211_event_locked(kEvtLinkChanged, &lc, sizeof lc);
        notify_events = true;
      }
      const bool prev_dl_up = prev_assoc || prev_eff_addr != 0;
      const bool now_dl_up = now_assoc || eff_addr != 0;
      if (prev_dl_up != now_dl_up || (link_changed && now_assoc)) {
        push_dl_event_locked(now_dl_up ? kKevDlLinkOn : kKevDlLinkOff);
        notify_events = true;
      }
      if (prev_eff_addr != eff_addr || prev_eff_mask != eff_mask) {
        if (prev_eff_addr) push_inet_event_locked(kKevInetAddrDeleted, prev_eff_addr, prev_eff_mask);
        if (eff_addr) push_inet_event_locked(kKevInetNewAddr, eff_addr, eff_mask);
        notify_events = true;
      }
    }
  }
  shm::futex_wake_all(&g_shared->generation);
  if (notify_events) shm::futex_wake_all(&g_shared->event_seq);

  if (first || notify_events) {
    // This log is shared in bug reports. Keep network names and addresses out of it.
    logf("ikernel: wifi: %s, %s, sec=%u, rssi=%d dBm, freq=%u MHz, %u Mbps, en0 IPv4=%s",
         r.powered ? "on" : "off", r.associated ? "associated" : "idle",
         static_cast<unsigned>(r.security), r.rssi, r.frequency, r.link_speed,
         eff_addr ? "present" : "absent");
  }
}

void current(Report* out) {
  if (g_shared) {
    shm::Hold hold(g_shared->lock);
    if (g_shared->has_report) {
      *out = effective_report_locked();
      return;
    }
  }
  *out = default_fallback_report();
}

bool powered() {
  Report r{};
  current(&r);
  return r.powered != 0;
}

bool associated() {
  Report r{};
  current(&r);
  return r.powered != 0 && r.associated != 0;
}

int open_kev_socket() {
  int pair[2];
  if (socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, pair) != 0) return -1;
  int write_fd = fcntl(pair[1], F_DUPFD_CLOEXEC, 920);
  close(pair[1]);
  if (write_fd < 0) {
    close(pair[0]);
    return -1;
  }
  std::lock_guard<std::mutex> hold(g_kev_lock);
  g_kev_sockets.push_back(KevSocket{pair[0], write_fd, 0, 0, 0, false});
  ensure_kev_watcher_locked();
  return pair[0];
}

bool set_kev_filter(int fd, uint64_t arg, Sys* out) {
  if (!arg || !vm::range_in_guest(arg, 12)) {
    *out = Sys::fail(d::EFAULT_);
    return true;
  }
  uint32_t req[3];
  memcpy(req, gp<void>(arg), sizeof req);
  int notify_fd = -1;
  {
    std::lock_guard<std::mutex> hold(g_kev_lock);
    for (auto& s : g_kev_sockets) {
      if (s.guest_fd == fd) {
        s.vendor = req[0];
        s.kev_class = req[1];
        s.kev_subclass = req[2];
        s.filtered = true;
        if (s.kev_class == kKevClassIeee80211) notify_fd = s.write_fd;
        break;
      }
    }
  }
  // When an IEEE 802.11 listener subscribes while already associated, deliver an initial
  // LINK_CHANGED carrying the current RSSI/SNR so wifid updates status bar bars immediately.
  if (notify_fd >= 0) {
    Report r{};
    current(&r);
    if (r.powered && r.associated) {
      LinkChangedData lc{};
      lc.down = 0;
      lc.rssi = std::clamp(r.rssi, -100, -20);
      lc.noise = static_cast<uint16_t>(static_cast<int16_t>(-95));
      lc.snr = static_cast<uint16_t>(std::max(0, lc.rssi + 95));
      uint8_t pkt[sizeof(KevHeader) + 16 + sizeof(LinkChangedData)] = {};
      KevHeader hdr{};
      hdr.total_size = sizeof pkt;
      hdr.vendor_code = kKevVendorApple;
      hdr.kev_class = kKevClassIeee80211;
      hdr.kev_subclass = kKevSubclass80211;
      hdr.id = g_kev_id_counter++;
      hdr.event_code = kEvtLinkChanged;
      memcpy(pkt, &hdr, sizeof hdr);
      memcpy(pkt + sizeof hdr, "en0", 4);
      memcpy(pkt + sizeof hdr + 16, &lc, sizeof lc);
      send(notify_fd, pkt, sizeof pkt, MSG_DONTWAIT | MSG_NOSIGNAL);
    }
  }
  *out = Sys::ok();
  return true;
}

void on_fd_closed(int fd) {
  std::lock_guard<std::mutex> hold(g_kev_lock);
  std::erase_if(g_kev_sockets, [&](const KevSocket& s) {
    if (s.guest_fd != fd) return false;
    close(s.write_fd);
    return true;
  });
}

bool is_internal_fd(int fd) {
  if (fd < 0) return false;
  std::lock_guard<std::mutex> hold(g_kev_lock);
  for (const auto& s : g_kev_sockets)
    if (s.write_fd == fd) return true;
  return false;
}

bool handle_ioctl(int /*fd*/, uint32_t cmd, uint64_t arg, Sys* out) {
  if (!enabled()) return false;
  if (cmd == 0xc02869c9u || cmd == 0x802869c8u) {  // SIOCGA80211 / SIOCSA80211
    if (!arg || !vm::range_in_guest(arg, sizeof(A80211Req))) {
      *out = Sys::fail(d::EFAULT_);
      return true;
    }
    A80211Req req{};
    memcpy(&req, gp<void>(arg), sizeof req);
    req.if_name[15] = 0;
    if (strcmp(req.if_name, "en0") != 0) {
      *out = Sys::fail(d::ENXIO_);
      return true;
    }
    *out = cmd == 0xc02869c9u ? handle_get_a80211(arg, req) : handle_set_a80211(req);
    return true;
  }
  switch (cmd) {
    case 0x80206910u:  // SIOCSIFFLAGS
    case 0x8040691au:  // SIOCAIFADDR
    case 0x8080691au:  // SIOCAIFADDR_IN6
      *out = Sys::ok();
      return true;
    default:
      return false;
  }
}

void before_fork() {
  g_kev_lock.lock();
}

void after_fork(bool child) {
  if (child) {
    for (const auto& s : g_kev_sockets) close(s.write_fd);
    g_kev_sockets.clear();
    g_kev_watching = false;
  }
  g_kev_lock.unlock();
}

}  // namespace idroid::wifi
