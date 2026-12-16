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
                                          bool nul_ident, const char* team, bool nul_team) {
  const size_t ilen = ident ? strlen(ident) + (nul_ident ? 1 : 0) : 0;
  const size_t tlen = team ? strlen(team) + (nul_team ? 1 : 0) : 0;
  const size_t hdr = 56;
  std::vector<uint8_t> cd(hdr + ilen + tlen, 0);
  put_be32(cd, 0, 0xfade0c02);
  put_be32(cd, 4, static_cast<uint32_t>(cd.size()));
  put_be32(cd, 8, version);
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

  // 6. App bundle identity/team normalization for ldid-style bare signing IDs.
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
