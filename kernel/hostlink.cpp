// SPDX-License-Identifier: GPL-3.0-or-later

#include "signals.h"
#include "hostlink.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#ifdef __aarch64__
#include <arm_neon.h>
#endif
#include <ctime>
#include <vector>

#include "battery.h"
#include "log.h"
#include "pidfd.h"
#include "shm.h"
#include "torch.h"
#include "wifi.h"

namespace idroid::hostlink {

static pid_t g_audio_owner = 0;  // the process that opened the speaker (audiomxd)
int g_port = kDefaultPort;
int g_refresh_hz = 60;
namespace {

constexpr uint32_t kFrameMagic = 0x42464449;  // 'IDFB'
constexpr uint32_t kPowerMagic = 0x57504449;  // 'IDPW'
constexpr uint32_t kTouchMagic = 0x43544449;  // 'IDTC'
constexpr uint32_t kPointerMagic = 0x54504449;  // 'IDPT'
constexpr uint32_t kKeyMagic = 0x594b4449;    // 'IDKY'
constexpr uint32_t kWheelMagic = 0x52434449;  // 'IDCR'
constexpr uint32_t kTimeMagic = 0x4d544449;   // 'IDTM'
constexpr uint32_t kNoPicturesMagic = 0x504e4449;  // 'IDNP'
constexpr uint32_t kSensorRateMagic = 0x52534449;  // 'IDSR'
constexpr uint32_t kSensorMagic = 0x4e534449;      // 'IDSN'
constexpr uint32_t kDeviceMotionMagic = 0x4d444449;  // 'IDDM'

pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t g_cond = PTHREAD_COND_INITIALIZER;
uint32_t g_changes = 0;  // changed() calls (under g_lock)
uint32_t g_host_changes = 0;  // those of pictures the GPU's host shows itself (under g_lock)
std::atomic<bool (*)(Picture*)> g_scanout_lock{nullptr};
std::atomic<void (*)()> g_scanout_unlock{nullptr};
bool g_power = true;
uint32_t g_sensor_us[kSensors + 1] = {};  // by Sensor: how often iOS wants its samples, 0 none (under g_lock)
// A client of the panel link: the app that shows the panel, a tool beside it (tools/panel.py).
struct PanelClient {
  int fd;
  bool gone = false;  // its connection ended (under g_lock)
  bool host_shown = true;  // it takes the pictures the GPU's host shows itself too (under g_lock)
};
std::atomic<InputSink> g_sink{nullptr};
std::atomic<bool> g_started{false};

bool write_all(int fd, const void* p, size_t n) {
  const uint8_t* b = static_cast<const uint8_t*>(p);
  while (n) {
    ssize_t w = send(fd, b, n, MSG_NOSIGNAL);
    if (w < 0 && errno == EINTR) continue;
    if (w <= 0) return false;
    b += w;
    n -= static_cast<size_t>(w);
  }
  return true;
}

bool read_all(int fd, void* p, size_t n) {
  uint8_t* b = static_cast<uint8_t*>(p);
  while (n) {
    ssize_t r = recv(fd, b, n, 0);
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) return false;
    b += r;
    n -= static_cast<size_t>(r);
  }
  return true;
}

// Reads the client's input until it closes the connection.
void* touch_main(void* arg) {
  PanelClient* client = static_cast<PanelClient*>(arg);
  const int fd = client->fd;
  uint8_t pkt[20];
  size_t have = 0;
  uint64_t at = 0;  // when the client's touches happened, as it last said
  while (true) {
    ssize_t r = recv(fd, pkt + have, sizeof pkt - have, 0);
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) break;
    have += static_cast<size_t>(r);
    if (have < sizeof pkt) continue;
    have = 0;
    uint32_t magic, w[4];
    memcpy(&magic, pkt, 4);
    memcpy(w, pkt + 4, 16);
    Input in{};
    in.source = fd;
    if (magic == kTouchMagic) {
      in.kind = Input::kTouch;
      in.a = w[0];
      in.b = w[1];
      memcpy(&in.x, &w[2], 4);
      memcpy(&in.y, &w[3], 4);
      in.time_ns = at;
    } else if (magic == kPointerMagic) {
      in.kind = Input::kPointer;
      in.a = w[0];
      in.b = w[1];
      memcpy(&in.x, &w[2], 4);
      memcpy(&in.y, &w[3], 4);
      in.time_ns = at;
    } else if (magic == kTimeMagic) {
      memcpy(&at, &w[0], 8);
      continue;
    } else if (magic == kSensorMagic) {
      in.kind = Input::kSensor;
      in.a = w[0];
      memcpy(&in.x, &w[1], 4);
      memcpy(&in.y, &w[2], 4);
      memcpy(&in.z, &w[3], 4);
      in.time_ns = at;
    } else if (magic == kDeviceMotionMagic) {
      uint8_t rest[28];
      if (!read_all(fd, rest, sizeof rest)) break;
      in.kind = Input::kDeviceMotion;
      memcpy(in.motion, w, 16);
      memcpy(in.motion + 4, rest, 24);
      in.time_ns = at;
    } else if (magic == kKeyMagic) {
      in.kind = Input::kKey;
      in.a = w[0] << 16 | (w[1] & 0xffff);
      in.b = w[2];
    } else if (magic == kWheelMagic) {
      in.kind = Input::kWheel;
      memcpy(&in.y, &w[0], 4);
      memcpy(&in.x, &w[1], 4);
    } else if (magic == kNoPicturesMagic) {
      pthread_mutex_lock(&g_lock);
      client->host_shown = w[0] == 0;
      pthread_mutex_unlock(&g_lock);
      continue;
    } else {
      break;
    }
    if (InputSink sink = g_sink.load()) sink(in);
  }
  Input ended{};
  ended.kind = Input::kDisconnected;
  ended.source = fd;
  if (InputSink sink = g_sink.load()) sink(ended);
  pthread_mutex_lock(&g_lock);
  client->gone = true;
  pthread_cond_broadcast(&g_cond);
  pthread_mutex_unlock(&g_lock);
  return nullptr;
}

uint64_t now_ms() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000 + static_cast<uint64_t>(ts.tv_nsec) / 1000000;
}

// Reads the picture into `out` as RGBA. Returns a hash of it, or 0 if there is none.
uint64_t scan(std::vector<uint8_t>* out, uint32_t* width, uint32_t* height) {
  auto lock = g_scanout_lock.load();
  auto unlock = g_scanout_unlock.load();
  Picture p;
  if (!lock || !unlock || !lock(&p)) return 0;
  out->resize(static_cast<size_t>(p.width) * p.height * 4);
  uint8_t* d = out->data();
  constexpr uint64_t kPrime = 0x100000001b3ull;
  uint64_t h0 = 0xcbf29ce484222325ull ^ (static_cast<uint64_t>(p.width) << 32 | p.height);
  uint64_t h1 = 0x9e3779b97f4a7c15ull ^ h0;
  uint64_t h2 = 0xbf58476d1ce4e5b9ull ^ h1;
  uint64_t h3 = 0x94d049bb133111ebull ^ h2;
#ifdef __aarch64__
  const uint8x16_t kSwiz = {2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15};
  const uint8x16_t kAlpha = {0, 0, 0, 0xff, 0, 0, 0, 0xff, 0, 0, 0, 0xff, 0, 0, 0, 0xff};
#endif
  for (uint32_t y = 0; y < p.height; ++y) {
    const uint8_t* s = p.pixels + y * p.bytes_per_row;
    if (p.rgba16f) {
      for (uint32_t x = 0; x < p.width; ++x, s += 8, d += 4) {
        __fp16 ch[4];
        memcpy(ch, s, sizeof ch);
        for (int c = 0; c < 3; ++c) {
          float v = ch[c];
          d[c] = v > 0 ? (v >= 1 ? 255 : static_cast<uint8_t>(v * 255 + 0.5f)) : 0;
        }
        d[3] = 0xff;
        uint32_t px;
        memcpy(&px, d, 4);
        h0 = (h0 ^ px) * kPrime;
      }
      continue;
    }
    uint32_t x = 0;
#ifdef __aarch64__
    for (; x + 16 <= p.width; x += 16, s += 64, d += 64) {
      uint8x16_t v0 = vld1q_u8(s);
      uint8x16_t v1 = vld1q_u8(s + 16);
      uint8x16_t v2 = vld1q_u8(s + 32);
      uint8x16_t v3 = vld1q_u8(s + 48);
      vst1q_u8(d, vorrq_u8(vqtbl1q_u8(v0, kSwiz), kAlpha));
      vst1q_u8(d + 16, vorrq_u8(vqtbl1q_u8(v1, kSwiz), kAlpha));
      vst1q_u8(d + 32, vorrq_u8(vqtbl1q_u8(v2, kSwiz), kAlpha));
      vst1q_u8(d + 48, vorrq_u8(vqtbl1q_u8(v3, kSwiz), kAlpha));
      uint64x2_t q0 = veorq_u64(vreinterpretq_u64_u8(v0), vreinterpretq_u64_u8(v2));
      uint64x2_t q1 = veorq_u64(vreinterpretq_u64_u8(v1), vreinterpretq_u64_u8(v3));
      h0 = (h0 ^ vgetq_lane_u64(q0, 0)) * kPrime;
      h1 = (h1 ^ vgetq_lane_u64(q0, 1)) * kPrime;
      h2 = (h2 ^ vgetq_lane_u64(q1, 0)) * kPrime;
      h3 = (h3 ^ vgetq_lane_u64(q1, 1)) * kPrime;
    }
#endif
    for (; x < p.width; ++x, s += 4, d += 4) {
      uint32_t px;
      memcpy(&px, s, 4);
      h0 = (h0 ^ px) * kPrime;
      d[0] = s[2];
      d[1] = s[1];
      d[2] = s[0];
      d[3] = 0xff;
    }
  }
  unlock();
  *width = p.width;
  *height = p.height;
  uint64_t hash = h0 ^ (h1 * 0x9e3779b97f4a7c15ull) ^ (h2 * 0xbf58476d1ce4e5b9ull) ^ (h3 * 0x94d049bb133111ebull);
  return hash ? hash : 1;
}

// One client, on a thread of its own: it gets the picture as it is now, then every change of
// it. Each client's input goes to the one sink.
void* serve_client(void* arg) {
  PanelClient client{static_cast<int>(reinterpret_cast<intptr_t>(arg))};
  const int fd = client.fd;
  int one = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
  pthread_mutex_lock(&g_lock);
  uint32_t seen = g_changes - 1;  // the picture as it is counts as a change
  uint32_t seen_host = g_host_changes;
  pthread_mutex_unlock(&g_lock);
  pthread_t reader;
  create_host_thread(&reader, nullptr, touch_main, &client);
  std::vector<uint8_t> out;
  uint64_t sent_hash = 0, scanned_at = 0;
  int sent_power = -1;
  uint32_t sent_sensor_us[kSensors + 1] = {};  // a new client samples nothing
  auto sensor_changed = [&]() {
    for (int s = 1; s <= kSensors; ++s)
      if (sent_sensor_us[s] != g_sensor_us[s]) return s;
    return 0;
  };
  while (true) {
    uint32_t hdr[4] = {};
    pthread_mutex_lock(&g_lock);
    while (!client.gone && g_changes == seen && sent_power == g_power && !sensor_changed())
      pthread_cond_wait(&g_cond, &g_lock);
    bool gone = client.gone;
    bool power_changed = !gone && sent_power != g_power;
    const int sensor = gone || power_changed ? 0 : sensor_changed();
    if (power_changed) {
      sent_power = g_power;
      hdr[0] = kPowerMagic;
      hdr[1] = g_power;
      hdr[2] = static_cast<uint32_t>(g_refresh_hz);
    } else if (sensor) {
      sent_sensor_us[sensor] = g_sensor_us[sensor];
      hdr[0] = kSensorRateMagic;
      hdr[1] = static_cast<uint32_t>(sensor);
      hdr[2] = g_sensor_us[sensor];
    }
    pthread_mutex_unlock(&g_lock);
    if (gone) break;
    if (power_changed || sensor) {
      if (!write_all(fd, hdr, sizeof hdr)) break;
      continue;
    }
    // The picture changed. Not more often than the client can use.
    uint64_t now = now_ms(), gap = 1000 / kMaxFps;
    if (now - scanned_at < gap) usleep(static_cast<useconds_t>((gap - (now - scanned_at)) * 1000));
    pthread_mutex_lock(&g_lock);
    // Nothing to read for a client that takes none of the host's pictures, where every change
    // since was one of those.
    const bool skip = !client.host_shown && g_changes - seen == g_host_changes - seen_host;
    seen = g_changes;  // changes from here on are another picture
    seen_host = g_host_changes;
    pthread_mutex_unlock(&g_lock);
    if (skip) continue;
    scanned_at = now_ms();
    uint32_t w = 0, h = 0;
    uint64_t hash = scan(&out, &w, &h);
    if (!hash || hash == sent_hash) continue;  // nothing to show, or the same picture again
    sent_hash = hash;
    hdr[0] = kFrameMagic;
    hdr[1] = w;
    hdr[2] = h;
    hdr[3] = seen;
    if (!write_all(fd, hdr, sizeof hdr) || !write_all(fd, out.data(), out.size())) break;
  }
  shutdown(fd, SHUT_RDWR);
  pthread_join(reader, nullptr);
  close(fd);
  return nullptr;
}

in_addr_t panel_bind_addr(const char** label) {
  const char* env = getenv("IDROID_PANEL_BIND");
  if (env && *env) {
    in_addr a{};
    if (inet_pton(AF_INET, env, &a) == 1) {
      if (label) *label = env;
      return a.s_addr;
    }
  }
  if (label) *label = "127.0.0.1";
  return htonl(INADDR_LOOPBACK);
}

void* listen_main(void*) {
  int ls = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  int one = 1;
  setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  const char* bind_label = "127.0.0.1";
  sockaddr_in sa{};
  sa.sin_family = AF_INET;
  sa.sin_port = htons(static_cast<uint16_t>(g_port));
  sa.sin_addr.s_addr = panel_bind_addr(&bind_label);
  if (ls < 0 || bind(ls, reinterpret_cast<sockaddr*>(&sa), sizeof sa) != 0 || listen(ls, 4) != 0) {
    // Another process has the panel (a second framebuffer client), or no network.
    logf("ikernel: panel link: cannot listen on %s:%d: errno %d", bind_label, g_port, errno);
    if (ls >= 0) close(ls);
    return nullptr;
  }
  logf("ikernel: panel link on %s:%d", bind_label, g_port);
  while (true) {
    int fd = accept4(ls, nullptr, nullptr, SOCK_CLOEXEC);
    if (fd < 0) {
      if (errno == EINTR) continue;
      break;
    }
    pthread_t thread;
    if (create_host_thread(&thread, nullptr, serve_client, reinterpret_cast<void*>(static_cast<intptr_t>(fd))) != 0) {
      close(fd);
      continue;
    }
    pthread_detach(thread);
  }
  close(ls);
  return nullptr;
}

// ---- the battery ----

constexpr uint32_t kBatteryMagic = 0x54424449;  // 'IDBT'
std::mutex g_battery_fds_lock;
int g_battery_listener = -1;
int g_battery_client = -1;

bool valid_battery_report(const battery::Report& r) {
  return r.percent >= 0 && r.percent <= 100 &&
         r.status >= 1 && r.status <= battery::kStatusFull &&
         r.plugged >= 0 && (r.present == 0 || r.present == 1) &&
         r.temperature >= -2731 && r.temperature <= 2000 &&
         r.voltage >= 0 && r.voltage <= 100000 &&
         r.current >= -100000 && r.current <= 100000 &&
         r.charge >= -1 && r.cycles >= -1;
}

// The fuel gauge's readings, from one client at a time, for as long as the system runs.
void* battery_main(void*) {
  const int ls = g_battery_listener;
  const uid_t uid = getuid();
  while (true) {
    pollfd ready{ls, POLLIN, 0};
    if (poll(&ready, 1, -1) < 0) {
      if (errno == EINTR) continue;
      break;
    }
    int fd;
    {
      // The listener is nonblocking so fork only waits for the descriptor
      // to be recorded, never for a client to connect.
      std::lock_guard<std::mutex> hold(g_battery_fds_lock);
      fd = accept4(ls, nullptr, nullptr, SOCK_CLOEXEC);
      if (fd < 0) {
        if (errno == EINTR || errno == EAGAIN) continue;
        break;
      }
      g_battery_client = fd;
    }
    ucred peer{};
    socklen_t len = sizeof peer;
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &len) == 0 && peer.uid == uid) {
      uint8_t record[4 + sizeof(battery::Report)];
      size_t have = 0;
      while (true) {
        ssize_t r = recv(fd, record + have, sizeof record - have, 0);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        have += static_cast<size_t>(r);
        if (have < sizeof record) continue;
        have = 0;
        uint32_t magic;
        memcpy(&magic, record, 4);
        if (magic != kBatteryMagic) break;
        battery::Report reading;
        memcpy(&reading, record + 4, sizeof reading);
        if (valid_battery_report(reading)) battery::report(reading);
      }
    }
    std::lock_guard<std::mutex> hold(g_battery_fds_lock);
    close(fd);
    g_battery_client = -1;
  }
  std::lock_guard<std::mutex> hold(g_battery_fds_lock);
  close(ls);
  g_battery_listener = -1;
  return nullptr;
}

// ---- Wi-Fi ----

constexpr uint32_t kWifiMagic = 0x46574449;  // 'IDWF'
std::mutex g_wifi_fds_lock;
int g_wifi_listener = -1;
int g_wifi_client = -1;

bool valid_wifi_report(const wifi::Report& r) {
  return (r.powered == 0 || r.powered == 1) &&
         (r.associated == 0 || r.associated == 1) &&
         r.ssid_len <= sizeof(r.ssid);
}

void* wifi_main(void*) {
  const int ls = g_wifi_listener;
  const uid_t uid = getuid();
  while (true) {
    pollfd ready{ls, POLLIN, 0};
    if (poll(&ready, 1, -1) < 0) {
      if (errno == EINTR) continue;
      break;
    }
    int fd;
    {
      std::lock_guard<std::mutex> hold(g_wifi_fds_lock);
      fd = accept4(ls, nullptr, nullptr, SOCK_CLOEXEC);
      if (fd < 0) {
        if (errno == EINTR || errno == EAGAIN) continue;
        break;
      }
      g_wifi_client = fd;
    }
    ucred peer{};
    socklen_t len = sizeof peer;
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &len) == 0 && peer.uid == uid) {
      uint8_t record[4 + sizeof(wifi::Report)];
      size_t have = 0;
      while (true) {
        ssize_t r = recv(fd, record + have, sizeof record - have, 0);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        have += static_cast<size_t>(r);
        if (have < sizeof record) continue;
        have = 0;
        uint32_t magic;
        memcpy(&magic, record, 4);
        if (magic != kWifiMagic) break;
        wifi::Report reading;
        memcpy(&reading, record + 4, sizeof reading);
        if (valid_wifi_report(reading)) wifi::report(reading);
      }
    }
    std::lock_guard<std::mutex> hold(g_wifi_fds_lock);
    close(fd);
    g_wifi_client = -1;
  }
  std::lock_guard<std::mutex> hold(g_wifi_fds_lock);
  close(ls);
  g_wifi_listener = -1;
  return nullptr;
}

// ---- the torch ----

std::mutex g_torch_fds_lock;
int g_torch_listener = -1;
int g_torch_client = -1;
int g_torch_wake = -1;
int g_torch_owner_pidfd = -1;
uint32_t g_torch_watch_start_gen = 0;
std::atomic<bool> g_torch_stop{false};

// Wakes torch_main whenever any guest process writes a new request to /dev/idroid-torch.
void* torch_cmd_watch(void* arg) {
  const int wake = static_cast<int>(reinterpret_cast<intptr_t>(arg));
  auto* gen = torch::cmd_generation();
  uint32_t seen = g_torch_watch_start_gen;
  if (torch::desired(nullptr, nullptr, nullptr)) {
    const uint64_t one = 1;
    if (write(wake, &one, sizeof one) < 0 && errno == EBADF) return nullptr;
  }
  while (!g_torch_stop.load(std::memory_order_acquire)) {
    const uint32_t now = gen->load(std::memory_order_acquire);
    if (now != seen) {
      seen = now;
      const uint64_t one = 1;
      ssize_t w = write(wake, &one, sizeof one);
      if (w < 0 && errno == EBADF) break;
      continue;
    }
    shm::wait(gen, seen, -1);
  }
  return nullptr;
}

void* torch_main(void*) {
  TorchSession s;
  s.ls = g_torch_listener;
  s.wake = g_torch_wake;
  s.uid = static_cast<uint32_t>(getuid());
  s.self_host_pid = static_cast<int32_t>(getpid());
  s.send_desired();

  while (true) {
    const int polled_client = s.client;
    const int polled_owner_pidfd = s.owner_pidfd;
    const int32_t polled_owner_pid = s.watched_pid;
    pollfd fds[4] = {{s.ls, POLLIN, 0},
                     {s.wake, POLLIN, 0},
                     {polled_client, POLLIN, 0},
                     {polled_owner_pidfd, POLLIN, 0}};
    if (poll(fds, 4, -1) < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (!s.handle_poll(fds[0].revents, fds[1].revents, fds[2].revents, fds[3].revents,
                       polled_client, polled_owner_pidfd, polled_owner_pid)) {
      break;
    }
  }
  s.shutdown();
  g_torch_stop.store(true, std::memory_order_release);
  torch::wake_cmd_watchers();
  std::lock_guard<std::mutex> hold(g_torch_fds_lock);
  close(s.ls);
  close(s.wake);
  g_torch_listener = g_torch_wake = -1;
  return nullptr;
}

// Binds and listens on a Unix stream socket in the app's private directory, cleaning up
// any stale socket left by a dead ikernel under an advisory lock.
int listen_unix(const char* path, const char* name) {
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  if (strlen(path) >= sizeof addr.sun_path) {
    logf("ikernel: %s link: socket path is too long", name);
    return -1;
  }
  strcpy(addr.sun_path, path);
  auto bound = [&](int fd) { return bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0; };
  // A socket left by an ikernel that is gone is in the way; anything else at the path (a
  // file, a socket that answers) stays. The app kills the last system just before it boots
  // this one, so a socket that answers gets a second to stop.
  struct stat st;
  auto stale = [&]() {
    if (lstat(path, &st) != 0 || !S_ISSOCK(st.st_mode)) return false;
    // Nonblocking: a listener whose backlog is full answers EAGAIN, and is not stale.
    for (int tries = 0; tries < 20; ++tries) {
      int probe = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
      if (probe < 0) return false;
      const int r = connect(probe, reinterpret_cast<sockaddr*>(&addr), sizeof addr);
      const int err = errno;
      close(probe);
      if (r != 0 && err != EAGAIN && err != EINPROGRESS) return err == ECONNREFUSED;
      usleep(50000);
    }
    return false;
  };
  // The socket it found stale is the one it removes: same device and inode.
  auto still_there = [&]() {
    struct stat now;
    return lstat(path, &now) == 0 && now.st_dev == st.st_dev && now.st_ino == st.st_ino;
  };
  // Two ikernels starting on the same path take turns from the stale check to listen(), so
  // neither removes the socket the other has just made. The lock file stays beside it.
  char lock_path[sizeof addr.sun_path + 8];
  snprintf(lock_path, sizeof lock_path, "%s.lock", path);
  const int lock = open(lock_path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (lock < 0 || flock(lock, LOCK_EX) != 0) {
    logf("ikernel: %s link: cannot lock %s: errno %d", name, lock_path, errno);
    if (lock >= 0) close(lock);
    return -1;
  }
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
  bool ok = fd >= 0 && bound(fd);
  if (fd >= 0 && !ok && errno == EADDRINUSE && stale() && still_there() && unlink(path) == 0) ok = bound(fd);
  ok = ok && listen(fd, 1) == 0;
  const int listen_errno = errno;
  close(lock);  // closing it unlocks
  if (!ok) {
    logf("ikernel: %s link: cannot listen on %s: errno %d", name, path, listen_errno);
    if (fd >= 0) close(fd);
    return -1;
  }
  return fd;
}

// ---- the speaker ----

constexpr uint32_t kAudioMagic = 0x55414449;  // 'IDAU'

// What the guest's driver writes to `in` (one record per write), out to the socket's
// client. Ends when the guest has closed the device.
void* audio_main(void* arg) {
  const int in = static_cast<int>(reinterpret_cast<intptr_t>(arg));
  int ls = -1;
  if (g_port > 0) {
    ls = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    const char* bind_label = "127.0.0.1";
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_port = htons(static_cast<uint16_t>(g_port + 1));
    sa.sin_addr.s_addr = panel_bind_addr(&bind_label);
    if (ls < 0 || bind(ls, reinterpret_cast<sockaddr*>(&sa), sizeof sa) != 0 || listen(ls, 1) != 0) {
      logf("ikernel: audio link: cannot listen on %s:%d: errno %d", bind_label, g_port + 1, errno);
      if (ls >= 0) close(ls);
      ls = -1;
    } else {
      logf("ikernel: audio link on %s:%d", bind_label, g_port + 1);
    }
  }
  uint32_t format[4] = {};      // the driver's first record; format[0] == 0: not seen yet
  size_t may_lag = 0;           // bytes a client may be behind before it loses cycles (200 ms)
  int client = -1;
  bool client_has_format = false;
  std::vector<uint8_t> out;     // what the client's socket has not taken yet
  std::vector<uint8_t> record(1 << 16);
  auto drop_client = [&] {
    if (client >= 0) close(client);
    client = -1;
    out.clear();
  };
  while (true) {
    if (client >= 0 && !client_has_format && format[0]) {
      const uint8_t* f = reinterpret_cast<const uint8_t*>(format);
      out.insert(out.end(), f, f + sizeof format);
      client_has_format = true;
    }
    while (client >= 0 && !out.empty()) {
      ssize_t w = send(client, out.data(), out.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
      if (w > 0) {
        out.erase(out.begin(), out.begin() + w);
      } else if (w < 0 && errno == EINTR) {
        continue;
      } else {
        if (!(w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))) drop_client();
        break;
      }
    }
    pollfd fds[3] = {{in, POLLIN, 0},
                     {ls, POLLIN, 0},
                     {client, static_cast<short>(POLLIN | (out.empty() ? 0 : POLLOUT)), 0}};
    if (poll(fds, 3, -1) < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (fds[2].revents & (POLLIN | POLLHUP | POLLERR)) {
      // A client sends nothing: this is its end of the connection closing.
      uint8_t byte;
      ssize_t r = recv(client, &byte, 1, MSG_DONTWAIT);
      if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) drop_client();
    }
    if (fds[1].revents & POLLIN) {
      int fd = accept4(ls, nullptr, nullptr, SOCK_CLOEXEC);
      if (fd >= 0) {  // the newcomer is the client
        drop_client();
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        client = fd;
        client_has_format = false;
      }
    }
    if (fds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
      ssize_t r = recv(in, record.data(), record.size(), MSG_DONTWAIT);
      if (r == 0) break;  // closed by the guest
      if (r < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) continue;
        break;
      }
      if (!format[0]) {
        uint32_t f[4] = {};
        if (r == sizeof f) memcpy(f, record.data(), sizeof f);
        if (f[0] != kAudioMagic || !f[1] || !f[2] || !f[3]) {
          logf("ikernel: audio link: the device's first write is not a format");
          break;
        }
        memcpy(format, f, sizeof f);
        may_lag = static_cast<size_t>(f[1]) * f[2] * (f[3] / 8) / 5;
        logf("ikernel: speaker: %u Hz, %u channels, %u bits", f[1], f[2], f[3]);
      } else if (client >= 0 && client_has_format && out.size() <= may_lag) {
        out.insert(out.end(), record.data(), record.data() + r);
      }
    }
  }
  drop_client();
  if (ls >= 0) close(ls);
  close(in);
  return nullptr;
}

}  // namespace

int audio_open(bool cloexec) {
  g_audio_owner = getpid();  // the speaker's server: it, and no other, reports the volume
  // Records, so that a write is taken whole or not at all.
  int pair[2];
  if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) != 0) return -1;
  fcntl(pair[1], F_SETFL, fcntl(pair[1], F_GETFL) | O_NONBLOCK);
  if (!cloexec) fcntl(pair[1], F_SETFD, 0);
  pthread_t t;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  int e = create_host_thread(&t, &attr, audio_main, reinterpret_cast<void*>(static_cast<intptr_t>(pair[0])));
  pthread_attr_destroy(&attr);
  if (e != 0) {
    close(pair[0]);
    close(pair[1]);
    errno = e;
    return -1;
  }
  return pair[1];
}

// ---- the microphone ----

const char* g_mic_socket = nullptr;  // beside the root: app's LocalServerSocket (SO_PEERCRED verified)

constexpr uint32_t kMicMagic = 0x434d4449;  // 'IDMC'
constexpr uint32_t kMicStop = 0x504f5453;   // 'STOP'
constexpr size_t kMicRingCap = 19200;       // 200 ms @ 48 kHz mono 16-bit PCM

bool mic_peer_authorized(uid_t peer_uid, uid_t self_uid) { return peer_uid == self_uid; }

std::mutex g_mic_mu;
int g_mic_fd = -1;
int g_mic_stop_fd = -1;
pthread_t g_mic_thread{};
bool g_mic_thread_running = false;
uint8_t g_mic_ring[kMicRingCap];
size_t g_mic_head = 0;
size_t g_mic_tail = 0;
size_t g_mic_count = 0;

void mic_ring_push(const uint8_t* data, size_t n) {
  if (!n) return;
  std::lock_guard<std::mutex> lock(g_mic_mu);
  if (n >= kMicRingCap) {
    data += n - kMicRingCap;
    memcpy(g_mic_ring, data, kMicRingCap);
    g_mic_head = 0;
    g_mic_tail = 0;
    g_mic_count = kMicRingCap;
    return;
  }
  if (g_mic_count + n > kMicRingCap) {
    size_t drop = (g_mic_count + n) - kMicRingCap;
    g_mic_tail = (g_mic_tail + drop) % kMicRingCap;
    g_mic_count -= drop;
  }
  size_t first = std::min(n, kMicRingCap - g_mic_head);
  memcpy(g_mic_ring + g_mic_head, data, first);
  if (n > first) memcpy(g_mic_ring, data + first, n - first);
  g_mic_head = (g_mic_head + n) % kMicRingCap;
  g_mic_count += n;
}

void* mic_main(void* arg) {
  const int stop_fd = static_cast<int>(reinterpret_cast<intptr_t>(arg));
  const char* path = g_mic_socket;
  if (!path || !path[0]) {
    pollfd w{stop_fd, POLLIN, 0};
    while (poll(&w, 1, -1) < 0 && errno == EINTR) {}
    return nullptr;
  }
  sockaddr_un sa{};
  sa.sun_family = AF_UNIX;
  if (strlen(path) >= sizeof sa.sun_path) {
    logf("ikernel: mic link: socket path too long");
    pollfd w{stop_fd, POLLIN, 0};
    while (poll(&w, 1, -1) < 0 && errno == EINTR) {}
    return nullptr;
  }
  strcpy(sa.sun_path, path);

  uint8_t buf[4096];
  const uid_t self_uid = getuid();
  while (true) {
    {
      pollfd s{stop_fd, POLLIN, 0};
      if (poll(&s, 1, 0) > 0 && (s.revents & (POLLIN | POLLHUP | POLLERR))) break;
    }
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0 || connect(fd, reinterpret_cast<sockaddr*>(&sa), sizeof sa) != 0) {
      if (fd >= 0) close(fd);
      pollfd w{stop_fd, POLLIN, 0};
      if (poll(&w, 1, 100) > 0 && (w.revents & (POLLIN | POLLHUP | POLLERR))) break;
      continue;
    }
    ucred peer{};
    socklen_t len = sizeof peer;
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &len) != 0 ||
        !mic_peer_authorized(peer.uid, self_uid)) {
      logf("ikernel: mic link: rejected unauthorized peer uid=%u", peer.uid);
      close(fd);
      pollfd w{stop_fd, POLLIN, 0};
      if (poll(&w, 1, 200) > 0 && (w.revents & (POLLIN | POLLHUP | POLLERR))) break;
      continue;
    }
    uint32_t hdr[4] = {kMicMagic, 48000, 1, 16};
    if (send(fd, hdr, sizeof hdr, MSG_NOSIGNAL) != static_cast<ssize_t>(sizeof hdr)) {
      close(fd);
      pollfd w{stop_fd, POLLIN, 0};
      if (poll(&w, 1, 100) > 0 && (w.revents & (POLLIN | POLLHUP | POLLERR))) break;
      continue;
    }
    bool stopping = false;
    while (true) {
      pollfd fds[2] = {{stop_fd, POLLIN, 0}, {fd, POLLIN, 0}};
      if (poll(fds, 2, -1) < 0) {
        if (errno == EINTR) continue;
        break;
      }
      if (fds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
        stopping = true;
        break;
      }
      if (fds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
        ssize_t r = recv(fd, buf, sizeof buf, MSG_DONTWAIT);
        if (r > 0) mic_ring_push(buf, static_cast<size_t>(r));
        else if (r == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) break;
      }
    }
    if (stopping) {
      uint32_t stop_msg = kMicStop;
      send(fd, &stop_msg, sizeof stop_msg, MSG_NOSIGNAL | MSG_DONTWAIT);
      close(fd);
      break;
    }
    close(fd);
    pollfd w{stop_fd, POLLIN, 0};
    if (poll(&w, 1, 100) > 0 && (w.revents & (POLLIN | POLLHUP | POLLERR))) break;
  }
  return nullptr;
}

int mic_open(bool cloexec) {
  std::lock_guard<std::mutex> lock(g_mic_mu);
  if (g_mic_fd >= 0) {
    errno = EBUSY;
    return -1;
  }
  int fd = eventfd(0, EFD_NONBLOCK | (cloexec ? EFD_CLOEXEC : 0));
  if (fd < 0) return -1;
  int stop_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  if (stop_fd < 0) {
    close(fd);
    return -1;
  }
  g_mic_head = g_mic_tail = g_mic_count = 0;
  int e = create_host_thread(&g_mic_thread, nullptr, mic_main, reinterpret_cast<void*>(static_cast<intptr_t>(stop_fd)));
  if (e != 0) {
    close(stop_fd);
    close(fd);
    errno = e;
    return -1;
  }
  g_mic_fd = fd;
  g_mic_stop_fd = stop_fd;
  g_mic_thread_running = true;
  return fd;
}

bool is_mic_fd(int fd) {
  if (fd < 0) return false;
  std::lock_guard<std::mutex> lock(g_mic_mu);
  return fd == g_mic_fd;
}

ssize_t mic_read(int fd, void* buf, size_t len) {
  size_t aligned = len & ~size_t(1);
  if (!aligned) return 0;
  std::lock_guard<std::mutex> lock(g_mic_mu);
  if (fd < 0 || fd != g_mic_fd) {
    errno = EBADF;
    return -1;
  }
  if (g_mic_count < 2) {
    errno = EAGAIN;
    return -1;
  }
  size_t avail = g_mic_count & ~size_t(1);
  size_t take = std::min(aligned, avail);
  size_t first = std::min(take, kMicRingCap - g_mic_tail);
  memcpy(buf, g_mic_ring + g_mic_tail, first);
  if (take > first) memcpy(static_cast<uint8_t*>(buf) + first, g_mic_ring, take - first);
  g_mic_tail = (g_mic_tail + take) % kMicRingCap;
  g_mic_count -= take;
  return static_cast<ssize_t>(take);
}

bool mic_close(int fd) {
  if (fd < 0) return false;
  pthread_t t{};
  bool running = false;
  int stop_fd = -1;
  {
    std::lock_guard<std::mutex> lock(g_mic_mu);
    if (fd != g_mic_fd) return false;
    t = g_mic_thread;
    running = g_mic_thread_running;
    stop_fd = g_mic_stop_fd;
  }
  if (stop_fd >= 0) {
    uint64_t one = 1;
    (void)write(stop_fd, &one, sizeof one);
  }
  if (running) pthread_join(t, nullptr);
  std::lock_guard<std::mutex> lock(g_mic_mu);
  if (stop_fd >= 0) close(stop_fd);
  if (g_mic_fd == fd) close(fd);
  g_mic_fd = -1;
  g_mic_stop_fd = -1;
  g_mic_thread_running = false;
  g_mic_head = g_mic_tail = g_mic_count = 0;
  return true;
}

void mic_before_fork() { g_mic_mu.lock(); }

void mic_after_fork(bool child) {
  if (child) {
    if (g_mic_stop_fd >= 0) close(g_mic_stop_fd);
    if (g_mic_fd >= 0) close(g_mic_fd);
    g_mic_fd = -1;
    g_mic_stop_fd = -1;
    g_mic_thread_running = false;
    g_mic_head = g_mic_tail = g_mic_count = 0;
  }
  g_mic_mu.unlock();
}

// ---- the speaker's volume ----

const char* g_volume_socket = nullptr;  // beside the root: the app connects there

std::mutex g_volume_fds_lock;
int g_volume_listener = -1;     // the link's listener, closed in forked children
bool g_volume_opening = false;  // the check and the bind are apart

void volume_before_fork() { g_volume_fds_lock.lock(); }

void volume_after_fork(bool child) {
  if (child && g_volume_listener >= 0) {
    close(g_volume_listener);
    g_volume_listener = -1;
  }
  g_volume_fds_lock.unlock();
}

// The guest's records, to the app that plays the sound: nothing comes back.
void* volume_main(void* arg) {
  const int in = static_cast<int>(reinterpret_cast<intptr_t>(arg));
  int ls = -1;
  if (g_volume_socket) {
    ls = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (ls >= 0) {
      std::lock_guard<std::mutex> hold(g_volume_fds_lock);
      g_volume_listener = ls;
    }
    sockaddr_un sa{};
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof sa.sun_path, "%s", g_volume_socket);
    // A socket an earlier boot left is replaced only if nothing answers at it.
    auto bind_here = [&]() {
      if (bind(ls, reinterpret_cast<sockaddr*>(&sa), sizeof sa) == 0) return listen(ls, 1) == 0;
      if (errno != EADDRINUSE) return false;
      // One process at a time: the check and the unlink would race otherwise.
      std::string lock_path = std::string(g_volume_socket) + ".lock";
      int lf = open(lock_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
      if (lf >= 0) flock(lf, LOCK_EX);
      bool taken = bind(ls, reinterpret_cast<sockaddr*>(&sa), sizeof sa) == 0;
      if (!taken && errno == EADDRINUSE) {
        struct stat st{};
        if (lstat(g_volume_socket, &st) == 0 && S_ISSOCK(st.st_mode)) {
          int probe = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
          bool alive = probe >= 0 && connect(probe, reinterpret_cast<sockaddr*>(&sa), sizeof sa) == 0;
          if (probe >= 0) close(probe);
          if (!alive) {  // a leftover, not a listener that serves the app
            unlink(g_volume_socket);
            taken = bind(ls, reinterpret_cast<sockaddr*>(&sa), sizeof sa) == 0;
          }
        }
      }
      if (taken) taken = listen(ls, 1) == 0;  // under the lock: another process waits for it
      if (lf >= 0) {
        flock(lf, LOCK_UN);
        close(lf);
      }
      return taken;
    };
    if (ls < 0 || !bind_here()) {
      logf("ikernel: volume link: cannot listen on %s: errno %d", g_volume_socket, errno);
      std::lock_guard<std::mutex> hold(g_volume_fds_lock);
      if (g_volume_listener == ls) g_volume_listener = -1;
      if (ls >= 0) close(ls);
      ls = -1;
    } else {
      std::lock_guard<std::mutex> hold(g_volume_fds_lock);
      g_volume_opening = false;
      logf("ikernel: volume link on %s", g_volume_socket);
    }
  }
  if (ls < 0) {
    std::lock_guard<std::mutex> hold(g_volume_fds_lock);
    g_volume_opening = false;  // no socket at all: the name is free again
  }
  int client = -1;
  int polled_client = -1;
  uint8_t record[8];
  uint8_t last[8];  // the guest's latest, for a client that comes
  bool have_last = false;
  uint8_t pending[8];  // what the app's socket could not take yet
  bool have_pending = false;
  uint8_t inrec[8];    // from the app, kept while it is partial
  int have_in = 0;
  while (true) {
    polled_client = client;
    pollfd fds[3] = {{in, POLLIN, 0}, {ls, POLLIN, 0},
                     {client, static_cast<short>(POLLIN | POLLHUP | POLLERR | (have_pending ? POLLOUT : 0)), 0}};
    if (poll(fds, 3, -1) < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (ls >= 0 && (fds[1].revents & POLLIN)) {
      int fd = accept4(ls, nullptr, nullptr, SOCK_CLOEXEC);
      if (fd >= 0) {
        ucred peer{};
        socklen_t len = sizeof peer;
        // The app's user and no other: the socket is in the app's own directory.
        if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &len) != 0 || peer.uid != getuid()) {
          close(fd);
        } else {
          if (client >= 0) close(client);
          client = fd;
          have_pending = false;  // what the last client could not take is not this one's
          have_in = 0;
          fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
          // What iOS has now: a link that comes back must not wait for a change.
          if (have_last) send(client, last, sizeof last, MSG_DONTWAIT | MSG_NOSIGNAL);
        }
      }
    }
    if (fds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
      ssize_t n = read(in, record, sizeof record);
      if (n == 0) break;  // the driver closed the device: nothing left to relay
      if (n < 0 && errno != EAGAIN && errno != EINTR) continue;
      if (n == static_cast<ssize_t>(sizeof record)) {
        uint32_t magic;
        memcpy(&magic, record, 4);
        if (magic == kVolumeMagic) {
          memcpy(last, record, sizeof last);
          have_last = true;
        }
        // Never wait on the app: a record it cannot take now is the app's to miss, not the
        // driver's to stall on.
        if (magic == kVolumeMagic) {
          if (send(client, record, sizeof record, MSG_DONTWAIT | MSG_NOSIGNAL) < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
              memcpy(pending, record, sizeof pending);  // sent when the socket takes it
              have_pending = true;
            } else {
              close(client);
              client = -1;
            }
          } else {
            have_pending = false;  // this one is newer than what waited
          }
        }
      }
    }
    if (client >= 0 && client == polled_client && (fds[2].revents & POLLIN)) {
      ssize_t n = recv(client, inrec + have_in, sizeof inrec - have_in, MSG_DONTWAIT);
      if (n > 0) {
        have_in += static_cast<int>(n);
        if (have_in == static_cast<int>(sizeof inrec)) {
          uint32_t magic;
          memcpy(&magic, inrec, 4);
          // A volume the phone set goes to the guest, which applies it to iOS's own.
          if (magic == kVolumeMagic) send(in, inrec, sizeof inrec, MSG_DONTWAIT | MSG_NOSIGNAL);
          have_in = 0;
        }
      } else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
        close(client);
        client = -1;
        have_in = 0;
      }
    }
    if (client >= 0 && client == polled_client && have_pending && (fds[2].revents & POLLOUT)) {
      if (send(client, pending, sizeof pending, MSG_DONTWAIT | MSG_NOSIGNAL) >= 0) have_pending = false;
    }
    if (client >= 0 && client == polled_client && (fds[2].revents & (POLLHUP | POLLERR))) {
      close(client);  // the client the poll looked at, not one taken since
      client = -1;
    }
  }
  if (client >= 0) close(client);
  {
    std::lock_guard<std::mutex> hold(g_volume_fds_lock);
    if (g_volume_listener == ls) g_volume_listener = -1;
    if (ls >= 0) close(ls);
  }
  close(in);
  return nullptr;
}

int volume_open(bool cloexec) {
  // The volume is the speaker's, and only the process that serves the speaker reports it: an
  // identity by what a process holds, not by a path a guest could put a file at.
  if (g_audio_owner == 0 || getpid() != g_audio_owner) {
    errno = EPERM;
    return -1;
  }
  {
    std::lock_guard<std::mutex> hold(g_volume_fds_lock);
    if (g_volume_listener >= 0 || g_volume_opening) {  // a second open would take the socket
      errno = EBUSY;
      return -1;
    }
    g_volume_opening = true;
  }
  int pair[2];
  if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) != 0) {
    std::lock_guard<std::mutex> hold(g_volume_fds_lock);
    g_volume_opening = false;
    return -1;
  }
  fcntl(pair[1], F_SETFL, fcntl(pair[1], F_GETFL) | O_NONBLOCK);
  if (!cloexec) fcntl(pair[1], F_SETFD, 0);
  pthread_t t;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  int e = create_host_thread(&t, &attr, volume_main, reinterpret_cast<void*>(static_cast<intptr_t>(pair[0])));
  pthread_attr_destroy(&attr);
  if (e != 0) {
    close(pair[0]);
    close(pair[1]);
    {
      std::lock_guard<std::mutex> hold(g_volume_fds_lock);
      g_volume_opening = false;
    }
    errno = e;
    return -1;
  }
  return pair[1];
}

void start() {
  if (g_port <= 0 || g_started.exchange(true)) return;
  pthread_t t;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  create_host_thread(&t, &attr, listen_main, nullptr);
  pthread_attr_destroy(&attr);
}

bool serve_battery(const char* path) {
  int fd = listen_unix(path, "battery");
  if (fd < 0) return false;
  pthread_t t;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  g_battery_listener = fd;
  int err = create_host_thread(&t, &attr, battery_main, nullptr);
  pthread_attr_destroy(&attr);
  if (err != 0) {
    logf("ikernel: battery link: cannot start listener: errno %d", err);
    close(fd);
    g_battery_listener = -1;
    unlink(path);
    return false;
  }
  return true;
}

void battery_before_fork() { g_battery_fds_lock.lock(); }

void battery_after_fork(bool child) {
  if (child) {
    if (g_battery_client >= 0) close(g_battery_client);
    if (g_battery_listener >= 0) close(g_battery_listener);
    g_battery_client = g_battery_listener = -1;
  }
  g_battery_fds_lock.unlock();
}

bool serve_wifi(const char* path) {
  int fd = listen_unix(path, "wifi");
  if (fd < 0) return false;
  pthread_t t;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  g_wifi_listener = fd;
  int err = create_host_thread(&t, &attr, wifi_main, nullptr);
  pthread_attr_destroy(&attr);
  if (err != 0) {
    logf("ikernel: wifi link: cannot start listener: errno %d", err);
    close(fd);
    g_wifi_listener = -1;
    unlink(path);
    return false;
  }
  return true;
}

void wifi_before_fork() { g_wifi_fds_lock.lock(); }

void wifi_after_fork(bool child) {
  if (child) {
    if (g_wifi_client >= 0) close(g_wifi_client);
    if (g_wifi_listener >= 0) close(g_wifi_listener);
    g_wifi_client = g_wifi_listener = -1;
  }
  g_wifi_fds_lock.unlock();
}

bool serve_torch(const char* path) {
  int fd = listen_unix(path, "torch");
  if (fd < 0) return false;
  int wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  if (wake < 0) {
    logf("ikernel: torch link: cannot create eventfd: errno %d", errno);
    close(fd);
    unlink(path);
    return false;
  }
  g_torch_stop.store(false, std::memory_order_release);
  g_torch_watch_start_gen = torch::cmd_generation()->load(std::memory_order_acquire);
  g_torch_listener = fd;
  g_torch_wake = wake;
  pthread_t wt;
  int err = create_host_thread(&wt, nullptr, torch_cmd_watch, reinterpret_cast<void*>(static_cast<intptr_t>(wake)));
  if (err != 0) {
    logf("ikernel: torch link: cannot start watcher: errno %d", err);
    close(wake);
    close(fd);
    g_torch_listener = g_torch_wake = -1;
    unlink(path);
    return false;
  }
  pthread_t t;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  err = create_host_thread(&t, &attr, torch_main, nullptr);
  pthread_attr_destroy(&attr);
  if (err != 0) {
    logf("ikernel: torch link: cannot start listener: errno %d", err);
    g_torch_stop.store(true, std::memory_order_release);
    torch::wake_cmd_watchers();
    pthread_join(wt, nullptr);
    close(wake);
    close(fd);
    g_torch_listener = g_torch_wake = -1;
    unlink(path);
    return false;
  }
  torch::set_bridge_enabled();
  pthread_detach(wt);
  return true;
}

void TorchSession::clear_owner_watch() {
  if (owner_pidfd >= 0) {
    std::lock_guard<std::mutex> hold(g_torch_fds_lock);
    close(owner_pidfd);
    if (g_torch_owner_pidfd == owner_pidfd) g_torch_owner_pidfd = -1;
    owner_pidfd = -1;
  }
  watched_pid = 0;
}

// Tracks the owning guest process via pidfd so SIGKILL turns the LED off even before the
// parent reaps the child. Returns false if the owner has already died and been released.
bool TorchSession::sync_owner_watch(uint32_t op, int32_t owner_pid) {
  if (op != torch::kRequestOn || owner_pid <= 0 || owner_pid == self_host_pid) {
    clear_owner_watch();
    return true;
  }
  if (owner_pid == watched_pid && owner_pidfd >= 0) return true;
  clear_owner_watch();
  if (allow_pidfd) {
    std::lock_guard<std::mutex> hold(g_torch_fds_lock);
    int pfd = pidfd::open(owner_pid);
    if (pfd >= 0) {
      owner_pidfd = pfd;
      if (ls >= 0 && ls == g_torch_listener) g_torch_owner_pidfd = pfd;
      watched_pid = owner_pid;
      return true;
    }
    if (errno == ENOSYS) allow_pidfd = false;
  }
  // Without pidfds, the regular reaper releases the owner. Also catch an
  // already reaped owner when resyncing the link.
  if (kill(owner_pid, 0) < 0 && errno == ESRCH) {
    torch::release_process(owner_pid);
    return false;
  }
  return true;
}

void TorchSession::drop_client() {
  if (client < 0) return;
  {
    std::lock_guard<std::mutex> hold(g_torch_fds_lock);
    close(client);
    if (g_torch_client == client) g_torch_client = -1;
    client = -1;
  }
  have = 0;
  torch::report_disconnect();
}

// Forwards only undelivered guest command generations (gen != sent_cmd_gen) so a
// reconnect never replays an already-applied OFF or ON over later Android torch changes.
void TorchSession::send_desired() {
  for (int tries = 0; tries < 4; ++tries) {
    uint32_t op = torch::kRequestOff;
    float level = 0.0f;
    uint32_t gen = 0;
    int32_t owner_pid = 0;
    if (!torch::desired(&op, &level, &gen, &owner_pid)) {
      clear_owner_watch();
      return;
    }
    if (!sync_owner_watch(op, owner_pid)) continue;
    if (client < 0 || gen == sent_cmd_gen) return;
    torch::Request req{torch::kRequestMagic, op, op == torch::kRequestOn ? level : 0.0f};
    if (!write_all(client, &req, sizeof req)) {
      drop_client();
      return;
    }
    sent_cmd_gen = gen;
    return;
  }
}

bool TorchSession::handle_poll(short ls_revents, short wake_revents, short client_revents,
                               short owner_revents, int polled_client, int polled_owner_pidfd,
                               int32_t polled_owner_pid) {
  static_assert(sizeof(rec) == sizeof(torch::Status));
  // Handle owner death first using the PID captured for this poll() call, before any
  // command wake or accept event can call send_desired() and replace watched_pid.
  if (polled_owner_pidfd >= 0 && (owner_revents & (POLLIN | POLLHUP | POLLERR))) {
    clear_owner_watch();
    torch::release_process(polled_owner_pid);
    send_desired();
  }
  if (ls >= 0 && (ls_revents & POLLIN)) {
    int fd = -1;
    {
      std::lock_guard<std::mutex> hold(g_torch_fds_lock);
      fd = accept4(ls, nullptr, nullptr, SOCK_CLOEXEC);
      if (fd < 0) {
        if (errno != EINTR && errno != EAGAIN) return false;
      } else {
        ucred peer{};
        socklen_t len = sizeof peer;
        if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &len) == 0 && peer.uid == uid) {
          timeval tv{2, 0};
          setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
          if (client >= 0) close(client);
          client = fd;
          if (ls == g_torch_listener) g_torch_client = fd;
          have = 0;
        } else {
          close(fd);
          fd = -1;
        }
      }
    }
    if (fd >= 0) send_desired();
  }
  if (wake >= 0 && (wake_revents & POLLIN)) {
    uint64_t val = 0;
    while (read(wake, &val, sizeof val) > 0) {}
    send_desired();
  }
  if (polled_client >= 0 && client == polled_client &&
      (client_revents & (POLLIN | POLLHUP | POLLERR))) {
    while (client >= 0) {
      ssize_t r = recv(client, rec + have, sizeof rec - have, MSG_DONTWAIT);
      if (r == 0) {
        drop_client();
        break;
      }
      if (r < 0) {
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
        drop_client();
        break;
      }
      have += static_cast<size_t>(r);
      if (have < sizeof rec) continue;
      have = 0;
      torch::Status st{};
      memcpy(&st, rec, sizeof st);
      if (!torch::valid_status(st)) {
        drop_client();
        break;
      }
      torch::report_status(st);
    }
  }
  return true;
}

void TorchSession::shutdown() {
  clear_owner_watch();
  drop_client();
}

void torch_before_fork() { g_torch_fds_lock.lock(); }

void torch_after_fork(bool child) {
  if (child) {
    if (g_torch_client >= 0) close(g_torch_client);
    if (g_torch_listener >= 0) close(g_torch_listener);
    if (g_torch_wake >= 0) close(g_torch_wake);
    if (g_torch_owner_pidfd >= 0) close(g_torch_owner_pidfd);
    g_torch_client = g_torch_listener = g_torch_wake = g_torch_owner_pidfd = -1;
  }
  g_torch_fds_lock.unlock();
}

void set_input_sink(InputSink sink) { g_sink.store(sink); }

void power(bool on) {
  pthread_mutex_lock(&g_lock);
  g_power = on;
  pthread_cond_broadcast(&g_cond);
  pthread_mutex_unlock(&g_lock);
}

void sensor_interval(Sensor sensor, uint32_t us) {
  pthread_mutex_lock(&g_lock);
  g_sensor_us[sensor] = us;
  pthread_cond_broadcast(&g_cond);
  pthread_mutex_unlock(&g_lock);
}

void set_scanout(bool (*lock)(Picture*), void (*unlock)()) {
  g_scanout_lock.store(lock);
  g_scanout_unlock.store(unlock);
}

void changed(bool shown_by_host) {
  if (g_port <= 0) return;
  start();
  pthread_mutex_lock(&g_lock);
  ++g_changes;
  if (shown_by_host) ++g_host_changes;
  pthread_cond_broadcast(&g_cond);
  pthread_mutex_unlock(&g_lock);
}

}  // namespace idroid::hostlink
