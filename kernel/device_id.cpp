// SPDX-License-Identifier: GPL-3.0-or-later

#include "device_id.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "log.h"
#include "path.h"

namespace idroid::device_id {
namespace {

constexpr char kRelPath[] = "/private/var/db/idroid/device-identity";
constexpr char kLockRelPath[] = "/private/var/db/idroid/.device-identity.lock";
constexpr char kSerialFirst[] = "CDFGHJKMNP";
constexpr char kSerialChars[] = "0123456789ACDEFGHJKLMNPQRTUVWXYZ";

constexpr uint8_t kFallbackUuid[16] = {
    0x6B, 0x0E, 0x3C, 0x9A, 0x1D, 0x27, 0x4F, 0x2A,
    0x9C, 0x11, 0xD2, 0x7A, 0x00, 0x00, 0x00, 0x01,
};
constexpr char kFallbackUuidStr[] = "6B0E3C9A-1D27-4F2A-9C11-D27A00000001";
constexpr uint8_t kFallbackMacUuid[16] = {
    0x6B, 0x0E, 0x3C, 0x9A, 0xDA, 0xC0, 0x4F, 0x2A,
    0x9C, 0x11, 0xDA, 0xC0, 0x00, 0x00, 0x00, 0x01,
};
constexpr char kFallbackMacUuidStr[] = "6B0E3C9A-DAC0-4F2A-9C11-DAC000000001";
constexpr uint8_t kFallbackMacWifi[6] = {0x02, 0xd2, 0x7a, 0x00, 0x00, 0x01};
constexpr uint8_t kFallbackMacBt[6] = {0x02, 0xd2, 0x7a, 0x00, 0x00, 0x02};
constexpr uint8_t kFallbackMacEth[6] = {0x02, 0xd2, 0x7a, 0x00, 0x00, 0x03};

Data g_data;
bool g_active = false;
bool g_read_failed = false;

bool fill_random(uint8_t* dst, size_t len) {
  size_t done = 0;
  while (done < len) {
    ssize_t n = getrandom(dst + done, len - done, 0);
    if (n > 0) {
      done += static_cast<size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) continue;
    break;
  }
  if (done == len) return true;
  int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  while (done < len) {
    ssize_t n = read(fd, dst + done, len - done);
    if (n > 0) {
      done += static_cast<size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) continue;
    close(fd);
    return false;
  }
  close(fd);
  return true;
}

bool random_choice(const char* alphabet, size_t count, char* out) {
  const uint32_t limit = 256u - (256u % static_cast<uint32_t>(count));
  uint8_t b = 0;
  for (;;) {
    if (!fill_random(&b, 1)) return false;
    if (b < limit) {
      *out = alphabet[b % count];
      return true;
    }
  }
}

bool generate_alpha_code(size_t len, char* dst) {
  if (!random_choice(kSerialFirst, sizeof(kSerialFirst) - 1, &dst[0])) return false;
  for (size_t i = 1; i < len; ++i) {
    if (!random_choice(kSerialChars, sizeof(kSerialChars) - 1, &dst[i])) return false;
  }
  dst[len] = '\0';
  return true;
}

void format_uuid(const uint8_t b[16], char out[37]) {
  snprintf(out, 37,
           "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
           b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
           b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
}

bool generate_uuid_v4(uint8_t bytes[16], char str[37]) {
  if (!fill_random(bytes, 16)) return false;
  bytes[6] = static_cast<uint8_t>((bytes[6] & 0x0Fu) | 0x40u);  // RFC 4122 version 4
  bytes[8] = static_cast<uint8_t>((bytes[8] & 0x3Fu) | 0x80u);  // RFC 4122 variant 1
  format_uuid(bytes, str);
  return true;
}

int hex_val(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1;
}

bool parse_code(const char* s, size_t n, char* dst, size_t cap) {
  if (n == 0 || n >= cap) return false;
  for (size_t i = 0; i < n; ++i) {
    unsigned char c = static_cast<unsigned char>(s[i]);
    if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'))) return false;
    dst[i] = static_cast<char>(toupper(c));
  }
  dst[n] = '\0';
  return true;
}

bool parse_uuid(const char* s, size_t n, uint8_t bytes[16], char str[37]) {
  if (n != 36) return false;
  size_t bi = 0;
  bool all_zero = true;
  for (size_t i = 0; i < 36;) {
    if (i == 8 || i == 13 || i == 18 || i == 23) {
      if (s[i] != '-') return false;
      ++i;
      continue;
    }
    int hi = hex_val(s[i]);
    int lo = hex_val(s[i + 1]);
    if (hi < 0 || lo < 0 || bi >= 16) return false;
    uint8_t v = static_cast<uint8_t>((hi << 4) | lo);
    bytes[bi++] = v;
    if (v != 0) all_zero = false;
    i += 2;
  }
  if (bi != 16 || all_zero) return false;
  format_uuid(bytes, str);
  return true;
}

bool parse_ecid(const char* s, size_t n, uint64_t* out) {
  if (n == 0 || n > 16) return false;
  uint64_t v = 0;
  for (size_t i = 0; i < n; ++i) {
    int d = hex_val(s[i]);
    if (d < 0) return false;
    v = (v << 4) | static_cast<uint64_t>(d);
  }
  if (v == 0) return false;
  *out = v;
  return true;
}

bool parse_mac(const char* s, size_t n, uint8_t out[6]) {
  if (n != 17) return false;
  bool all_zero = true;
  for (int i = 0; i < 6; ++i) {
    if (i > 0 && s[i * 3 - 1] != ':') return false;
    int hi = hex_val(s[i * 3]);
    int lo = hex_val(s[i * 3 + 1]);
    if (hi < 0 || lo < 0) return false;
    out[i] = static_cast<uint8_t>((hi << 4) | lo);
    if (out[i] != 0) all_zero = false;
  }
  if (all_zero || (out[0] & 0x01u) != 0) return false;  // reject zero / multicast
  return true;
}

void trim(const char*& p, size_t& n) {
  while (n > 0 && (*p == ' ' || *p == '\t' || *p == '\r')) {
    ++p;
    --n;
  }
  while (n > 0 && (p[n - 1] == ' ' || p[n - 1] == '\t' || p[n - 1] == '\r')) {
    --n;
  }
}

bool ensure_dir(const char* dir) {
  struct stat st;
  if (stat(dir, &st) == 0) return S_ISDIR(st.st_mode);
  if (mkdir(dir, 0755) != 0 && errno != EEXIST) return false;
  (void)chmod(dir, 0755);
  return true;
}

bool write_file_atomic(const char* dst, const char* data, size_t len) {
  char tmp[path::kMax + 64];
  int n = snprintf(tmp, sizeof tmp, "%s.tmp.XXXXXX", dst);
  if (n <= 0 || static_cast<size_t>(n) >= sizeof tmp) return false;
  int fd = mkstemp(tmp);
  if (fd < 0) return false;
  (void)fchmod(fd, 0644);
  size_t off = 0;
  while (off < len) {
    ssize_t w = write(fd, data + off, len - off);
    if (w < 0) {
      if (errno == EINTR) continue;
      int err = errno;
      close(fd);
      unlink(tmp);
      errno = err;
      return false;
    }
    off += static_cast<size_t>(w);
  }
  bool synced = (fsync(fd) == 0);
  int sync_err = synced ? 0 : errno;
  bool closed = (close(fd) == 0);
  int close_err = closed ? 0 : errno;
  if (!synced || !closed) {
    unlink(tmp);
    errno = !synced ? sync_err : close_err;
    return false;
  }
  if (rename(tmp, dst) != 0) {
    int err = errno;
    unlink(tmp);
    errno = err;
    return false;
  }
  return true;
}

void ensure_xart_gigalocker(const char* uuid) {
  char xarts_dir[path::kMax];
  if (path::resolve("/private/xarts", true, xarts_dir) != 0) return;
  struct stat st;
  if (stat(xarts_dir, &st) != 0 || !S_ISDIR(st.st_mode)) return;
  char gl_path[path::kMax + 64];
  int n = snprintf(gl_path, sizeof gl_path, "%s/%s.gl", xarts_dir, uuid);
  if (n <= 0 || static_cast<size_t>(n) >= sizeof gl_path) return;
  int fd = open(gl_path, O_CREAT | O_WRONLY | O_CLOEXEC, 0644);
  if (fd >= 0) {
    (void)fchmod(fd, 0644);
    close(fd);
  }
}

}  // namespace

bool generate(Data* out) {
  if (!out) return false;
  Data d{};
  if (!generate_alpha_code(12, d.serial)) return false;
  if (!generate_alpha_code(17, d.mlb)) return false;
  if (!generate_uuid_v4(d.uuid_bytes, d.uuid_str)) return false;
  for (;;) {
    uint8_t eb[8] = {};
    if (!fill_random(eb, sizeof eb)) return false;
    uint64_t v = 0;
    for (int i = 0; i < 6; ++i) v |= static_cast<uint64_t>(eb[i]) << (i * 8);
    if (v != 0) {
      d.ecid = v;
      break;
    }
  }
  for (;;) {
    if (!fill_random(d.mac_wifi, 6)) return false;
    d.mac_wifi[0] = static_cast<uint8_t>((d.mac_wifi[0] & 0xFCu) | 0x02u);
    if (d.mac_wifi[1] || d.mac_wifi[2] || d.mac_wifi[3] || d.mac_wifi[4] || d.mac_wifi[5]) break;
  }
  memcpy(d.mac_bt, d.mac_wifi, 6);
  d.mac_bt[5] = static_cast<uint8_t>(d.mac_wifi[5] + 1);
  memcpy(d.mac_eth, d.mac_wifi, 6);
  d.mac_eth[5] = static_cast<uint8_t>(d.mac_wifi[5] + 2);
  *out = d;
  return true;
}

bool format(const Data& id, char* out, size_t cap) {
  int n = snprintf(
      out, cap,
      "serial=%s\n"
      "mlb=%s\n"
      "uuid=%s\n"
      "ecid=%016llX\n"
      "mac_wifi=%02X:%02X:%02X:%02X:%02X:%02X\n"
      "mac_bt=%02X:%02X:%02X:%02X:%02X:%02X\n"
      "mac_eth=%02X:%02X:%02X:%02X:%02X:%02X\n",
      id.serial, id.mlb, id.uuid_str, static_cast<unsigned long long>(id.ecid),
      id.mac_wifi[0], id.mac_wifi[1], id.mac_wifi[2], id.mac_wifi[3], id.mac_wifi[4], id.mac_wifi[5],
      id.mac_bt[0], id.mac_bt[1], id.mac_bt[2], id.mac_bt[3], id.mac_bt[4], id.mac_bt[5],
      id.mac_eth[0], id.mac_eth[1], id.mac_eth[2], id.mac_eth[3], id.mac_eth[4], id.mac_eth[5]);
  return n > 0 && static_cast<size_t>(n) < cap;
}

bool parse(const char* text, size_t len, Data* out) {
  if (!text || !out) return false;
  Data d{};
  bool have_serial = false, have_mlb = false, have_uuid = false, have_ecid = false;
  bool have_wifi = false, have_bt = false, have_eth = false;

  const char* cur = text;
  const char* end = text + len;
  while (cur < end) {
    const char* nl = static_cast<const char*>(memchr(cur, '\n', static_cast<size_t>(end - cur)));
    const char* line_end = nl ? nl : end;
    const char* lp = cur;
    size_t ln = static_cast<size_t>(line_end - lp);
    cur = nl ? nl + 1 : end;
    trim(lp, ln);
    if (ln == 0 || lp[0] == '#') continue;
    const char* eq = static_cast<const char*>(memchr(lp, '=', ln));
    if (!eq) continue;
    const char* kp = lp;
    size_t kn = static_cast<size_t>(eq - lp);
    const char* vp = eq + 1;
    size_t vn = static_cast<size_t>((lp + ln) - vp);
    trim(kp, kn);
    trim(vp, vn);

    auto key_eq = [&](const char* lit) {
      return strlen(lit) == kn && memcmp(kp, lit, kn) == 0;
    };
    if (key_eq("serial")) {
      if (!parse_code(vp, vn, d.serial, sizeof d.serial)) return false;
      have_serial = true;
    } else if (key_eq("mlb")) {
      if (!parse_code(vp, vn, d.mlb, sizeof d.mlb)) return false;
      have_mlb = true;
    } else if (key_eq("uuid")) {
      if (!parse_uuid(vp, vn, d.uuid_bytes, d.uuid_str)) return false;
      have_uuid = true;
    } else if (key_eq("ecid")) {
      if (!parse_ecid(vp, vn, &d.ecid)) return false;
      have_ecid = true;
    } else if (key_eq("mac_wifi")) {
      if (!parse_mac(vp, vn, d.mac_wifi)) return false;
      have_wifi = true;
    } else if (key_eq("mac_bt")) {
      if (!parse_mac(vp, vn, d.mac_bt)) return false;
      have_bt = true;
    } else if (key_eq("mac_eth")) {
      if (!parse_mac(vp, vn, d.mac_eth)) return false;
      have_eth = true;
    }
  }
  if (!have_serial || !have_mlb || !have_uuid || !have_ecid || !have_wifi || !have_bt || !have_eth) {
    return false;
  }
  *out = d;
  return true;
}

enum class LoadStatus { kOk, kNotFound, kMalformed, kIoError };

LoadStatus load_file(const char* file_path, Data* out) {
  int fd = open(file_path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return errno == ENOENT ? LoadStatus::kNotFound : LoadStatus::kIoError;
  char buf[4096];
  size_t total = 0;
  for (;;) {
    if (total == sizeof buf) {
      close(fd);
      return LoadStatus::kMalformed;
    }
    ssize_t n = read(fd, buf + total, sizeof buf - total);
    if (n > 0) {
      total += static_cast<size_t>(n);
      continue;
    }
    if (n == 0) break;
    if (errno == EINTR) continue;
    int err = errno;
    close(fd);
    errno = err;
    return LoadStatus::kIoError;
  }
  close(fd);
  if (total == 0 || !parse(buf, total, out)) return LoadStatus::kMalformed;
  return LoadStatus::kOk;
}

int acquire_lock(const char* lock_path) {
  int fd = open(lock_path, O_CREAT | O_RDWR | O_CLOEXEC, 0644);
  if (fd < 0) return -1;
  (void)fchmod(fd, 0644);
  while (flock(fd, LOCK_EX) != 0) {
    if (errno == EINTR) continue;
    int err = errno;
    close(fd);
    errno = err;
    return -1;
  }
  return fd;
}

void release_lock(int fd) {
  if (fd < 0) return;
  (void)flock(fd, LOCK_UN);
  close(fd);
}

void init(bool* created) {
  if (created) *created = false;
  g_active = false;
  g_read_failed = false;
  g_data = Data{};

  char hp[path::kMax];
  if (path::resolve(kRelPath, true, hp) != 0) return;

  Data loaded{};
  LoadStatus st = load_file(hp, &loaded);
  if (st == LoadStatus::kOk) {
    g_data = loaded;
    g_active = true;
    ensure_xart_gigalocker(g_data.uuid_str);
    return;
  }
  if (st == LoadStatus::kIoError) {
    g_read_failed = true;
    logf("ikernel: cannot read device identity at %s (errno %d); preserving file", hp, errno);
    return;
  }

  // Only create a persisted identity when the root actually has a Data volume (/private/var).
  // Synthetic test roots (e.g. iokittest) without /private/var keep their registry defaults.
  char var_dir[path::kMax];
  if (path::resolve("/private/var", true, var_dir) != 0) return;
  struct stat vst;
  if (stat(var_dir, &vst) != 0 || !S_ISDIR(vst.st_mode)) return;

  char db_dir[path::kMax];
  char idroid_dir[path::kMax];
  char lock_path[path::kMax];
  if (path::resolve("/private/var/db", true, db_dir) != 0 ||
      path::resolve("/private/var/db/idroid", true, idroid_dir) != 0 ||
      path::resolve(kLockRelPath, true, lock_path) != 0 ||
      !ensure_dir(db_dir) || !ensure_dir(idroid_dir)) {
    logf("ikernel: cannot prepare device identity directory under %s; keeping legacy identity", var_dir);
    return;
  }

  int lock_fd = acquire_lock(lock_path);
  if (lock_fd < 0) {
    logf("ikernel: cannot lock %s (errno %d); keeping legacy identity", lock_path, errno);
    return;
  }

  // Re-check under the lock so concurrent initializers reload the winning identity and
  // transient read failures never overwrite an existing file.
  st = load_file(hp, &loaded);
  if (st == LoadStatus::kOk) {
    release_lock(lock_fd);
    g_data = loaded;
    g_active = true;
    ensure_xart_gigalocker(g_data.uuid_str);
    return;
  }
  if (st == LoadStatus::kIoError) {
    int err = errno;
    release_lock(lock_fd);
    g_read_failed = true;
    logf("ikernel: cannot read device identity at %s under lock (errno %d); preserving file", hp, err);
    return;
  }

  Data fresh{};
  char text[512];
  if (!generate(&fresh) || !format(fresh, text, sizeof text) ||
      !write_file_atomic(hp, text, strlen(text))) {
    int err = errno;
    release_lock(lock_fd);
    logf("ikernel: cannot persist device identity at %s (errno %d); keeping legacy identity", hp, err);
    return;
  }

  release_lock(lock_fd);
  g_data = fresh;
  g_active = true;
  ensure_xart_gigalocker(g_data.uuid_str);
  if (created) *created = true;
}

bool sync_mobilegestalt_cache(const char* root) {
  if (!g_active || !root || !*root) return false;
  std::string d(root);
  while (d.size() > 1 && d.back() == '/') d.pop_back();
  size_t slash = d.find_last_of('/');
  if (slash != std::string::npos) d.resize(slash ? slash : 1);
  else d = ".";
  const std::string marker = (d == "/" ? "" : d) + "/device-identity.applied";

  char want[96];
  snprintf(want, sizeof want, "%s %s\n", g_data.serial, g_data.uuid_str);

  char last[96] = {};
  if (FILE* f = fopen(marker.c_str(), "r")) {
    if (!fgets(last, sizeof last, f)) last[0] = '\0';
    fclose(f);
  }
  if (strcmp(last, want) == 0) return false;

  const std::string cache = std::string(root) +
      "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache"
      "/Library/Caches/com.apple.MobileGestalt.plist";
  if (unlink(cache.c_str()) == 0 || errno == ENOENT) {
    return write_file_atomic(marker.c_str(), want, strlen(want));
  }
  return false;
}

void reset_for_test() {
  g_active = false;
  g_read_failed = false;
  g_data = Data{};
}

bool active() { return g_active; }
bool read_failed() { return g_read_failed; }
const Data& get() { return g_data; }
const char* serial(bool is_mac, bool is_pad) {
  if (g_active) return g_data.serial;
  if (is_mac) return "C02MAC00IDRD";
  if (is_pad) return "F2LXJ0NN0J31";
  return "F2LXJ0NN0D27";
}
const char* mlb() { return g_active ? g_data.mlb : "C07D27000000000AB"; }
const char* uuid_str(bool is_mac) {
  if (g_active) return g_data.uuid_str;
  return is_mac ? kFallbackMacUuidStr : kFallbackUuidStr;
}
const uint8_t* uuid_bytes(bool is_mac) {
  if (g_active) return g_data.uuid_bytes;
  return is_mac ? kFallbackMacUuid : kFallbackUuid;
}
uint64_t ecid() { return g_active ? g_data.ecid : 0x001A2B3C4D5E6F70ULL; }
const uint8_t* mac_wifi() { return g_active ? g_data.mac_wifi : kFallbackMacWifi; }
const uint8_t* mac_bt() { return g_active ? g_data.mac_bt : kFallbackMacBt; }
const uint8_t* mac_eth() { return g_active ? g_data.mac_eth : kFallbackMacEth; }

}  // namespace idroid::device_id
