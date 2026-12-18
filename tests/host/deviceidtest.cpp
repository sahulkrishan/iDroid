// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of kernel/device_id: clean-room per-installation identity generation,
// parsing/formatting validation, atomic persistence on /private/var, xART gigalocker
// creation, uniqueness across roots, and per-boot session UUID rotation.
//   scripts/test-host.sh
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../../kernel/device_id.h"
#include "../../kernel/path.h"

namespace idroid {
uint32_t g_log_mask = 0;
void logf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc(10, stderr);
}
[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  abort();
}
}  // namespace idroid

using namespace idroid;

static int failures;

static void check(bool ok, const char* what) {
  if (!ok) {
    fprintf(stderr, "FAIL %s\n", what);
    ++failures;
  } else {
    printf("ok %s\n", what);
  }
}

static bool is_uuid_v4(const char* s) {
  if (!s || strlen(s) != 36) return false;
  if (s[8] != '-' || s[13] != '-' || s[18] != '-' || s[23] != '-') return false;
  if (s[14] != '4') return false;
  char v = s[19];
  return v == '8' || v == '9' || v == 'A' || v == 'B';
}

static bool is_laa_unicast(const uint8_t m[6]) {
  return (m[0] & 0x03u) == 0x02u && (m[1] || m[2] || m[3] || m[4] || m[5]);
}

static std::string make_temp_dir(const char* prefix) {
  const char* tmp = getenv("TMPDIR");
  if (!tmp || !*tmp) tmp = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  char buf[256];
  snprintf(buf, sizeof buf, "%s/%s.XXXXXX", tmp, prefix);
  char* d = mkdtemp(buf);
  if (!d) {
    perror("mkdtemp");
    exit(1);
  }
  return d;
}

int main() {
  // 1. Generation & format/parse round-trip.
  device_id::Data a{}, b{};
  check(device_id::generate(&a), "generate A");
  check(device_id::generate(&b), "generate B");
  check(strlen(a.serial) == 12, "serial length 12");
  check(strlen(a.mlb) == 17, "mlb length 17");
  check(is_uuid_v4(a.uuid_str), "uuid is RFC 4122 v4");
  check(a.ecid != 0, "ecid non-zero");
  check(is_laa_unicast(a.mac_wifi), "wifi MAC is LAA unicast");
  check(is_laa_unicast(a.mac_bt), "bt MAC is LAA unicast");
  check(is_laa_unicast(a.mac_eth), "eth MAC is LAA unicast");
  check(memcmp(a.mac_wifi, a.mac_bt, 6) != 0 && memcmp(a.mac_wifi, a.mac_eth, 6) != 0 &&
            memcmp(a.mac_bt, a.mac_eth, 6) != 0,
        "three MACs are distinct");
  check(strcmp(a.serial, b.serial) != 0 && strcmp(a.uuid_str, b.uuid_str) != 0 && a.ecid != b.ecid,
        "two generated identities differ");

  char text[512];
  check(device_id::format(a, text, sizeof text), "format A");
  device_id::Data parsed{};
  check(device_id::parse(text, strlen(text), &parsed), "parse formatted A");
  check(strcmp(parsed.serial, a.serial) == 0 && strcmp(parsed.mlb, a.mlb) == 0 &&
            strcmp(parsed.uuid_str, a.uuid_str) == 0 && memcmp(parsed.uuid_bytes, a.uuid_bytes, 16) == 0 &&
            parsed.ecid == a.ecid && memcmp(parsed.mac_wifi, a.mac_wifi, 6) == 0 &&
            memcmp(parsed.mac_bt, a.mac_bt, 6) == 0 && memcmp(parsed.mac_eth, a.mac_eth, 6) == 0,
        "format/parse round-trip matches exactly");

  // Reject malformed / invalid values (multicast MAC, zero ECID, zero UUID, incomplete).
  const char* bad_multicast =
      "serial=C7K3M9Q4R2T8\nmlb=C07H4N8P2Q6R9T3VW\nuuid=9A3F4E1B-2C8D-4A7E-9B12-4F8C3D2E1A09\n"
      "ecid=004A9F2C18B7E301\nmac_wifi=03:9A:3F:4E:1B:2C\nmac_bt=02:9A:3F:4E:1B:2D\nmac_eth=02:9A:3F:4E:1B:2E\n";
  check(!device_id::parse(bad_multicast, strlen(bad_multicast), &parsed), "reject multicast MAC");
  const char* bad_zero_ecid =
      "serial=C7K3M9Q4R2T8\nmlb=C07H4N8P2Q6R9T3VW\nuuid=9A3F4E1B-2C8D-4A7E-9B12-4F8C3D2E1A09\n"
      "ecid=0000000000000000\nmac_wifi=02:9A:3F:4E:1B:2C\nmac_bt=02:9A:3F:4E:1B:2D\nmac_eth=02:9A:3F:4E:1B:2E\n";
  check(!device_id::parse(bad_zero_ecid, strlen(bad_zero_ecid), &parsed), "reject zero ECID");
  const char* bad_zero_uuid =
      "serial=C7K3M9Q4R2T8\nmlb=C07H4N8P2Q6R9T3VW\nuuid=00000000-0000-0000-0000-000000000000\n"
      "ecid=004A9F2C18B7E301\nmac_wifi=02:9A:3F:4E:1B:2C\nmac_bt=02:9A:3F:4E:1B:2D\nmac_eth=02:9A:3F:4E:1B:2E\n";
  check(!device_id::parse(bad_zero_uuid, strlen(bad_zero_uuid), &parsed), "reject zero UUID");
  const char* incomplete = "serial=C7K3M9Q4R2T8\nmlb=C07H4N8P2Q6R9T3VW\n";
  check(!device_id::parse(incomplete, strlen(incomplete), &parsed), "reject incomplete identity");

  // 2. Root without /private/var stays inactive (synthetic test roots keep registry defaults).
  std::string bare = make_temp_dir("deviceid-bare");
  device_id::reset_for_test();
  path::set_root(bare.c_str());
  bool created = true;
  device_id::init(&created);
  check(!device_id::active() && !created, "bare root without /private/var stays inactive");

  // 3. Root with /private/var generates, persists, and touches /private/xarts/<uuid>.gl.
  std::string root1 = make_temp_dir("deviceid-root1");
  mkdir((root1 + "/private").c_str(), 0755);
  mkdir((root1 + "/private/var").c_str(), 0755);
  mkdir((root1 + "/private/xarts").c_str(), 0755);

  device_id::reset_for_test();
  path::set_root(root1.c_str());
  device_id::init(&created);
  check(device_id::active() && created, "first boot creates persisted identity");
  std::string serial1 = device_id::serial();
  std::string mlb1 = device_id::mlb();
  std::string uuid1 = device_id::uuid_str();
  uint64_t ecid1 = device_id::ecid();
  uint8_t wifi1[6];
  memcpy(wifi1, device_id::mac_wifi(), 6);

  struct stat st{};
  check(stat((root1 + "/private/var/db/idroid/device-identity").c_str(), &st) == 0 && (st.st_mode & 0777) == 0644,
        "persisted file exists with mode 0644");
  check(stat((root1 + "/private/xarts/" + uuid1 + ".gl").c_str(), &st) == 0,
        "matching xART gigalocker created");

  // Reloading on the same root keeps the exact identity.
  device_id::reset_for_test();
  device_id::init(&created);
  check(device_id::active() && !created, "second boot loads existing identity without recreating");
  check(serial1 == device_id::serial() && mlb1 == device_id::mlb() && uuid1 == device_id::uuid_str() &&
            ecid1 == device_id::ecid() && memcmp(wifi1, device_id::mac_wifi(), 6) == 0,
        "identity persisted identically across boots");

  // 4. Separate installation root gets a distinct identity.
  std::string root2 = make_temp_dir("deviceid-root2");
  mkdir((root2 + "/private").c_str(), 0755);
  mkdir((root2 + "/private/var").c_str(), 0755);
  device_id::reset_for_test();
  path::set_root(root2.c_str());
  device_id::init(&created);
  check(device_id::active() && created, "second root creates its own identity");
  check(serial1 != device_id::serial() && uuid1 != device_id::uuid_str() && ecid1 != device_id::ecid(),
        "two roots have unique identities");

  // 5. Unreadable existing identity file in a writable directory must be preserved (never clobbered).
  if (geteuid() != 0) {
    std::string id_path = root1 + "/private/var/db/idroid/device-identity";
    check(chmod(id_path.c_str(), 0000) == 0, "chmod 0000 existing identity");
    device_id::reset_for_test();
    path::set_root(root1.c_str());
    device_id::init(&created);
    check(!device_id::active() && !created, "unreadable identity stays inactive and is not recreated");
    check(chmod(id_path.c_str(), 0644) == 0, "restore 0644 on existing identity");
    device_id::reset_for_test();
    device_id::init(&created);
    check(device_id::active() && !created && serial1 == device_id::serial() && uuid1 == device_id::uuid_str(),
          "unreadable identity was preserved intact");
  }

  // 6. Failed persistence must not activate an ephemeral random identity across repeated boots.
  {
    std::string ro_root = make_temp_dir("deviceid-ro");
    mkdir((ro_root + "/private").c_str(), 0755);
    mkdir((ro_root + "/private/var").c_str(), 0755);
    // Blocking /private/var/db with a regular file forces persistence failure even as root.
    if (FILE* f = fopen((ro_root + "/private/var/db").c_str(), "w")) {
      fputs("blocker\n", f);
      fclose(f);
    }
    device_id::reset_for_test();
    path::set_root(ro_root.c_str());
    device_id::init(&created);
    std::string fallback_s1 = device_id::serial();
    std::string fallback_u1 = device_id::uuid_str();
    check(!device_id::active() && !created, "failed persistence keeps identity inactive");
    device_id::reset_for_test();
    device_id::init(&created);
    check(!device_id::active() && !created && fallback_s1 == device_id::serial() &&
              fallback_u1 == device_id::uuid_str(),
          "repeated failed persistence stays on stable legacy fallback");
    std::error_code ro_ec;
    std::filesystem::remove_all(ro_root, ro_ec);
  }
  if (geteuid() != 0) {
    std::string ro_dir_root = make_temp_dir("deviceid-rodir");
    mkdir((ro_dir_root + "/private").c_str(), 0755);
    mkdir((ro_dir_root + "/private/var").c_str(), 0755);
    mkdir((ro_dir_root + "/private/var/db").c_str(), 0755);
    mkdir((ro_dir_root + "/private/var/db/idroid").c_str(), 0555);
    device_id::reset_for_test();
    path::set_root(ro_dir_root.c_str());
    device_id::init(&created);
    check(!device_id::active() && !created, "read-only idroid dir keeps identity inactive");
    chmod((ro_dir_root + "/private/var/db/idroid").c_str(), 0755);
    std::error_code ro_ec;
    std::filesystem::remove_all(ro_dir_root, ro_ec);
  }

  // 7. Concurrent first initialization across two processes converges on one winning identity.
  {
    std::string race_root = make_temp_dir("deviceid-race");
    mkdir((race_root + "/private").c_str(), 0755);
    mkdir((race_root + "/private/var").c_str(), 0755);
    int p1[2], p2[2], go[2];
    if (pipe(p1) == 0 && pipe(p2) == 0 && pipe(go) == 0) {
      auto spawn_child = [&](int out_fd) {
        pid_t pid = fork();
        if (pid == 0) {
          close(go[1]);
          char b = 0;
          (void)read(go[0], &b, 1);
          close(go[0]);
          device_id::reset_for_test();
          path::set_root(race_root.c_str());
          device_id::init();
          char msg[128] = {};
          int n = snprintf(msg, sizeof msg, "%d:%s:%s", device_id::active() ? 1 : 0,
                           device_id::serial(), device_id::uuid_str());
          if (n > 0) (void)write(out_fd, msg, static_cast<size_t>(n));
          close(out_fd);
          _exit(0);
        }
        return pid;
      };
      pid_t c1 = spawn_child(p1[1]);
      pid_t c2 = spawn_child(p2[1]);
      close(p1[1]);
      close(p2[1]);
      close(go[0]);
      close(go[1]);  // release both children simultaneously
      char buf1[128] = {}, buf2[128] = {};
      ssize_t r1 = read(p1[0], buf1, sizeof buf1 - 1);
      ssize_t r2 = read(p2[0], buf2, sizeof buf2 - 1);
      close(p1[0]);
      close(p2[0]);
      int st1 = 0, st2 = 0;
      if (c1 > 0) waitpid(c1, &st1, 0);
      if (c2 > 0) waitpid(c2, &st2, 0);
      device_id::reset_for_test();
      path::set_root(race_root.c_str());
      device_id::init(&created);
      char want[128] = {};
      snprintf(want, sizeof want, "1:%s:%s", device_id::serial(), device_id::uuid_str());
      check(r1 > 0 && r2 > 0 && strcmp(buf1, buf2) == 0 && strcmp(buf1, want) == 0 && !created,
            "concurrent first initializers converge on identical persisted identity");
    }
    std::error_code race_ec;
    std::filesystem::remove_all(race_root, race_ec);
  }

  // 8. MobileGestalt cache invalidation tracks the applied identity even when fwprep/scratch
  // created device-identity before the normal boot.
  {
    std::string home = make_temp_dir("deviceid-mg");
    std::string mg_root = home + "/root";
    std::string mg_dir = mg_root +
        "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches";
    std::filesystem::create_directories(mg_dir);
    std::string mg_plist = mg_dir + "/com.apple.MobileGestalt.plist";
    auto write_plist = [&]() {
      if (FILE* f = fopen(mg_plist.c_str(), "w")) {
        fputs("cached\n", f);
        fclose(f);
      }
    };
    // Simulate fwprep/scratch having already created device-identity.
    device_id::reset_for_test();
    path::set_root(mg_root.c_str());
    device_id::init(&created);
    check(device_id::active() && created, "mg test pre-created identity");
    write_plist();

    // First normal boot loads existing identity (created == false) and must still invalidate cache.
    device_id::reset_for_test();
    device_id::init(&created);
    check(device_id::active() && !created, "mg test normal boot loads pre-created identity");
    check(device_id::sync_mobilegestalt_cache(mg_root.c_str()), "mg marker written on first normal boot");
    struct stat mst{};
    check(stat(mg_plist.c_str(), &mst) != 0 && errno == ENOENT, "stale MobileGestalt cache unlinked");
    check(stat((home + "/device-identity.applied").c_str(), &mst) == 0, "applied marker exists beside root");

    // Second normal boot with same identity leaves newly built cache intact.
    write_plist();
    check(!device_id::sync_mobilegestalt_cache(mg_root.c_str()), "unchanged identity skips cache invalidation");
    check(stat(mg_plist.c_str(), &mst) == 0, "fresh MobileGestalt cache preserved");

    std::error_code mg_ec;
    std::filesystem::remove_all(home, mg_ec);
  }

  std::error_code ec;
  std::filesystem::remove_all(bare, ec);
  std::filesystem::remove_all(root1, ec);
  std::filesystem::remove_all(root2, ec);
  if (failures) {
    fprintf(stderr, "deviceidtest: %d failures\n", failures);
    return 1;
  }
  printf("deviceidtest: done\n");
  return 0;
}
