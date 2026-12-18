// SPDX-License-Identifier: GPL-3.0-or-later

// Disk images (.dmg) for macOS guests: attached by unpacking their volume on the host.
//
// macOS attaches an image through a kernel driver (IOHDIXController for hdiutil's
// diskimages-helper, AppleDiskImagesController for DiskImages2: DiskImageMounter, diskutil
// image) that makes a disk of it, which diskarbitrationd then mounts with the volume's file
// system. ikernel has neither the drivers nor block devices or HFS+/APFS file systems: an
// IOServiceGetMatchingService of either class finds nothing, and the attach fails
// (hdiutil: "unable to load disk image driver - 0xE00002C0 ... Device not configured",
// kIOReturnNoDevice; DiskImageMounter's alert: "Disk image operation failed with error
// code 153").
//
// What is done instead: fwprep (the app's libfwprep.so; tools/fwprep/hfs.go, "fwprep dmg")
// reads the image (UDIF of any compression, a sparse image or bundle, or raw; HFS+ or APFS;
// files compressed by the file system decompressed, extended attributes and resource forks
// kept as ikernel keeps xattrs) and unpacks its volume into the guest's /Volumes, after
// checking that it fits on the host. That folder becomes a volume of the mount table
// (bsd_fs.cpp: add_volume): read-only (every write, create, unlink, rename or setattr under it
// fails with EROFS: darwin::is_read_only_host_path), local, nosuid, nodev, its fsid its own,
// its size the image's, so statfs, getfsstat and getattrlist see a mounted volume. It is
// typed apfs, as the other volumes here: LaunchServices refuses the apps of one typed hfs.
// The process that asked then posts com.apple.system.kernel.mount (notifyutil, as root:
// root_exec), as KernelEventAgent would, and diskarbitrationd and Finder take the volume up.
// unmount(2) of it (Finder's eject, umount, hdiutil detach) takes it away again, files and
// all, unless a process still has one of its files open or mapped (EBUSY, as a busy volume;
// MNT_FORCE, hdiutil detach -force, detaches it anyway). A boot removes what an earlier one
// left attached (the volumes' list: attached-volumes beside the root), and the attaches and
// ejects it cut short (their hidden folders in /Volumes). fwprep ends with the thread that
// runs it, so no extraction goes on after the guest is powered off.
//
// Who asks for it: hdiutil attach/detach (its exec is answered here: plan_exec) and
// DiskImageMounter (a double-click on an image in Finder, `open X.dmg`): its open of the
// image attaches it, and then it becomes a shell that announces the volume and opens it.
// hdiutil info lists the images attached. Encrypted images are refused with a message.
#pragma once
#include <cstddef>
#include <cstring>

namespace idroid::diskimage {

// The room a volume's mount point and f_mntfromname have in the mount table (bsd_fs.cpp),
// their NULs included.
inline constexpr size_t kMountPointMax = 256;
inline constexpr size_t kSourceMax = 128;

// /Volumes' hidden folders of an attach unpacking (.idroid-attach-PID) and of an eject
// deleting (.idroid-detach-PID-N): what a boot finds of them was cut short, and goes. Read-only
// to the guest, always (bsd_fs.cpp: on_attached_volume): an eject killed in the middle leaves
// its folder, with what a descriptor kept into the volume reaches, until the next boot.
inline constexpr char kAttachPrefix[] = ".idroid-attach-";
inline constexpr char kDetachPrefix[] = ".idroid-detach-";

// An attached volume's folder carries its attachment's token (random, hex) in this xattr, and
// the list of attached volumes has it beside the folder's path: a boot removes a listed folder
// only when it still carries that token, never another folder made at that place since (a
// record an eject could not take out of the list). user.idroid.*: no guest lists it. The
// mount table keeps the token of a reservation too (trap::add_volume): an attach killed after
// moving its folder into place left a volume, which is mounted, not freed.
inline constexpr char kMarkAttr[] = "user.idroid.volume";
inline constexpr size_t kTokenBytes = 16;

// Whether a guest path is one of those folders or in one.
inline bool in_hidden_folder(const char* guest) {
  if (strncmp(guest, "/Volumes/", 9) != 0) return false;
  return strncmp(guest + 9, kAttachPrefix, sizeof kAttachPrefix - 1) == 0 ||
         strncmp(guest + 9, kDetachPrefix, sizeof kDetachPrefix - 1) == 0;
}

// The f_mntfromname of the volume named `name` (UTF-8), into out (cap bytes, cap > 0):
// "idroid-dmg:" and the name %-escaped as a URL, with no spaces (with one, Finder lists no
// volume). Letters and digits of ASCII, '.', '_', '-' and whole UTF-8 characters are kept;
// any other byte (one that is no part of a valid character too) is escaped. A name too long
// is cut before the character or escape that does not fit, never inside one: statfs and
// ATTR_VOL_MOUNTEDDEVICE give no malformed UTF-8.
inline void mount_source(const char* name, char* out, size_t cap) {
  size_t n = 0;
  auto put = [&](const char* s, size_t len) {
    if (n + len >= cap) return false;
    memcpy(out + n, s, len);
    n += len;
    return true;
  };
  // The length of the valid UTF-8 character of two bytes or more at p, or 0.
  auto char_len = [](const unsigned char* p) -> size_t {
    unsigned char c = p[0];
    size_t len = c >= 0xc2 && c <= 0xdf ? 2 : c >= 0xe0 && c <= 0xef ? 3 : c >= 0xf0 && c <= 0xf4 ? 4 : 0;
    if (!len) return 0;
    // No overlong forms, surrogates or code points past U+10FFFF.
    unsigned char lo = c == 0xe0 ? 0xa0 : c == 0xf0 ? 0x90 : 0x80;
    unsigned char hi = c == 0xed ? 0x9f : c == 0xf4 ? 0x8f : 0xbf;
    if (p[1] < lo || p[1] > hi) return 0;
    for (size_t i = 2; i < len; ++i)
      if (p[i] < 0x80 || p[i] > 0xbf) return 0;
    return len;
  };
  if (cap == 0) return;
  if (put("idroid-dmg:", 11)) {
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(name); *p;) {
      unsigned char c = *p;
      if (size_t len = c >= 0x80 ? char_len(p) : 0) {
        if (!put(reinterpret_cast<const char*>(p), len)) break;
        p += len;
        continue;
      }
      bool plain = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '.' ||
                   c == '_' || c == '-';
      static const char kHex[] = "0123456789ABCDEF";
      const char esc[3] = {'%', kHex[c >> 4], kHex[c & 15]};
      if (!(plain ? put(reinterpret_cast<const char*>(p), 1) : put(esc, 3))) break;
      ++p;
    }
  }
  out[n] = 0;
}

// These are called from traps, which run on the signal stack: their buffers stay in their own
// frames (diskimage.cpp defines them noinline), not in their callers'.

// The fwprep to read images with, instead of the one beside ikernel: for tests (null).
extern const char* g_fwprep;

// Attaches the image at guest path `image`. `mount_point`: where (a guest path), or null for
// /Volumes/NAME. 0 and the mount point in `on` (an image attached already gives its
// volume's), or a Darwin errno and a message in `error`.
int attach(const char* image, const char* mount_point, bool browse, char* on, size_t on_cap, char* error,
           size_t error_cap);

// Detaches the volume mounted at guest path `on`: 0 or a Darwin errno (EBUSY while a process
// has one of its files open or mapped, unless forced).
int detach(const char* on, bool force);

// Parse only, borrowing the saved argv strings. No disk operation or lookup until
// the replacement image has loaded and a START_SUSPENDED child has resumed.
struct ExecRequest {
  const char *verb = nullptr, *target = nullptr, *mount_point = nullptr, *mount_root = nullptr;
  bool attaching = false, plist = false, quiet = false, browse = true, force = false;
};
bool plan_exec(const char* path, const char* const* argv, ExecRequest& request);
char** run_exec(const ExecRequest& request);  // argv for /bin/sh to print the result

// do_open's hook, before the open of host path `host_path` (Linux open flags): when it is
// DiskImageMounter opening a disk image, the image is attached and the process becomes a
// shell that announces and opens the volume (does not return then).
void opening(const char* host_path, int linux_flags);

// Whether this exec is the one that announces a volume coming or going: notifyutil -p
// com.apple.system.kernel.mount or .unmount. Those names are root's to post (notifyd), as
// KernelEventAgent does on macOS; the exec runs as a setuid-root one does (dyld ignores
// DYLD_ variables then), and can do nothing else.
bool root_exec(const char* path, char* const* argv);

// At boot, before the first process: the volumes an earlier boot attached are removed.
void boot();

}  // namespace idroid::diskimage
