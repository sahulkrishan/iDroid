// SPDX-License-Identifier: GPL-3.0-or-later

// getattrlist of volume attributes: variable-length data (names) must come after every
// fixed field, whatever mix is asked for (MobileInstallation asks for the mount point,
// the UUID and the file system's type name).
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/attr.h>
#include <unistd.h>

static int check(const char* what, attrgroup_t vol, int nrefs_expected) {
  struct attrlist al = {0};
  al.bitmapcount = ATTR_BIT_MAP_COUNT;
  al.volattr = ATTR_VOL_INFO | vol;
  unsigned char buf[2048];
  memset(buf, 0xAA, sizeof buf);
  if (getattrlist("/private/var", &al, buf, sizeof buf, 0) != 0) { printf("%s: getattrlist failed\n", what); return 1; }
  unsigned len;
  memcpy(&len, buf, 4);
  // Walk the fixed fields in the order they are packed in, which is not quite their bits'
  // (tests/abi/volattr.c finds XNU's); collect the references.
  static const unsigned char order[] = {0, 1, 2, 3, 4, 23, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17,
                                        18, 19, 28, 29, 30, 20, 22, 21};
  static const unsigned char size[31] = {4, 4, 8, 8, 8, 8, 8, 4, 4, 4, 4, 4, 8, 8, 4, 8, 8, 32, 16, 4, 8, 4, 4, 8,
                                         0, 0, 0, 0, 8, 8, 40};
  unsigned off = 4, fixed_end = 4, bad = 0, refs = 0;
  for (int b = 0; b < 31; ++b)
    if (vol & (1u << b)) fixed_end += size[b];
  for (unsigned i = 0; i < sizeof order; ++i) {
    int b = order[i];
    if (!(vol & (1u << b))) continue;
    if (b == 12 || b == 13 || b == 15 || b == 20) {  // MOUNTPOINT, NAME, MOUNTEDDEVICE, FSTYPENAME
      attrreference_t r;
      memcpy(&r, buf + off, sizeof r);
      unsigned start = off + r.attr_dataoffset, end = start + r.attr_length;
      const char* s = (const char*)buf + start;
      int ok = start >= fixed_end && end <= len && r.attr_length > 0 && s[r.attr_length - 1] == 0;
      printf("  %s bit %d: '%s'%s\n", what, b, ok ? s : "?", ok ? "" : "  <- outside the variable part");
      bad += !ok;
      ++refs;
    }
    off += size[b];
  }
  return bad || refs != (unsigned)nrefs_expected;
}

// A common NAME and an extended RELPATH share the same variable area.
// revisiond expects a slash even on the root of a volume.
static int check_relpath(const char* path, const char* expected) {
  struct attrlist al = {.bitmapcount = ATTR_BIT_MAP_COUNT, .commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_NAME,
                        .forkattr = ATTR_CMNEXT_RELPATH};
  struct {
    unsigned len;
    attribute_set_t got;
    attrreference_t name, rel;
    char strings[128];
  } r = {0};
  int fd = open(path, O_RDONLY);
  if (fd < 0) return 1;
  int err = fgetattrlist(fd, &al, &r, sizeof r, FSOPT_ATTR_CMN_EXTENDED);
  close(fd);
  if (err || r.got.forkattr != al.forkattr || r.len > sizeof r || r.name.attr_dataoffset != (int)(2 * sizeof r.name) ||
      r.rel.attr_dataoffset < (int)sizeof r.rel || r.rel.attr_length != strlen(expected) + 1) return 1;
  size_t pos = sizeof r.len + sizeof r.got + sizeof r.name + r.rel.attr_dataoffset;
  return pos + r.rel.attr_length > r.len || memcmp((const char*)&r + pos, expected, r.rel.attr_length) != 0;
}

int main(void) {
  int bad = 0;
  bad += check_relpath("/", "/");
  bad += check_relpath("/System/Library", "/System/Library");
  bad += check("mi", ATTR_VOL_MOUNTPOINT | ATTR_VOL_UUID | ATTR_VOL_FSTYPENAME, 2);
  bad += check("names", ATTR_VOL_MOUNTPOINT | ATTR_VOL_NAME | ATTR_VOL_MOUNTEDDEVICE | ATTR_VOL_FSTYPENAME, 4);
  bad += check("all", ATTR_VOL_FSTYPE | ATTR_VOL_SIZE | ATTR_VOL_SPACEFREE | ATTR_VOL_MOUNTPOINT | ATTR_VOL_NAME |
                          ATTR_VOL_MOUNTFLAGS | ATTR_VOL_MOUNTEDDEVICE | ATTR_VOL_CAPABILITIES | ATTR_VOL_UUID |
                          ATTR_VOL_MOUNTEXTFLAGS | ATTR_VOL_FSTYPENAME | ATTR_VOL_FSSUBTYPE | ATTR_VOL_OWNER |
                          ATTR_VOL_SPACEUSED | ATTR_VOL_QUOTA_SIZE | ATTR_VOL_RESERVED_SIZE | ATTR_VOL_ATTRIBUTES, 4);
  printf(bad ? "FAILED\n" : "done\n");
  return 0;
}
