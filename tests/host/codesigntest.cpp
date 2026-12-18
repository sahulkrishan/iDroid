// SPDX-License-Identifier: GPL-3.0-or-later

// Host unit tests for kernel/codesign_parse.h: validates thin and fat arm64e
// Mach-O signature parsing, bounded string extraction, malformed SuperBlob/load-command
// bounds, and duplicate-slot ownership cleanup.
//   scripts/test-host.sh
#include <sys/syscall.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "../../kernel/codesign_parse.h"

namespace cp = idroid::trap::codesign_parse;

static int failures;

static void check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok" : "FAIL", what);
  if (!ok) ++failures;
}

static void put_be32(std::vector<uint8_t>& buf, size_t off, uint32_t v) {
  buf[off + 0] = static_cast<uint8_t>(v >> 24);
  buf[off + 1] = static_cast<uint8_t>(v >> 16);
  buf[off + 2] = static_cast<uint8_t>(v >> 8);
  buf[off + 3] = static_cast<uint8_t>(v);
}

static void put_le32(std::vector<uint8_t>& buf, size_t off, uint32_t v) {
  memcpy(buf.data() + off, &v, 4);
}

static int make_memfd(const std::vector<uint8_t>& bytes) {
  int fd = static_cast<int>(syscall(SYS_memfd_create, "codesigntest", 1 /* MFD_CLOEXEC */));
  if (fd < 0) return -1;
  size_t off = 0;
  while (off < bytes.size()) {
    ssize_t w = write(fd, bytes.data() + off, bytes.size() - off);
    if (w <= 0) {
      close(fd);
      return -1;
    }
    off += static_cast<size_t>(w);
  }
  return fd;
}

static std::vector<uint8_t> build_codedir(uint32_t version, uint8_t hash_type, const char* ident,
                                          bool nul_ident, const char* team, bool nul_team,
                                          uint32_t cd_flags = 0) {
  const size_t ilen = ident ? strlen(ident) + (nul_ident ? 1 : 0) : 0;
  const size_t tlen = team ? strlen(team) + (nul_team ? 1 : 0) : 0;
  const size_t hdr = 56;
  std::vector<uint8_t> cd(hdr + ilen + tlen, 0);
  put_be32(cd, 0, 0xfade0c02);
  put_be32(cd, 4, static_cast<uint32_t>(cd.size()));
  put_be32(cd, 8, version);
  put_be32(cd, 12, cd_flags);
  cd[37] = hash_type;
  uint32_t cursor = hdr;
  if (ident) {
    put_be32(cd, 20, cursor);
    memcpy(cd.data() + cursor, ident, strlen(ident));
    cursor += static_cast<uint32_t>(ilen);
  }
  if (team && version >= 0x20200) {
    put_be32(cd, 48, cursor);
    memcpy(cd.data() + cursor, team, strlen(team));
  }
  return cd;
}

static std::vector<uint8_t> build_blob(uint32_t magic, const char* payload, size_t plen) {
  std::vector<uint8_t> b(8 + plen, 0);
  put_be32(b, 0, magic);
  put_be32(b, 4, static_cast<uint32_t>(b.size()));
  if (plen) memcpy(b.data() + 8, payload, plen);
  return b;
}

struct SuperSlot {
  uint32_t type;
  std::vector<uint8_t> data;
};

static std::vector<uint8_t> build_superblob(const std::vector<SuperSlot>& slots,
                                            uint32_t override_count = 0,
                                            uint32_t extra_trailing = 0) {
  const size_t idx_size = 12 + slots.size() * 8;
  size_t total = idx_size;
  for (const auto& sl : slots) total += sl.data.size();
  std::vector<uint8_t> sb(total + extra_trailing, 0);
  put_be32(sb, 0, 0xfade0cc0);
  put_be32(sb, 4, static_cast<uint32_t>(total));
  put_be32(sb, 8, override_count ? override_count : static_cast<uint32_t>(slots.size()));
  size_t off = idx_size;
  for (size_t i = 0; i < slots.size(); ++i) {
    put_be32(sb, 12 + i * 8, slots[i].type);
    put_be32(sb, 12 + i * 8 + 4, static_cast<uint32_t>(off));
    memcpy(sb.data() + off, slots[i].data.data(), slots[i].data.size());
    off += slots[i].data.size();
  }
  return sb;
}

static std::vector<uint8_t> build_thin_macho(const std::vector<uint8_t>& superblob,
                                             uint32_t cmd_csz = 16) {
  const size_t cmds_off = 32;
  const size_t sig_off = 256;
  std::vector<uint8_t> img(sig_off + superblob.size(), 0);
  put_le32(img, 0, 0xFEEDFACF);
  put_le32(img, 16, 1);
  put_le32(img, 20, 16);
  put_le32(img, cmds_off + 0, 0x1d);
  put_le32(img, cmds_off + 4, cmd_csz);
  put_le32(img, cmds_off + 8, static_cast<uint32_t>(sig_off));
  put_le32(img, cmds_off + 12, static_cast<uint32_t>(superblob.size()));
  memcpy(img.data() + sig_off, superblob.data(), superblob.size());
  return img;
}

int main() {
  // 1. Valid thin Mach-O with SHA-256 CodeDirectory, XML ents, DER ents.
  {
    auto cd = build_codedir(0x20400, 2, "com.example.test", true, "TEAMID1234", true);
    const char* xml = "<plist><dict><key>get-task-allow</key><true/></dict></plist>";
    const char* der = "DERDATA";
    auto sb = build_superblob({
        {0, cd},
        {5, build_blob(0xfade7171, xml, strlen(xml))},
        {7, build_blob(0xfade7172, der, strlen(der))},
    });
    auto img = build_thin_macho(sb);
    int fd = make_memfd(img);
    check(fd >= 0, "create thin memfd");
    cp::ParsedSig sig{};
    check(cp::parse_macho_signature(fd, &sig), "valid thin signature parses");
    close(fd);
    uint8_t want_sha[32];
    cp::sha256(cd.data(), cd.size(), want_sha);
    check(strcmp(sig.ident, "com.example.test") == 0, "thin ident matches");
    check(strcmp(sig.team, "TEAMID1234") == 0, "thin team matches");
    check(sig.has_cdhash && memcmp(sig.cdhash, want_sha, 20) == 0, "thin cdhash matches SHA-256");
    check(sig.superblob_len == sb.size() && sig.ents_len == 8 + strlen(xml) &&
              sig.der_len == 8 + strlen(der),
          "thin superblob/ents/der lengths match");
    cp::free_parsed_sig(&sig);
  }

  // 2. Fat Mach-O selecting arm64e slice.
  {
    auto cd = build_codedir(0x20400, 2, "com.example.fat", true, "FATTEAM99", true);
    auto sb = build_superblob({{0, cd}});
    auto slice = build_thin_macho(sb);
    const size_t slice1_off = 0x2000;
    const size_t slice2_off = 0x4000;
    std::vector<uint8_t> fat(slice2_off + slice.size(), 0);
    put_be32(fat, 0, 0xCAFEBABE);
    put_be32(fat, 4, 2);
    // Arch 0: arm64 (subtype 0)
    put_be32(fat, 8 + 0, 0x0100000C);
    put_be32(fat, 8 + 4, 0);
    put_be32(fat, 8 + 8, static_cast<uint32_t>(slice1_off));
    // Arch 1: arm64e (subtype 2)
    put_be32(fat, 28 + 0, 0x0100000C);
    put_be32(fat, 28 + 4, 0x80000002u);
    put_be32(fat, 28 + 8, static_cast<uint32_t>(slice2_off));
    memcpy(fat.data() + slice2_off, slice.data(), slice.size());
    int fd = make_memfd(fat);
    cp::ParsedSig sig{};
    check(fd >= 0 && cp::parse_macho_signature(fd, &sig), "fat Mach-O arm64e slice parses");
    if (fd >= 0) close(fd);
    check(sig.slice_offset == slice2_off && strcmp(sig.ident, "com.example.fat") == 0 &&
              strcmp(sig.team, "FATTEAM99") == 0,
          "fat Mach-O selected arm64e slice");
    cp::free_parsed_sig(&sig);
  }

  // 3. SuperBlob huge count + wraparound offsets/lengths do not crash or read OOB.
  {
    std::vector<uint8_t> bad_slot1(8, 0);
    put_be32(bad_slot1, 0, 0xfade7171);
    put_be32(bad_slot1, 4, 0xFFFFFFFCu);  // uint32 overflow trap in old boff + blen
    auto sb = build_superblob({{5, bad_slot1}}, 0x100000u);
    // Corrupt slot 0 offset to 0xFFFFFFFC and keep another bad blob.
    std::vector<uint8_t> raw_sb(64, 0);
    put_be32(raw_sb, 0, 0xfade0cc0);
    put_be32(raw_sb, 4, 64);
    put_be32(raw_sb, 8, 0x100000u);
    put_be32(raw_sb, 12, 0);
    put_be32(raw_sb, 16, 0xFFFFFFFCu);
    put_be32(raw_sb, 20, 5);
    put_be32(raw_sb, 24, 32);
    put_be32(raw_sb, 32, 0xfade7171);
    put_be32(raw_sb, 36, 0xFFFFFFFCu);
    auto img = build_thin_macho(raw_sb);
    int fd = make_memfd(img);
    cp::ParsedSig sig{};
    check(fd >= 0 && !cp::parse_macho_signature(fd, &sig),
          "huge count + uint32 wraparound safely rejected without OOB");
    if (fd >= 0) close(fd);
    check(sig.ents == nullptr && !sig.has_cdhash, "malformed slots produced no allocations");
    cp::free_parsed_sig(&sig);
    (void)sb;
  }

  // 4. Truncated CodeDirectory (blen = 12) + unterminated ident/team bounded to blob end.
  {
    std::vector<uint8_t> tiny_cd(12, 0);
    put_be32(tiny_cd, 0, 0xfade0c02);
    put_be32(tiny_cd, 4, 12);
    put_be32(tiny_cd, 8, 0x20400);
    auto sb_tiny = build_superblob({{0, tiny_cd}});
    int fd = make_memfd(build_thin_macho(sb_tiny));
    cp::ParsedSig sig{};
    check(fd >= 0 && cp::parse_macho_signature(fd, &sig),
          "truncated CodeDirectory handled safely");
    if (fd >= 0) close(fd);
    check(sig.ident[0] == '\0' && sig.team[0] == '\0', "truncated CodeDirectory leaves strings empty");
    cp::free_parsed_sig(&sig);

    auto unterminated = build_codedir(0x20400, 2, "AB", false, "XY", false);
    // Keep last two bytes non-NUL right at blob boundary; trailing padding differs from cd size.
    std::vector<uint8_t> guard_tail(16, 'Z');
    auto sb_unterm = build_superblob({{0, unterminated}}, 0, static_cast<uint32_t>(guard_tail.size()));
    memcpy(sb_unterm.data() + sb_unterm.size() - guard_tail.size(), guard_tail.data(),
           guard_tail.size());
    fd = make_memfd(build_thin_macho(sb_unterm));
    cp::ParsedSig sig2{};
    check(fd >= 0 && cp::parse_macho_signature(fd, &sig2),
          "unterminated ident/team within blob parses");
    if (fd >= 0) close(fd);
    check(strcmp(sig2.ident, "ABXY") == 0 && strcmp(sig2.team, "XY") == 0,
          "unterminated ident/team terminated cleanly at blob boundary without reading trailing Zs");
    check(strchr(sig2.team, 'Z') == nullptr && strchr(sig2.ident, 'Z') == nullptr,
          "bounded copy stops strictly at blen");
    cp::free_parsed_sig(&sig2);
  }

  // 5. Load command infinite-spin guard (csz == 0), truncated cmd (csz == 12), and duplicate slots.
  {
    auto img0 = build_thin_macho(build_superblob({{5, build_blob(0xfade7171, "A", 1)}}), 0);
    int fd = make_memfd(img0);
    cp::ParsedSig sig0{};
    check(fd >= 0 && !cp::parse_macho_signature(fd, &sig0) && sig0.ents == nullptr &&
              sig0.superblob == nullptr,
          "csz=0 exits cleanly without parsing signature or spinning");
    if (fd >= 0) close(fd);
    cp::free_parsed_sig(&sig0);

    auto img_short = build_thin_macho(build_superblob({{5, build_blob(0xfade7171, "A", 1)}}), 12);
    fd = make_memfd(img_short);
    cp::ParsedSig sig_short{};
    check(fd >= 0 && !cp::parse_macho_signature(fd, &sig_short) && sig_short.ents == nullptr,
          "truncated LC_CODE_SIGNATURE (csz=12) safely skipped");
    if (fd >= 0) close(fd);
    cp::free_parsed_sig(&sig_short);

    auto cd = build_codedir(0x20400, 2, "dup.id", true, nullptr, false);
    auto sb_dup = build_superblob({
        {0, cd},
        {5, build_blob(0xfade7171, "FIRST", 5)},
        {5, build_blob(0xfade7171, "SECOND", 6)},
        {7, build_blob(0xfade7172, "D1", 2)},
        {7, build_blob(0xfade7172, "D22", 3)},
    });
    fd = make_memfd(build_thin_macho(sb_dup));
    cp::ParsedSig sig_dup{};
    check(fd >= 0 && cp::parse_macho_signature(fd, &sig_dup), "duplicate slots parse");
    if (fd >= 0) close(fd);
    check(sig_dup.ents_len == 14 && memcmp(sig_dup.ents + 8, "SECOND", 6) == 0 &&
              sig_dup.der_len == 11 && memcmp(sig_dup.der + 8, "D22", 3) == 0,
          "duplicate slots replace cleanly without leak");
    cp::free_parsed_sig(&sig_dup);
  }

  // 6. Lazy CDHash defers SHA-256 until ensure_cdhash() and matches eager result.
  {
    auto cd_sha1 = build_codedir(0x20400, 1, "com.example.lazy", true, "LAZYTEAM", true);
    auto cd_sha256 = build_codedir(0x20400, 2, "com.example.lazy", true, "LAZYTEAM", true);
    auto sb = build_superblob({{0, cd_sha1}, {0x1000, cd_sha256}});
    int fd = make_memfd(build_thin_macho(sb));
    cp::ParsedSig sig{};
    check(fd >= 0 && cp::parse_macho_signature(fd, &sig, /*eager_cdhash=*/false),
          "lazy parse succeeds");
    if (fd >= 0) close(fd);
    check(strcmp(sig.ident, "com.example.lazy") == 0 && strcmp(sig.team, "LAZYTEAM") == 0,
          "lazy parse extracts ident and team without hashing");
    check(!sig.has_cdhash && sig.cd_pending, "lazy parse defers cdhash computation");
    uint8_t want_sha[32];
    cp::sha256(cd_sha256.data(), cd_sha256.size(), want_sha);
    check(cp::ensure_cdhash(&sig) && sig.has_cdhash && !sig.cd_pending &&
              memcmp(sig.cdhash, want_sha, 20) == 0,
          "ensure_cdhash computes matching alternate SHA-256 CodeDirectory digest");
    check(cp::ensure_cdhash(&sig) && memcmp(sig.cdhash, want_sha, 20) == 0,
          "ensure_cdhash is idempotent on repeat calls");
    cp::free_parsed_sig(&sig);

    // SHA-1-only CodeDirectory has no SHA-256 CDHash.
    auto sb_sha1 = build_superblob({{0, cd_sha1}});
    fd = make_memfd(build_thin_macho(sb_sha1));
    cp::ParsedSig sig_no_sha256{};
    check(fd >= 0 && cp::parse_macho_signature(fd, &sig_no_sha256, /*eager_cdhash=*/false),
          "SHA-1-only lazy parse succeeds");
    if (fd >= 0) close(fd);
    check(!sig_no_sha256.has_cdhash && !sig_no_sha256.cd_pending &&
              !cp::ensure_cdhash(&sig_no_sha256),
          "ensure_cdhash returns false when no SHA-256 CodeDirectory exists");
    cp::free_parsed_sig(&sig_no_sha256);
  }

  // 7. On-demand superblob and CDHash when keep_superblob=false (no superblob retained in RAM).
  {
    auto cd = build_codedir(0x20400, 2, "com.example.ondemand", true, "ONDEMAND1", true);
    const char* xml = "<plist><dict><key>k</key><true/></dict></plist>";
    auto sb = build_superblob({
        {0, cd},
        {5, build_blob(0xfade7171, xml, strlen(xml))},
    });
    int fd = make_memfd(build_thin_macho(sb));
    cp::ParsedSig sig{};
    check(fd >= 0 && cp::parse_macho_signature(fd, &sig, /*eager_cdhash=*/false,
                                               /*keep_superblob=*/false),
          "keep_superblob=false parse succeeds");
    check(sig.superblob == nullptr && sig.superblob_len == sb.size(),
          "keep_superblob=false retains length/offset without allocating superblob");
    check(strcmp(sig.ident, "com.example.ondemand") == 0 && strcmp(sig.team, "ONDEMAND1") == 0 &&
              sig.ents_len == 8 + strlen(xml),
          "keep_superblob=false keeps ident, team, and entitlements");
    check(!sig.has_cdhash && sig.cd_pending &&
              cp::ensure_cdhash_status(&sig, -1) == cp::CdhashResult::kIoError &&
              !sig.has_cdhash && sig.cd_pending,
          "ensure_cdhash_status reports kIoError on missing fd and preserves cd_pending");
    int empty_fd = make_memfd({});
    check(empty_fd >= 0 &&
              cp::ensure_cdhash_status(&sig, empty_fd) == cp::CdhashResult::kIoError &&
              !sig.has_cdhash && sig.cd_pending,
          "ensure_cdhash_status reports kIoError on truncated fd and preserves cd_pending");
    uint8_t* fail_sb = nullptr;
    int io_err = 0;
    check(!cp::read_superblob(empty_fd, sig, &fail_sb, &io_err) && fail_sb == nullptr && io_err == EIO,
          "read_superblob reports EIO on truncated fd instead of ENOENT");
    if (empty_fd >= 0) close(empty_fd);
    uint8_t want_sha[32];
    cp::sha256(cd.data(), cd.size(), want_sha);
    check(cp::ensure_cdhash_status(&sig, fd) == cp::CdhashResult::kOk && sig.has_cdhash &&
              !sig.cd_pending && memcmp(sig.cdhash, want_sha, 20) == 0,
          "ensure_cdhash reads CodeDirectory from fd and matches SHA-256");
    uint8_t* raw_sb = nullptr;
    check(cp::read_superblob(fd, sig, &raw_sb, &io_err) && raw_sb != nullptr &&
              memcmp(raw_sb, sb.data(), sb.size()) == 0,
          "read_superblob reads exact embedded CS_SuperBlob on demand");
    free(raw_sb);
    if (fd >= 0) close(fd);
    cp::free_parsed_sig(&sig);

    // Confirm SHA-1-only image returns kAbsent (not kIoError) even when fd == -1.
    auto cd_sha1 = build_codedir(0x20400, 1, "com.example.sha1only", true, nullptr, false);
    auto sb_sha1 = build_superblob({{0, cd_sha1}});
    int fd1 = make_memfd(build_thin_macho(sb_sha1));
    cp::ParsedSig sig1{};
    check(fd1 >= 0 && cp::parse_macho_signature(fd1, &sig1, /*eager_cdhash=*/false,
                                                /*keep_superblob=*/false),
          "SHA-1-only keep_superblob=false parse succeeds");
    if (fd1 >= 0) close(fd1);
    check(cp::ensure_cdhash_status(&sig1, -1) == cp::CdhashResult::kAbsent,
          "ensure_cdhash_status distinguishes absent SHA-256 CodeDirectory from I/O error");
    cp::free_parsed_sig(&sig1);
  }

  // 8. Platform vs third-party binary classification (CS_OPS_STATUS & VALIDATION_CATEGORY).
  // Assert literal XNU osfmk/kern/cs_blobs.h ABI numbers independently of constants:
  //   CS_DYLD_PLATFORM = 0x02000000, CS_PLATFORM_BINARY = 0x04000000,
  //   VALIDATION_CATEGORY: PLATFORM = 1, DEVELOPMENT = 3, APP_STORE = 4.
  {
    check(cp::is_system_binary_path("/System/Applications/Calculator.app/Contents/MacOS/Calculator"),
          "System Applications is system path");
    check(cp::is_system_binary_path("/System/Cryptexes/App/System/Applications/Safari.app/Contents/MacOS/Safari"),
          "System Cryptexes Safari is system path");
    check(cp::is_system_binary_path("/usr/libexec/securityd"), "/usr/libexec is system path");
    check(cp::is_system_binary_path("/sbin/launchd") && cp::is_system_binary_path("/bin/sh"),
          "/sbin and /bin are system paths");
    check(!cp::is_system_binary_path("/System/Volumes/Data/Applications/ThirdParty.app/Contents/MacOS/App"),
          "/System/Volumes/Data is excluded from immutable system paths");
    check(!cp::is_system_binary_path("/usr/local/bin/tool"),
          "/usr/local is excluded from immutable system paths");
    check(!cp::is_system_binary_path("/private/var/containers/Bundle/Application/UUID/App.app/App"),
          "iOS app bundle directory is not a system path");
    check(!cp::is_system_binary_path("/Applications/ThirdParty.app/Contents/MacOS/App"),
          "macOS /Applications is not an immutable system path");

    // Migrated Apple system app (empty team ID) keeps platform binary flags & category (1).
    cp::ParsedSig apple_app{};
    snprintf(apple_app.ident, sizeof apple_app.ident, "com.apple.mobilesafari");
    const char* safari_ios = "/private/var/containers/Bundle/Application/UUID-APPLE/MobileSafari.app/MobileSafari";
    check(cp::is_platform_binary(safari_ios, apple_app),
          "migrated Apple system app with empty team stays platform binary");
    const uint32_t apple_flags = cp::status_flags_for(safari_ios, apple_app);
    check((apple_flags & 0x02000000u) != 0 && (apple_flags & 0x04000000u) != 0,
          "migrated Apple system app sets CS_DYLD_PLATFORM and CS_PLATFORM_BINARY");
    check(cp::validation_category_for(safari_ios, apple_app) == 1u,
          "migrated Apple system app reports XNU PLATFORM validation category (1)");

    // Non-ad-hoc signed third-party app (non-empty team -> approximated as App Store = 4).
    auto cd_store = build_codedir(0x20400, 2, "com.thirdparty.app", true, "AB12CD34EF", true, 0);
    int fd = make_memfd(build_thin_macho(build_superblob({{0, cd_store}})));
    cp::ParsedSig store_sig{};
    check(fd >= 0 && cp::parse_macho_signature(fd, &store_sig), "third-party store signature parses");
    if (fd >= 0) close(fd);
    const char* app_ios = "/private/var/containers/Bundle/Application/UUID-3P/MyApp.app/MyApp";
    check(store_sig.cd_flags == 0 && !cp::is_platform_binary(app_ios, store_sig),
          "third-party iOS app with Team ID is not platform binary");
    const uint32_t store_flags = cp::status_flags_for(app_ios, store_sig);
    check((store_flags & cp::kCsBaseFlags) == cp::kCsBaseFlags &&
              (store_flags & 0x02000000u) != 0 &&
              (store_flags & 0x04000000u) == 0,
          "third-party iOS app keeps CS_DYLD_PLATFORM (platform dyld) and clears CS_PLATFORM_BINARY");
    check(cp::validation_category_for(app_ios, store_sig) == 4u,
          "third-party signed app reports XNU APP_STORE validation category (4)");
    check(!cp::is_platform_binary("/System/Volumes/Data/Applications/MyApp.app/Contents/MacOS/MyApp", store_sig),
          "third-party macOS app on Data volume is not platform binary");
    check(cp::is_platform_binary("/usr/libexec/helper", store_sig),
          "immutable /usr/libexec binary remains platform binary even if a team string is present");
    cp::free_parsed_sig(&store_sig);

    // Sideloaded app signed by idroid-installd (team IDROIDAPPS + CS_ADHOC -> Development = 3).
    auto cd_side = build_codedir(0x20400, 2, "com.sideload.app", true, "IDROIDAPPS", true, cp::kCsAdhocFlag);
    fd = make_memfd(build_thin_macho(build_superblob({{0, cd_side}})));
    cp::ParsedSig side_sig{};
    check(fd >= 0 && cp::parse_macho_signature(fd, &side_sig), "IDROIDAPPS sideload signature parses");
    if (fd >= 0) close(fd);
    check(side_sig.cd_flags == cp::kCsAdhocFlag && !cp::is_platform_binary(app_ios, side_sig),
          "IDROIDAPPS sideloaded app is not platform binary");
    const uint32_t side_flags = cp::status_flags_for(app_ios, side_sig);
    check((side_flags & 0x02000000u) != 0 &&
              (side_flags & 0x04000000u) == 0 &&
              (side_flags & cp::kCsAdhocFlag) == 0,
          "IDROIDAPPS app keeps CS_DYLD_PLATFORM and clears CS_PLATFORM_BINARY without CS_ADHOC");
    check(cp::validation_category_for(app_ios, side_sig) == 3u,
          "IDROIDAPPS app reports XNU DEVELOPMENT validation category (3)");
    cp::free_parsed_sig(&side_sig);
  }

  // 9. Direct parse_cdhash_at() matches parse_macho_signature() and rejects corrupt/short blobs.
  {
    auto cd = build_codedir(0x20400, 2, "cdhash.match", true, "TEAM123456", true);
    auto sb = build_superblob({{0, cd}});
    auto img = build_thin_macho(sb);
    int fd = make_memfd(img);
    cp::ParsedSig sig{};
    uint8_t fast_cdhash[20]{};
    const bool parsed_full = fd >= 0 && cp::parse_macho_signature(fd, &sig) && sig.has_cdhash;
    const bool parsed_fast = fd >= 0 && cp::parse_cdhash_at(fd, 256, static_cast<uint32_t>(sb.size()), fast_cdhash);
    check(parsed_full && parsed_fast && memcmp(sig.cdhash, fast_cdhash, 20) == 0,
          "parse_cdhash_at matches parse_macho_signature SHA-256 cdhash");
    check(!cp::parse_cdhash_at(fd, 256, 8, fast_cdhash), "parse_cdhash_at rejects short sig_size");
    check(!cp::parse_cdhash_at(fd, 0, 64, fast_cdhash), "parse_cdhash_at rejects non-superblob offset");
    if (fd >= 0) close(fd);
    cp::free_parsed_sig(&sig);
  }

  // 10. App bundle identity/team normalization for ldid-style bare signing IDs.
  {
    const char* xml =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<plist version=\"1.0\"><dict>\n"
        "\t<key>application-identifier</key>\n"
        "\t<string>DSBCLES466.com.sonos.SonosController2</string>\n"
        "\t<key>com.apple.developer.team-identifier</key>\n"
        "\t<string>2G4LW83Q3E</string>\n"
        "</dict></plist>\n";
    auto cd = build_codedir(0x20400, 2, "Sonos", true, nullptr, false);
    auto sb = build_superblob({
        {0, cd},
        {5, build_blob(0xfade7171, xml, strlen(xml))},
    });
    const auto img = build_thin_macho(sb);

    int fd = make_memfd(img);
    cp::ParsedSig sig_app{};
    check(fd >= 0 && cp::parse_macho_signature(fd, &sig_app), "bare ldid-signed app parses");
    if (fd >= 0) close(fd);
    cp::normalize_app_identity(
        "/private/var/containers/Bundle/Application/UUID/Sonos.app/Sonos", &sig_app);
    check(strcmp(sig_app.ident, "com.sonos.SonosController2") == 0,
          "bare .app signing ID normalized from application-identifier");
    check(strcmp(sig_app.team, "2G4LW83Q3E") == 0,
          "missing team ID recovered from com.apple.developer.team-identifier");
    cp::free_parsed_sig(&sig_app);

    fd = make_memfd(img);
    cp::ParsedSig sig_nonbundle{};
    check(fd >= 0 && cp::parse_macho_signature(fd, &sig_nonbundle),
          "bare non-bundle binary parses");
    if (fd >= 0) close(fd);
    cp::normalize_app_identity("/tmp/Sonos", &sig_nonbundle);
    check(strcmp(sig_nonbundle.ident, "Sonos") == 0,
          "non-bundle binary preserves bare signing ID");
    cp::free_parsed_sig(&sig_nonbundle);

    const char* xml_other =
        "<plist version=\"1.0\"><dict>"
        "<key>application-identifier</key><string>TEAMID1234.com.other.app</string>"
        "</dict></plist>";
    auto cd_qual = build_codedir(0x20400, 2, "com.example.existing", true, nullptr, false);
    auto sb_qual = build_superblob({
        {0, cd_qual},
        {5, build_blob(0xfade7171, xml_other, strlen(xml_other))},
    });
    fd = make_memfd(build_thin_macho(sb_qual));
    cp::ParsedSig sig_qual{};
    check(fd >= 0 && cp::parse_macho_signature(fd, &sig_qual),
          "already-qualified app signature parses");
    if (fd >= 0) close(fd);
    cp::normalize_app_identity("/Applications/Demo.app/Demo", &sig_qual);
    check(strcmp(sig_qual.ident, "com.example.existing") == 0,
          "already-qualified bundle ID is not overwritten");
    cp::free_parsed_sig(&sig_qual);

    const char* xml_wild =
        "<plist version=\"1.0\"><dict>"
        "<key>application-identifier</key><string>TEAM.*</string>"
        "</dict></plist>";
    auto sb_wild = build_superblob({
        {0, cd},
        {5, build_blob(0xfade7171, xml_wild, strlen(xml_wild))},
    });
    fd = make_memfd(build_thin_macho(sb_wild));
    cp::ParsedSig sig_wild{};
    check(fd >= 0 && cp::parse_macho_signature(fd, &sig_wild),
          "wildcard application-identifier app parses");
    if (fd >= 0) close(fd);
    cp::normalize_app_identity("/Applications/Sonos.app/Sonos", &sig_wild);
    check(strcmp(sig_wild.ident, "Sonos") == 0,
          "wildcard application-identifier does not overwrite bare signing ID");
    cp::free_parsed_sig(&sig_wild);
  }

  printf("codesigntest: %s\n", failures == 0 ? "PASS" : "FAIL");
  return failures == 0 ? 0 : 1;
}
