// SPDX-License-Identifier: GPL-3.0-or-later

// Trap dispatch: every guest `svc #0x80` arrives here (SIGSYS from seccomp).
//
// x16 selects the call, as XNU's handle_svc does:
//   0x80000000      platform call (x3 = code: 2 set cthread, 3 get cthread)
//   negative        Mach trap -x16; result (kern_return_t) in x0
//   0               indirect BSD syscall, number in x0, arguments from x1
//   positive        BSD syscall; on error PSTATE.C is set and x0 = errno
#pragma once
#include <cstddef>
#include <cstdint>
#include <ucontext.h>

namespace idroid {
struct ThreadHost;
}

namespace idroid::trap {

struct Ctx {
  ucontext_t* uc;
  ThreadHost* th;
  uint64_t* x() { return reinterpret_cast<uint64_t*>(uc->uc_mcontext.regs); }
};

// A BSD result: err == 0 -> v0 (and v1 for the calls that return two values).
struct Sys {
  int err = 0;
  uint64_t v0 = 0, v1 = 0;
  static Sys ok(uint64_t v = 0, uint64_t v1 = 0) { return {0, v, v1}; }
  static Sys fail(int e) { return {e, 0, 0}; }
};

void dispatch(ucontext_t* uc);
[[noreturn]] void guest_crashed(int sig);

// The guest's memory as XNU's copyin/copyout reach it (bsd_sysctl.cpp): false where the
// bytes are not the guest's or not mapped, which is EFAULT for the caller.
bool copy_in(void* dst, uint64_t src, size_t n);
bool copy_out(uint64_t dst, const void* src, size_t n);

// Implemented per family.
Sys bsd(Ctx& c, int num, const uint64_t* a);
void task_counters(int host_pid, uint8_t (&task)[96], bool want_vsize = true);
uint64_t mach(Ctx& c, int num, const uint64_t* a);

// In a forked child: forget the parent's psynch mutex handoffs.
void reset_sync_after_fork();
bool synthetic_device(const char* host_path);
bool is_anonymous_pipe(int fd);

// NECP result readiness and lifetime (bsd_net.cpp) and effective en0 IPv4 (bsd_if.cpp).
uint32_t net_ipv4_source();
bool net_en0_ipv4(uint32_t* addr, uint32_t* mask);
void necp_route_event();
bool necp_has_route_watch();
void necp_route_tick();
void necp_duplicated(int from, int to, bool clofork = false, bool fileport = false);
int necp_clofork(int fd, int flags = -1);
void net_fd_closed(int fd);
bool net_is_internal_fd(int fd);
bool icmp_poll_err_is_readable(int fd);
ssize_t icmp_format_errqueue_packet(int fd, uint8_t ee_type, uint8_t ee_code, uint32_t offender_ip,
                                    uint32_t orig_dst_ip, const uint8_t* err_payload,
                                    size_t err_payload_len, bool peek, uint8_t* dst_buf,
                                    size_t dst_cap, bool* truncated_out = nullptr);
uint32_t net_guest_ifindex_to_host(uint32_t gif);
uint32_t net_host_ifindex_to_guest(uint32_t hif);
void necp_before_fork();
void necp_after_fork();
enum class NecpReset { Fork, Spawn, Exec };
void necp_reset(NecpReset how);

// The value of an entitlement in a program's code signature (codesign.cpp): false when it
// is absent or false; otherwise out gets its first string, or "true".
bool entitlement(const char* guest_path, const char* key, char* out, size_t cap);
void codesign_before_fork();
void codesign_after_fork(bool child);

// Shared lock for file status flag changes, initialized before the first fork.
void init_status_lock();
int spawn_open(const char* name, int flags, unsigned mode);
Sys checked_truncate(const char* name, int64_t length);
bool is_open_receiver(int fd);
bool begin_open_exec();
void end_open_exec();
void open_before_fork();
void open_after_fork(bool child);

// Serialize close and replacement against file range operations.
void reset_fd_slots_after_fork();
int close_guest_slot(int fd);
int replace_guest_slot(int from, int to, int flags);

// Shared (fsid, inode) -> guest path cache in shm (bsd_fs.cpp), used by fsgetpath /
// openbyid_np to resolve file-reference URLs and bookmarks across processes.
void init_ino_cache();
// Generate kern.bootsessionuuid once before the first fork so every guest process shares it.
void init_boot_session_uuid();
void record_inode_path(int32_t fsid, uint64_t ino, const char* guest_path, bool listed = false);
void note_inode_path(int32_t fsid, uint64_t ino, const char* guest_path);
bool lookup_inode_path(int32_t fsid, uint64_t ino, char* out, size_t cap);
bool lookup_local_inode_path(int32_t fsid, uint64_t ino, char* out, size_t cap);
bool find_inode_path(int32_t fsid, uint64_t ino, char* out, size_t cap,
                     const char* stale = nullptr);

// The volumes attached at run time (disk images: kernel/diskimage.cpp), kept in the mount
// table (bsd_fs.cpp) with the fixed ones; the table is in shm (init_ino_cache makes it).
// add_volume gives the new volume's fsid, -1 when the table is full, or -2 when a volume is
// attached or reserved at on already (a reservation whose attach was killed is freed first).
// Guest paths. from: f_mntfromname; name: the volume's (getattrlist ATTR_VOL_NAME); image: the
// image's path; size and free: the volume's (statfs), in bytes. pending: only reserved (its
// folder is not there yet): read-only already (on_attached_volume), but no query sees it (the
// mount table, is_volume, volume_of_image, list_volumes) until publish_volume with its fsid;
// cancel_volume with it gives the slot back. Both only from the process that reserved it. A
// reservation whose process is gone (an attach killed in the middle: no such process, or a
// zombie) is settled by the next add_volume or read-only check that meets it: freed, unless its
// folder is in place already, carrying token (diskimage::kMarkAttr; the attach was killed
// between moving it there and publishing it), then published: a volume mounted, read-only,
// that an eject takes away, never a writable folder the next boot deletes. One whose process
// cannot be told about (/proc unreadable) is kept.
int add_volume(const char* on, const char* from, const char* name, uint32_t flags, const char* image,
               uint64_t image_dev, uint64_t image_ino, uint64_t size, uint64_t free, bool pending = false,
               const char* token = nullptr);
bool publish_volume(int32_t fsid);
bool cancel_volume(int32_t fsid);
// The attached volumes (hdiutil info): at most cap of them, and how many.
struct AttachedVolume {
  char on[256], image[1024];
  int32_t fsid;
  uint64_t size;
};
int list_volumes(AttachedVolume* out, int cap);
bool remove_volume(const char* on);
// An attach or eject is about to make (or move a volume into) a hidden folder of /Volumes
// (diskimage::in_hidden_folder), and it is gone again: while one may be there, a descriptor's
// file is looked at by the read-only checks too (read_only_folders). Their paths are read-only
// whatever this says. One killed in the middle never says it is gone: its folder stays, until
// the next boot, and so does the look at descriptors.
void hidden_folder_made();
void hidden_folder_gone();

// The places of /Volumes, against an attach putting a volume where a guest is making something.
// A guest call that makes a new entry under /Volumes (open with O_CREAT, mkdir, mkfifo,
// symlink, link, rename's or clonefile's destination) holds this from its read-only check to
// its host call; an attach holds it while it reserves its mount point (add_volume). So the
// entry is made either before the reservation, and the mount point is no longer empty for the
// volume to move into (the attach takes another name or fails), or after it, and the check
// refuses it (EROFS): never into a volume placed in between, which an eject or the next boot
// deletes. A shared lock, taken over from a holder that died. Held only for paths under
// /Volumes; with nothing attached ever, nothing is taken.
class VolumePlaces {
 public:
  explicit VolumePlaces(const char* host_path);  // held when host_path is under the guest's /Volumes
  VolumePlaces(const char* a, const char* b);    // held when either is (a rename: RENAME_SWAP makes both)
  VolumePlaces();                                // held (an attach)
  ~VolumePlaces();
  VolumePlaces(const VolumePlaces&) = delete;
  VolumePlaces& operator=(const VolumePlaces&) = delete;

 private:
  bool held_ = false;
};

// Whether a host path is in the guest's /Volumes (not /Volumes itself).
bool under_volumes(const char* host_path);

// A destructive open (write, create, truncate, append) of host_path under /Volumes, which may
// wait (a FIFO's peer, a flock) and must not hold VolumePlaces meanwhile. Under it: the read-only
// check, and the path's folder pinned (O_PATH). The open then goes through out
// ("/proc/self/fd/N/name", the pinned folder's entry), with nothing held: never into a volume
// placed at that folder in between, since the folder it replaced is gone (nothing is made or
// found in it: ENOENT). Gives the pinned folder's descriptor (close it after the open; one of
// the kernel's own, past fileport::kPrivate), -1 for a path not under /Volumes (open host_path
// itself), or -2 with *err a Linux errno (EROFS: read-only; the folder's open error).
int pin_volume_path(const char* host_path, char* out, size_t cap, int* err);
// The mount point of the volume attached from the image file (dev, ino), if there is one.
bool volume_of_image(uint64_t image_dev, uint64_t image_ino, char* on, size_t cap);
// A non-forced eject owns the volume exclusively from before its busy scan
// through removal. Readers register only until their fd or mapping is visible.
// No shared lock is held across a potentially blocking open, flock or /proc walk.
class VolumeAccess {
 public:
  enum class Kind { Open, Eject };
  explicit VolumeAccess(const char* host_path, Kind kind = Kind::Open);
  ~VolumeAccess();
  explicit operator bool() const { return allowed_; }
  VolumeAccess(const VolumeAccess&) = delete;
  VolumeAccess& operator=(const VolumeAccess&) = delete;

 private:
  int volume_ = -1, slot_ = -1;
  uint64_t generation_ = 0;
  bool allowed_ = true;
};

bool is_volume(const char* on);
// Whether any volume is attached; whether there may be any read-only folder of /Volumes (a
// volume attached or reserved, or an attach's or eject's hidden folder); and whether a host
// path is in one (diskimage.h: they are read-only, and darwin::is_read_only_host_path says so).
bool volumes_attached();
bool read_only_folders();
bool on_attached_volume(const char* host_path);

// The device number of the volume a file is on (bsd_fs.cpp): what stat's st_dev, the
// first word of an fsid (statfs, getattrlist) and dyld's file identities all are, one per
// guest mount. By host path (resolved, as path::resolve leaves it) or descriptor; -1 when
// the file is outside the guest's root (pipes, sockets, the host's device nodes).
int32_t volume_dev(const char* host_path, bool* at_root = nullptr);
// Whether the file at host_path answers to fsid: the device it reports (volume_dev), or, for
// a file on a Mac's firmlinked trees (/Users, /Applications, ...), also the Data volume's own
// fsid, which statfs and ATTR_CMNEXT_REALFSID give for it.
bool identity_matches(int32_t fsid, const char* host_path);
// The fsid a Mac's firmlinked files report (that of "/") when fsid is the Data volume's own;
// fsid itself otherwise.
int32_t firmlink_alias(int32_t fsid);
int32_t volume_dev(int fd);
Sys quarantine_file(uint32_t call, uint64_t arg);
Sys unlink_file(const char* name);
Sys rename_files(const char* from, const char* to, unsigned flags);
bool volume_root(const char* guest);
// Prefix for the physical spelling of a Mac firmlink, or nullptr.
const char* firmlink_mount(const char* guest);

// The audit user id (auid) for an audit session id (bsd_misc.cpp), or -1 (AU_DEFAUDITID).
int32_t audit_auid_of(int32_t asid);

// Snapshot membership and metadata across session adoption/reclamation. Call outside
// the IPC lock; message construction already pins its lookup with that lock.
struct AuditIdentity { int32_t asid, auid; };
AuditIdentity audit_identity_of_pid(int32_t pid);

// fchmod_extended(fd, uid, gid, mode, xsecurity) (bsd_fs.cpp): the owner and the mode of a
// descriptor together, an id or a mode of -1 leaving it alone, ACLs not kept; the superuser
// moves the owner and the owner moves the group to one of its own. 0 or an errno.
int fchmod_extended(int fd, uint32_t uid, uint32_t gid, int32_t mode);

// POSIX named semaphores (bsd_fs.cpp).
Sys named_sem_open(const char* name, int oflag, uint32_t value);
Sys named_sem_unlink(const char* name);

const char* bsd_name(int num);
const char* mach_name(int num);

}  // namespace idroid::trap
