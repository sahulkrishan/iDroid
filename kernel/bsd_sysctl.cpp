// SPDX-License-Identifier: GPL-3.0-or-later

// sysctl: the values an iPhone 14 (iPhone14,7, D27AP, A15) on iOS 27.2.1 (24B156) reports,
// with host counts for CPUs and memory, and the device and system of the root (identity.h).
#include <sys/sysinfo.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/auxv.h>
#include <sys/random.h>
#include <sys/uio.h>
#include <unistd.h>

#include <pthread.h>
#include <cstdio>
#include <cstring>
#include <ctime>

#include "bluetooth.h"
#include "commpage.h"
#include "cpu_topo.h"
#include "darwin.h"
#include "identity.h"
#include "panel_clients.h"
#include "loader.h"
#include "log.h"
#include "memobj.h"
#include "path.h"
#include "proc.h"
#include "sensors.h"
#include "sysctl_reply.h"
#include "trap.h"
#include "vm.h"

namespace idroid { extern char g_exe_path[1024]; }
namespace idroid::trap {
Sys resolve4(const uint64_t* a);
Sys dns4(const uint64_t* a);
Sys net_mib(const int* name, unsigned n, uint64_t oldp, uint64_t oldlenp);
namespace {

namespace d = idroid::darwin;

enum class T { kStr, kI32, kI64, kOpaque };

struct Value {
  T type;
  const char* s = nullptr;
  int64_t i = 0;
  const void* p = nullptr;
  size_t len = 0;
};

using Getter = Value (*)();

struct Entry {
  const char* name;
  int oid[4];  // CTL_* numbers for the classic MIBs; {0} -> synthetic OID from the index
  Getter get;
};

int ncpu() { return static_cast<int>(sysconf(_SC_NPROCESSORS_CONF)); }
int hwcap(unsigned long bit) { return (getauxval(AT_HWCAP) & bit) != 0 ? 1 : 0; }
int hwcap2(unsigned long bit) { return (getauxval(AT_HWCAP2) & bit) != 0 ? 1 : 0; }
int64_t memsize() {
  struct sysinfo si;
  sysinfo(&si);
  return static_cast<int64_t>(si.totalram) * si.mem_unit;
}

Value str(const char* s) { return {T::kStr, s}; }
Value i32(int64_t v) { return {T::kI32, nullptr, v}; }
Value i64(int64_t v) { return {T::kI64, nullptr, v}; }

struct timeval32x { int64_t sec; int32_t usec; int32_t pad; };
timeval32x g_boottime;
const timeval32x kZeroTimeval{};

char g_boot_session_uuid[37];

const char* boot_session_uuid() {
  return g_boot_session_uuid;
}

const Entry kEntries[] = {
    {"kern.ostype", {1, 1}, [] { return str("Darwin"); }},
    {"kern.osrelease", {1, 2}, [] { return str("27.2.0"); }},
    {"kern.osrevision", {1, 3}, [] { return i32(199506); }},
    {"kern.version", {1, 4}, [] { return str(loader::is_macos()
        ? "Darwin Kernel Version 27.2.0: Tue Oct 13 21:26:30 PDT 2026; root:xnu-13432.42.3~28/RELEASE_ARM64_T8103"
        : identity::get().kern_version); }},
    {"kern.maxvnodes", {1, 5}, [] { return i32(150000); }},
    {"kern.maxproc", {1, 6}, [] { return i32(2000); }},
    {"kern.maxfiles", {1, 7}, [] { return i32(150000); }},
    {"kern.ipc.maxsockbuf", {0}, [] { return i32(d::kSbMax); }},
    {"kern.argmax", {1, 8}, [] { return i32(1048576); }},
    {"kern.securelevel", {1, 9}, [] { return i32(0); }},
    {"kern.hostname", {1, 10}, [] { return str(loader::is_macos() ? "Mac" : identity::get().hostname); }},
    {"kern.hostid", {1, 11}, [] { return i32(0); }},
    {"kern.boottime", {1, 21}, [] { return Value{T::kOpaque, nullptr, 0, &g_boottime, 16}; }},
    {"kern.waketime", {0}, [] { return Value{T::kOpaque, nullptr, 0, &kZeroTimeval, 16}; }},
    {"kern.maxfilesperproc", {1, 29}, [] { return i32(10240); }},
    {"kern.maxprocperuid", {1, 30}, [] { return i32(1000); }},
    {"kern.usrstack64", {1, 59}, [] { return i64(0x170000000); }},
    {"kern.osversion", {1, 65}, [] { return str(loader::is_macos() ? "26B131" : identity::get().os_build); }},
    {"kern.osproductversion", {0}, [] { return str(identity::get().os_version); }},
    {"kern.osproductversioncompat", {0}, [] { return str(identity::get().os_version); }},
    {"kern.osreleasetype", {0}, [] { return str("User"); }},
    {"kern.secure_kernel", {0}, [] { return i32(1); }},
    // Without a controller bluetoothd would exit on chip boot failure and
    // launchd would restart it forever. In a VM it stays up, idle (#1128).
    {"kern.hv_vmm_present", {0}, [] {
      return i32(identity::ios() && bluetooth::daemon(g_exe_path) && !bluetooth::socket_path);
    }},
    {"kern.willshutdown", {0}, [] { return i32(0); }},
    {"kern.development", {0}, [] { return i32(0); }},
    {"kern.num_tasks", {0}, [] { return i32(4096); }},
    {"kern.num_threads", {0}, [] { return i32(20480); }},
    {"kern.wq_max_threads", {0}, [] { return i32(512); }},
    {"kern.uuid", {0}, [] { return str("2E2AB47B-9C29-3D5B-9F11-2F6E6C2C1A27"); }},
    {"kern.bootsessionuuid", {0}, [] { return str(boot_session_uuid()); }},
    {"kern.osvariant_status", {0}, [] { return i64(0); }},
    {"kern.dyld_system_flags", {0}, [] { return i64(0); }},
    {"kern.monotonicclock", {0}, [] { return i32(1); }},
    // The RTC's clock, as CoreTime reads it: microseconds, and its resolution.
    {"kern.monotonicclock_usecs", {0}, [] {
       struct timespec ts;
       clock_gettime(CLOCK_REALTIME, &ts);
       return i64(int64_t{ts.tv_sec} * 1000000 + ts.tv_nsec / 1000);
     }},
    {"kern.monotonicclock_rate_usecs", {0}, [] { return i32(1); }},
    {"kern.tcsm_available", {0}, [] { return i32(0); }},
    {"kern.exclaves_status", {0}, [] { return i32(0xFF); }},  // EXCLAVES_STATUS_NOT_SUPPORTED
    {"kern.exclaves_relaxed_requirements", {0}, [] { return i32(1); }},
    {"kern.initproc_spawned", {0}, [] { return i32(1); }},
    {"kern.minimalboot", {0}, [] { return i32(0); }},
    {"kern.bootargs", {0}, [] { return str(""); }},
    {"kern.osbuildconfig", {0}, [] { return str("user"); }},
    {"kern.dyld_flags", {0}, [] { return i64(0); }},
    {"hw.osenvironment", {0}, [] { return str(""); }},
    {"hw.target", {0}, [] { return str(loader::is_macos() ? "J313AP" : identity::get().board); }},
    {"hw.jetsam_properties_product_type", {0}, [] { return str(loader::is_macos() ? "J313" : identity::get().target_type); }},
    {"hw.ephemeral_storage", {0}, [] { return i32(0); }},
    {"hw.features.allows_security_research", {0}, [] { return i32(0); }},
    {"security.mac.lockdown_mode_state", {0}, [] { return i32(0); }},
    {"security.mac.lockdown_mode_state_public", {0}, [] { return i32(0); }},
    {"kern.prng.user_reseed_count", {0}, [] { return i64(0); }},
    {"vm.ecc.enabled", {0}, [] { return i32(0); }},
    {"kern.bootobjectspath", {0}, [] { return str(""); }},
    {"kern.memorystatus_level", {0}, [] { return i32(proc::memorystatus_level()); }},
    {"hw.machine", {6, 1}, [] { return str(loader::is_macos() ? "arm64" : identity::get().machine); }},
    {"hw.model", {6, 2}, [] { return str(loader::is_macos() ? "MacBookAir10,1" : identity::get().board); }},
    {"hw.ncpu", {6, 3}, [] { return i32(ncpu()); }},
    {"hw.byteorder", {6, 4}, [] { return i32(1234); }},
    {"hw.physmem", {6, 5}, [] { return i32(memsize() > 0x7fffffff ? 0x7fffffff : memsize()); }},
    {"hw.usermem", {6, 6}, [] { return i32(memsize() > 0x7fffffff ? 0x7fffffff : memsize()); }},
    {"hw.pagesize", {6, 7}, [] { return i64(16384); }},
    {"hw.memsize", {6, 24}, [] { return i64(memsize()); }},
    {"hw.availcpu", {6, 25}, [] { return i32(ncpu()); }},
    {"hw.activecpu", {0}, [] { return i32(ncpu()); }},
    {"hw.physicalcpu", {0}, [] { return i32(ncpu()); }},
    {"hw.physicalcpu_max", {0}, [] { return i32(ncpu()); }},
    {"hw.logicalcpu", {0}, [] { return i32(ncpu()); }},
    {"hw.logicalcpu_max", {0}, [] { return i32(ncpu()); }},
    {"hw.cputype", {0}, [] { return i32(0x0100000C); }},
    {"hw.cpusubtype", {0}, [] { return i32(2); }},
    {"hw.cpu64bit_capable", {0}, [] { return i32(1); }},
    {"hw.cpufamily", {0}, [] { return i32(static_cast<int32_t>(loader::is_macos() ? 0x1b588bb3u : 0xda33d83du)); }},
    {"hw.cpusubfamily", {0}, [] { return i32(2); }},
    {"hw.cachelinesize", {0}, [] { return i64(128); }},
    {"hw.l1icachesize", {0}, [] { return i64(131072); }},
    {"hw.l1dcachesize", {0}, [] { return i64(65536); }},
    {"hw.l2cachesize", {0}, [] { return i64(4194304); }},
    {"hw.tbfrequency", {0}, [] { return i64(commpage::kFrequency); }},
    {"hw.pagesize32", {0}, [] { return i64(16384); }},
    {"hw.targettype", {0}, [] { return str(loader::is_macos() ? "J313" : identity::get().target_type); }},
    {"hw.product", {0}, [] { return str(loader::is_macos() ? "MacBookAir10,1" : identity::get().machine); }},
    {"hw.nperflevels", {0}, [] { return i32(cpu_topo::info().heterogeneous ? 2 : 1); }},
    {"hw.perflevel0.name", {0}, [] { return str("Performance"); }},
    {"hw.perflevel0.physicalcpu", {0}, [] { return i32(cpu_topo::info().p_cpus); }},
    {"hw.perflevel0.logicalcpu", {0}, [] { return i32(cpu_topo::info().p_cpus); }},
    {"hw.perflevel0.physicalcpu_max", {0}, [] { return i32(cpu_topo::info().p_cpus); }},
    {"hw.perflevel0.logicalcpu_max", {0}, [] { return i32(cpu_topo::info().p_cpus); }},
    {"hw.perflevel0.cpusperl2", {0}, [] { return i32(cpu_topo::info().p_cpus); }},
    {"hw.perflevel0.l1icachesize", {0}, [] { return i32(131072); }},
    {"hw.perflevel0.l1dcachesize", {0}, [] { return i32(65536); }},
    {"hw.perflevel0.l2cachesize", {0}, [] { return i32(4194304); }},
    {"hw.perflevel1.name", {0}, [] { return str("Efficiency"); }},
    {"hw.perflevel1.physicalcpu", {0}, [] { return i32(cpu_topo::info().e_cpus); }},
    {"hw.perflevel1.logicalcpu", {0}, [] { return i32(cpu_topo::info().e_cpus); }},
    {"hw.perflevel1.physicalcpu_max", {0}, [] { return i32(cpu_topo::info().e_cpus); }},
    {"hw.perflevel1.logicalcpu_max", {0}, [] { return i32(cpu_topo::info().e_cpus); }},
    {"hw.perflevel1.cpusperl2", {0}, [] { return i32(cpu_topo::info().e_cpus); }},
    {"hw.perflevel1.l1icachesize", {0}, [] { return i32(131072); }},
    {"hw.perflevel1.l1dcachesize", {0}, [] { return i32(65536); }},
    {"hw.perflevel1.l2cachesize", {0}, [] { return i32(4194304); }},
    {"hw.optional.arm64", {0}, [] { return i32(1); }},
    {"hw.optional.neon", {0}, [] { return i32(1); }},
    {"hw.optional.floatingpoint", {0}, [] { return i32(1); }},
    {"hw.optional.armv8_crc32", {0}, [] { return i32(hwcap(HWCAP_CRC32)); }},
    {"hw.optional.armv8_1_atomics", {0}, [] { return i32(hwcap(HWCAP_ATOMICS)); }},
    {"hw.optional.armv8_2_fhm", {0}, [] { return i32(hwcap(HWCAP_ASIMDFHM)); }},
    {"hw.optional.armv8_2_sha3", {0}, [] { return i32(hwcap(HWCAP_SHA3)); }},
    {"hw.optional.armv8_2_sha512", {0}, [] { return i32(hwcap(HWCAP_SHA512)); }},
    {"hw.optional.armv8_3_compnum", {0}, [] { return i32(hwcap(HWCAP_FCMA)); }},
    {"hw.optional.arm.FEAT_LSE", {0}, [] { return i32(hwcap(HWCAP_ATOMICS)); }},
    {"hw.optional.arm.FEAT_LSE2", {0}, [] { return i32(hwcap(HWCAP_USCAT)); }},
    {"hw.optional.arm.FEAT_FP16", {0}, [] { return i32(hwcap(HWCAP_FPHP)); }},
    {"hw.optional.arm.FEAT_FHM", {0}, [] { return i32(hwcap(HWCAP_ASIMDFHM)); }},
    {"hw.optional.arm.FEAT_DotProd", {0}, [] { return i32(hwcap(HWCAP_ASIMDDP)); }},
    {"hw.optional.arm.FEAT_FCMA", {0}, [] { return i32(hwcap(HWCAP_FCMA)); }},
    {"hw.optional.arm.FEAT_JSCVT", {0}, [] { return i32(hwcap(HWCAP_JSCVT)); }},
    {"hw.optional.arm.FEAT_LRCPC", {0}, [] { return i32(hwcap(HWCAP_LRCPC)); }},
    {"hw.optional.arm.FEAT_LRCPC2", {0}, [] { return i32(hwcap(HWCAP_ILRCPC)); }},
    {"hw.optional.arm.FEAT_SHA3", {0}, [] { return i32(hwcap(HWCAP_SHA3)); }},
    {"hw.optional.arm.FEAT_SHA512", {0}, [] { return i32(hwcap(HWCAP_SHA512)); }},
    {"hw.optional.arm.FEAT_FlagM", {0}, [] { return i32(hwcap(HWCAP_FLAGM)); }},
    {"hw.optional.arm.FEAT_FlagM2", {0}, [] { return i32(hwcap2(HWCAP2_FLAGM2)); }},
    {"hw.optional.arm.FEAT_FRINTTS", {0}, [] { return i32(hwcap2(HWCAP2_FRINT)); }},
    {"hw.optional.arm.FEAT_I8MM", {0}, [] { return i32(hwcap2(HWCAP2_I8MM)); }},
    {"hw.optional.arm.FEAT_BF16", {0}, [] { return i32(hwcap2(HWCAP2_BF16)); }},
    {"hw.optional.arm.FEAT_DIT", {0}, [] { return i32(hwcap(HWCAP_DIT)); }},
    {"hw.optional.arm.FEAT_DPB", {0}, [] { return i32(hwcap(HWCAP_DCPOP)); }},
    {"hw.optional.arm.FEAT_DPB2", {0}, [] { return i32(hwcap2(HWCAP2_DCPODP)); }},
    {"hw.optional.arm.FEAT_SB", {0}, [] { return i32(hwcap(HWCAP_SB)); }},
    {"hw.optional.arm.FEAT_BTI", {0}, [] { return i32(hwcap2(HWCAP2_BTI)); }},
    {"hw.optional.arm.FEAT_SME", {0}, [] { return i32(0); }},
    {"hw.optional.arm.FEAT_SME2", {0}, [] { return i32(0); }},
    {"hw.optional.arm.FEAT_PAuth", {0}, [] { return i32(hwcap(HWCAP_PACA)); }},
    {"hw.optional.amx_version", {0}, [] { return i32(0); }},
    {"vm.memory_pressure", {0}, [] { return i32(proc::memorystatus_level() < 25 ? 1 : 0); }},
    {"kern.memorystatus_vm_pressure_level", {0}, [] {
      int32_t lvl = proc::memorystatus_level();
      return i32(lvl >= 25 ? 1 : lvl >= 12 ? 2 : 4);
    }},
    {"vm.swapusage", {2, 5}, [] {
      struct SwapUsage { uint64_t total, avail, used; uint32_t page_size, encrypted; };
      static thread_local SwapUsage swap;
      swap = {};
      struct sysinfo si{};
      if (sysinfo(&si) == 0) {
        swap.total = static_cast<uint64_t>(si.totalswap) * si.mem_unit;
        swap.avail = static_cast<uint64_t>(si.freeswap) * si.mem_unit;
        swap.used = swap.total >= swap.avail ? swap.total - swap.avail : 0;
      }
      swap.page_size = 16384;
      return Value{T::kOpaque, nullptr, 0, &swap, sizeof swap};
    }},
    {"vm.page_free_count", {0}, [] { return i32(100000); }},
    {"vm.vm_page_free_target", {0}, [] { return i32(4000); }},
    {"vm.shared_region_pager_reclaimed", {0}, [] { return i32(0); }},
    {"vm.malloc_ranges", {0}, [] { return str("0x400000000:0x500000000 0x780000000:0xfc0000000"); }},
    {"machdep.cpu.brand_string", {0}, [] { return str(loader::is_macos() ? "Apple M1" : "Apple Silicon"); }},
    {"machdep.wake_abstime", {0}, [] { return i64(0); }},
    {"machdep.wake_conttime", {0}, [] { return i64(0); }},
    {"security.mac.amfi.developer_mode_status", {0}, [] { return i32(1); }},
    // The package tree survives disabling Sileo. Only the boot option authorizes its service.
    {"kern.idroid.packages", {0}, [] { return i32(proc::g_sileo_enabled); }},
    {"kern.idroid.bluetooth", {0}, [] { return i32(bluetooth::socket_path != nullptr); }},
    {"security.mac.sandbox.sentinel", {0}, [] { return str(".sb-00000000"); }},
};
constexpr int kCount = sizeof kEntries / sizeof kEntries[0];
constexpr int kSyntheticBase = 0x1000;  // OIDs {kSyntheticBase + index}

bool entry_visible(const Entry& e) {
  return cpu_topo::info().heterogeneous || strncmp(e.name, "hw.perflevel1.", 14) != 0;
}

const Entry* by_name(const char* n, size_t len) {
  for (const auto& e : kEntries)
    if (strlen(e.name) == len && memcmp(e.name, n, len) == 0)
      return entry_visible(e) ? &e : nullptr;
  return nullptr;
}

const Entry* by_oid(const int* oid, unsigned n) {
  if (n == 1 && oid[0] >= kSyntheticBase && oid[0] < kSyntheticBase + kCount) {
    const Entry& e = kEntries[oid[0] - kSyntheticBase];
    return entry_visible(e) ? &e : nullptr;
  }
  if (n != 2) return nullptr;
  static const struct OidTable {
    const Entry* tbl[10][128]{};
    OidTable() {
      for (const auto& e : kEntries) {
        if (e.oid[0] > 0 && e.oid[0] < 10 && e.oid[1] >= 0 && e.oid[1] < 128 &&
            !tbl[e.oid[0]][e.oid[1]]) {
          tbl[e.oid[0]][e.oid[1]] = &e;
        }
      }
    }
  } kOidTable;
  if (oid[0] > 0 && oid[0] < 10 && oid[1] >= 0 && oid[1] < 128) {
    const Entry* e = kOidTable.tbl[oid[0]][oid[1]];
    return (e && entry_visible(*e)) ? e : nullptr;
  }
  for (const auto& e : kEntries)
    if (e.oid[0] == oid[0] && e.oid[1] == oid[1])
      return entry_visible(e) ? &e : nullptr;
  return nullptr;
}

Sys read_value(const Entry& e, uint64_t oldp, uint64_t oldlenp) {
  Value v = e.get();
  int32_t i32v = static_cast<int32_t>(v.i);
  const void* src;
  size_t len;
  switch (v.type) {
    case T::kStr: src = v.s; len = strlen(v.s) + 1; break;
    case T::kI32: src = &i32v; len = 4; break;
    case T::kI64: src = &v.i; len = 8; break;
    default: src = v.p; len = v.len; break;
  }
  if (!oldlenp) return Sys::ok();
  uint64_t cap;
  memcpy(&cap, reinterpret_cast<void*>(oldlenp), 8);
  // XNU's sysctl_io_number: a 64-bit number read into an int when it fits in one
  // (getpagesize reads hw.pagesize that way).
  if (v.type == T::kI64 && oldp && cap == 4 && v.i == static_cast<int64_t>(i32v)) {
    src = &i32v;
    len = 4;
  }
  if (oldp) {
    if (cap < len && v.type != T::kStr) return Sys::fail(d::ENOMEM_);
    size_t n = cap < len ? cap : len;
    memcpy(reinterpret_cast<void*>(oldp), src, n);
    if (cap < len) {
      memcpy(reinterpret_cast<void*>(oldlenp), &n, 8);
      return Sys::fail(d::ENOMEM_);
    }
  }
  uint64_t l = len;
  memcpy(reinterpret_cast<void*>(oldlenp), &l, 8);
  return Sys::ok();
}

// Values the guest sets for names this table does not know (hw.mempath, ...): kept so
// that a later read returns them.
struct Dyn { char name[96]; uint8_t val[256]; uint32_t len; bool set; };
constexpr int kDynBase = 0x2000;  // OIDs {kDynBase + index} for these
constexpr char kIfCountName[] = "net.link.generic.system.ifcount";
constexpr int kIfCountOid[] = {4, 18, 0, 1, 1};  // Darwin net/if_mib.h
constexpr int kLocationWaitOid = 0x1ff9;  // net.idroid.location.wait (futex wait, bypassing g_dyn)
constexpr int kLocationOid = 0x1ffd;      // net.idroid.location (bypassing g_dyn)
constexpr int kResolve4Oid = 0x1fff;  // net.idroid.resolve4 (bypassing g_dyn)
constexpr int kProcCpuType = 0x1ffe;  // sysctl.proc_cputype, optionally followed by a guest PID
constexpr char kProcCpuTypeName[] = "sysctl.proc_cputype";
constexpr char kResolve4Name[] = "net.idroid.resolve4";

Sys read_proc_cputype(int32_t target, uint64_t oldp, uint64_t oldlenp, uint64_t newp) {
  if (newp) return Sys::fail(d::EPERM_);
  if (target <= 0 || proc::task_of_pid(target) < 0) return Sys::fail(d::ESRCH_);
  if (identity::ios() && proc::cred().euid != 0 && target != proc::self_pid())
    return Sys::fail(d::ESRCH_);
  static const Entry cpu_type = {"sysctl.proc_cputype", {0}, [] { return i32(0x0100000c); }};
  return read_value(cpu_type, oldp, oldlenp);
}

constexpr int kDns4Oid = 0x1ffa;  // net.idroid.dns4 (bypassing g_dyn)
constexpr char kDns4Name[] = "net.idroid.dns4";
constexpr char kMotionName[] = "net.idroid.motion";
constexpr int kMotionOid = 0x1ffb;

// One foreground sample, shared by the motion and heading callbacks in the app.
Sys motion_value(const uint64_t* a) {
  if (a[4] || !identity::phone() || !panel::motion_client(g_exe_path)) return Sys::fail(d::EPERM_);
  uint8_t sample[152];  // guest/panel/Motion.h
  uint64_t length = sizeof sample, cap = 0;
  if (!a[3]) return a[2] ? Sys::fail(d::EFAULT_) : Sys::ok();
  if (a[2] && !copy_in(&cap, a[3], sizeof cap)) return Sys::fail(d::EFAULT_);
  if (!copy_out(a[3], &length, sizeof length)) return Sys::fail(d::EFAULT_);
  if (!a[2]) return Sys::ok();
  if (cap < length) return Sys::fail(d::ENOMEM_);
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  const int len = snprintf(addr.sun_path + 1, sizeof addr.sun_path - 1, "idroid.motion.%u", getuid());
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return Sys::fail(d::EIO_);
  timeval timeout{0, 100000};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
  ucred peer{};
  socklen_t size = sizeof peer;
  bool ok = connect(fd, reinterpret_cast<sockaddr*>(&addr), offsetof(sockaddr_un, sun_path) + 1 + len) == 0 &&
            getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) == 0 && peer.uid == getuid() &&
            recv(fd, sample, sizeof sample, MSG_WAITALL) == sizeof sample;
  close(fd);
  if (!ok) return Sys::fail(d::EAGAIN_);
  return copy_out(a[2], sample, sizeof sample) ? Sys::ok() : Sys::fail(d::EFAULT_);
}

constexpr char kLocationName[] = "net.idroid.location";
constexpr char kLocationWaitName[] = "net.idroid.location.wait";

// Whether this process's program may read net.idroid.location: its signature carries
// sensors::kReaderEntitlement. Asked again only after an exec has put another program here.
bool location_reader() {
  static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
  static char checked[sizeof g_exe_path];
  static bool allowed;
  static bool atfork_registered = []() {
    pthread_atfork(nullptr, nullptr, []() {
      pthread_mutex_init(&mu, nullptr);
      checked[0] = 0;
      allowed = false;
    });
    return true;
  }();
  (void)atfork_registered;
  pthread_mutex_lock(&mu);
  struct Unlock {
    pthread_mutex_t* m;
    ~Unlock() { pthread_mutex_unlock(m); }
  } guard{&mu};
  if (strcmp(checked, g_exe_path) != 0) {
    char value[8];
    allowed = trap::entitlement(g_exe_path, sensors::kReaderEntitlement, value, sizeof value);
    std::snprintf(checked, sizeof checked, "%s", g_exe_path);
  }
  return allowed;
}

// net.idroid.location: the host's last location fix (kernel/sensors.h) for guest/location,
// read only, and only by a program entitled to it (EPERM for any other: an app gets where
// it is from locationd, as the user lets it). The value: u32 count of fixes, u32 0, i64 age
// in ms (since Android made the fix), then sensors::Fix. ENOENT before the first fix.
Sys location_value(const uint64_t* a, bool blocking_wait, ThreadHost* th) {
  struct __attribute__((packed)) Value {
    uint32_t generation, zero;
    int64_t age_ms;
    sensors::Fix fix;
  } v{};
  static_assert(sizeof v == 52);
  if (!location_reader()) return Sys::fail(d::EPERM_);
  if (!blocking_wait && a[4]) return Sys::fail(d::EPERM_);
  uint32_t seen_gen = 0;
  int32_t timeout_ms = -1;
  if (blocking_wait && a[4]) {
    if (a[5] == 4) {
      if (!copy_in(&seen_gen, a[4], 4)) return Sys::fail(d::EFAULT_);
    } else if (a[5] == 8) {
      uint32_t req[2] = {};
      if (!copy_in(req, a[4], 8)) return Sys::fail(d::EFAULT_);
      seen_gen = req[0];
      timeout_ms = static_cast<int32_t>(req[1]);
      if (timeout_ms < -1) return Sys::fail(d::EINVAL_);
    } else {
      return Sys::fail(d::EINVAL_);
    }
  }
  uint32_t generation = 0;
  int64_t age_ms = 0;
  bool ok = blocking_wait
                ? sensors::wait_location(seen_gen, timeout_ms, &v.fix, &generation, &age_ms, th)
                : sensors::location(&v.fix, &generation, &age_ms);
  if (!ok) return Sys::fail(blocking_wait ? d::EAGAIN_ : d::ENOENT_);
  v.generation = generation;
  v.age_ms = age_ms;
  if (!a[3]) return a[2] ? Sys::fail(d::EFAULT_) : Sys::ok();
  if (!a[2]) {
    uint64_t sz = sizeof v;
    return copy_out(a[3], &sz, sizeof sz) ? Sys::ok() : Sys::fail(d::EFAULT_);
  }
  uint64_t cap = 0;
  if (!copy_in(&cap, a[3], sizeof cap)) return Sys::fail(d::EFAULT_);
  if (cap < sizeof v) {
    uint64_t sz = sizeof v;
    if (!copy_out(a[3], &sz, sizeof sz)) return Sys::fail(d::EFAULT_);
    return Sys::fail(d::ENOMEM_);
  }
  if (!copy_out(a[2], &v, sizeof v)) return Sys::fail(d::EFAULT_);
  uint64_t sz = sizeof v;
  return copy_out(a[3], &sz, sizeof sz) ? Sys::ok() : Sys::fail(d::EFAULT_);
}
Dyn g_dyn[64];
int g_ndyn;

Dyn* dyn_find(const char* n, size_t len) {
  for (int i = 0; i < g_ndyn; ++i)
    if (strlen(g_dyn[i].name) == len && memcmp(g_dyn[i].name, n, len) == 0) return &g_dyn[i];
  return nullptr;
}

Sys dyn_read(const Dyn& dv, uint64_t oldp, uint64_t oldlenp) {
  if (!oldlenp) return Sys::ok();
  uint64_t cap;
  memcpy(&cap, reinterpret_cast<void*>(oldlenp), 8);
  if (oldp) {
    if (cap < dv.len) return Sys::fail(d::ENOMEM_);
    memcpy(reinterpret_cast<void*>(oldp), dv.val, dv.len);
  }
  uint64_t l = dv.len;
  memcpy(reinterpret_cast<void*>(oldlenp), &l, 8);
  return Sys::ok();
}

}  // namespace

// The guest's memory as XNU's copyin/copyout reach it: an address not mapped (writable, for
// a write) is EFAULT for the caller, not a fault in ikernel. A copy-on-write snapshot is
// write-protected until written (memobj::prepare_write).
// Only the guest's range counts: ikernel's own memory is mapped in the same process.
bool copy_in(void* dst, uint64_t src, size_t n) {
  if (!vm::range_in_guest(src, n)) return false;
  iovec local{dst, n}, remote{reinterpret_cast<void*>(src), n};
  return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(n);
}

bool copy_out(uint64_t dst, const void* src, size_t n) {
  if (!vm::range_in_guest(dst, n)) return false;
  iovec local{const_cast<void*>(src), n}, remote{reinterpret_cast<void*>(dst), n};
  auto write = [&] { return process_vm_writev(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(n); };
  return write() || (memobj::prepare_write(dst, n) && write());
}

namespace {

// KERN_PROC_PID: struct kinfo_proc (LP64, 648 bytes on arm64).
// Layout: XNU bsd/sys/sysctl.h (kinfo_proc, eproc) and bsd/sys/proc.h (extern_proc),
// as used by the Darwin 27.2 (xnu-13432.42.3) guest. Fill the fields programs read:
// the pid, the name (powerlogd runs only if its parent's is launchd's), the parent, the ids.
// A pid not in the table reads as no process: length 0.
Sys kern_proc_pid(int32_t pid, uint64_t oldp, uint64_t oldlenp) {
  if (!oldlenp) return oldp ? Sys::fail(d::EFAULT_) : Sys::ok();
  constexpr size_t kSize = 648;
  proc::Info info;
  uint64_t len = proc::info_of_pid(pid, &info) ? kSize : 0;
  if (oldp && len) {
    uint64_t cap;
    if (!copy_in(&cap, oldlenp, sizeof cap)) return Sys::fail(d::EFAULT_);
    if (cap < kSize) {
      len = 0;
      if (!copy_out(oldlenp, &len, sizeof len)) return Sys::fail(d::EFAULT_);
      return Sys::fail(d::ENOMEM_);
    }
    uint8_t b[kSize] = {};
    auto put = [&](size_t off, uint32_t v) { memcpy(b + off, &v, 4); };
    put(32, 0x4);                   // p_flag: P_LP64
    b[36] = info.exited ? 5 : 2;    // p_stat: SZOMB until its parent reaps it, else SRUN
    put(40, static_cast<uint32_t>(pid));
    memcpy(b + 243, info.comm, sizeof info.comm);  // p_comm
    const proc::Cred& cr = info.cred;
    put(392, cr.ruid);  // e_pcred
    put(396, cr.svuid);
    put(400, cr.rgid);
    put(404, cr.svgid);
    put(420, cr.euid);  // e_ucred.cr_uid
    const uint16_t group_count = 1;
    memcpy(b + 424, &group_count, sizeof group_count);  // e_ucred.cr_ngroups
    put(428, cr.egid);  // e_ucred.cr_groups[0]
    put(560, static_cast<uint32_t>(info.ppid));  // e_ppid
    put(564, proc::pgid_of(pid));               // e_pgid
    if (!copy_out(oldp, b, kSize)) return Sys::fail(d::EFAULT_);
  }
  if (!copy_out(oldlenp, &len, sizeof len)) return Sys::fail(d::EFAULT_);
  return Sys::ok();
}

// sysctl.name ({0, 1, oid...}) and sysctl.oidfmt ({0, 4, oid...}) of a variable ikernel
// has, written in pieces as XNU writes them (sysctl_reply.h write_pieces).
Sys oid_meta(int which, const int* oid, unsigned n, uint64_t oldp, uint64_t oldlenp) {
  const Entry* e = by_oid(oid, n);
  if (!e) return Sys::fail(d::ENOENT_);
  sysctl_detail::Piece pieces[2 * 12 + 1];  // CTL_MAXNAME (12) components, the dots, the NUL
  size_t count = 0;
  uint32_t kind = 0;
  if (which == 1) {
    // The dotted name, which sysctl(8) prints.
    count = sysctl_detail::name_pieces(e->name, pieces, sizeof pieces / sizeof *pieces);
    if (!count) return Sys::fail(d::ENOENT_);
  } else {
    // The kind (CTLFLAG_RD | the CTLTYPE of the value given), then the format and its
    // NUL, which sysctl(8) reads before the value.
    const Value v = e->get();
    uint32_t type = 5;  // CTLTYPE_OPAQUE
    const char* format = "";
    switch (v.type) {
      case T::kStr: type = 3; format = "A"; break;  // CTLTYPE_STRING
      case T::kI32: type = 2; format = "I"; break;  // CTLTYPE_INT
      case T::kI64: type = 4; format = "Q"; break;  // CTLTYPE_QUAD
      case T::kOpaque:
        if (!strcmp(e->name, "kern.boottime")) format = "S,timeval";
        break;
    }
    kind = 0x80000000u | type;  // CTLFLAG_RD
    pieces[count++] = {&kind, sizeof kind};
    pieces[count++] = {format, strlen(format) + 1};
  }
  int err = sysctl_detail::write_pieces(oldp, oldlenp, pieces, count, copy_in, copy_out);
  return err ? Sys::fail(err) : Sys::ok();
}

// KERN_PROCARGS2: int argc, executable path, NUL, argv[0], NUL, trailing NUL.
// Matches XNU's sysctl_procargsx: read-only, live process only, and caller must
// be root or match the target's effective UID.
Sys kern_procargs2(int32_t pid, uint64_t oldp, uint64_t oldlenp, uint64_t newp) {
  if (newp) return Sys::fail(d::EPERM_);
  if (!oldlenp) return oldp ? Sys::fail(d::EFAULT_) : Sys::ok();
  uint64_t cap = 0;
  if (oldp) {
    if (!copy_in(&cap, oldlenp, sizeof cap)) return Sys::fail(d::EFAULT_);
    constexpr uint64_t kArgMax = 1048576;
    if (cap <= sizeof(int32_t) || cap - sizeof(int32_t) > kArgMax) return Sys::fail(d::EINVAL_);
  }
  proc::Info info;
  if (pid <= 0 || !proc::info_of_pid(pid, &info) || info.exited) return Sys::fail(d::EINVAL_);
  const proc::Cred& caller = proc::cred();
  if (caller.euid != 0 && info.cred.euid != caller.euid) return Sys::fail(d::EINVAL_);
  char data[4 + path::kMax * 2 + 1];
  if (!proc::path_of(pid, data + 4, path::kMax)) return Sys::fail(d::EINVAL_);
  int32_t argc = 1;
  memcpy(data, &argc, sizeof argc);
  size_t len = strlen(data + 4) + 1;
  memcpy(data + 4 + len, data + 4, len);
  uint64_t size = 4 + 2 * len + 1;
  data[size - 1] = 0;
  if (!oldp) return copy_out(oldlenp, &size, sizeof size) ? Sys::ok() : Sys::fail(d::EFAULT_);
  uint64_t out_len = cap < size ? cap : size;
  if (!copy_out(oldp, data, out_len)) return Sys::fail(d::EFAULT_);
  return copy_out(oldlenp, &out_len, sizeof out_len) ? Sys::ok() : Sys::fail(d::EFAULT_);
}

}  // namespace

// sysctl(int* name, u_int namelen, void* oldp, size_t* oldlenp, void* newp, size_t newlen)
Sys sysctl(Ctx& c, const uint64_t* a) {
  if (!g_boottime.sec) g_boottime.sec = time(nullptr) - 60;
  const int* name = reinterpret_cast<const int*>(a[0]);
  unsigned n = static_cast<unsigned>(a[1]);
  if (n >= 2 && name[0] == 0 && name[1] == 3) {
    // sysctl.name2oid: newp = name, oldp = int[]
    auto reply_oid = [&](const void* oid, uint64_t size) {
      int e = sysctl_detail::write_oid_reply(a[2], a[3], oid, size, copy_in, copy_out);
      return e ? Sys::fail(e) : Sys::ok();
    };
    const char* nm = reinterpret_cast<const char*>(a[4]);
    size_t nl = a[5];
    while (nl && nm[nl - 1] == 0) --nl;
    if (nl == sizeof(kProcCpuTypeName) - 1 && !memcmp(nm, kProcCpuTypeName, nl)) {
      return reply_oid(&kProcCpuType, sizeof kProcCpuType);
    }
    if (nl == sizeof(kIfCountName) - 1 && !memcmp(nm, kIfCountName, nl)) {
      return reply_oid(kIfCountOid, sizeof kIfCountOid);
    }
    if (nl == sizeof(kResolve4Name) - 1 && !memcmp(nm, kResolve4Name, nl)) {
      int oid = kResolve4Oid;
      return reply_oid(&oid, sizeof oid);
    }
    if (nl == sizeof(kDns4Name) - 1 && !memcmp(nm, kDns4Name, nl)) {
      int oid = kDns4Oid;
      return reply_oid(&oid, sizeof oid);
    }
    if (nl == sizeof(kMotionName) - 1 && !memcmp(nm, kMotionName, nl))
      return reply_oid(&kMotionOid, sizeof kMotionOid);
    if (nl == sizeof(kLocationName) - 1 && !memcmp(nm, kLocationName, nl)) {
      int oid = kLocationOid;
      return reply_oid(&oid, sizeof oid);
    }
    if (nl == sizeof(kLocationWaitName) - 1 && !memcmp(nm, kLocationWaitName, nl)) {
      int oid = kLocationWaitOid;
      return reply_oid(&oid, sizeof oid);
    }
    const Entry* e = by_name(nm, nl);
    ILOG(kTrap, "  name2oid %.*s", static_cast<int>(nl), nm);
    if (!e && nl < sizeof g_dyn[0].name) {
      // Unknown: an OID that reads ENOENT until the guest writes a value.
      Dyn* dv = dyn_find(nm, nl);
      if (!dv && g_ndyn < 64) {
        dv = &g_dyn[g_ndyn++];
        memcpy(dv->name, nm, nl);
        dv->name[nl] = 0;
      }
      if (dv) {
        int oid = kDynBase + static_cast<int>(dv - g_dyn);
        ILOG(kMissing, "sysctl name2oid %.*s (unknown: settable)", static_cast<int>(nl), nm);
        return reply_oid(&oid, sizeof oid);
      }
    }
    if (!e) {
      ILOG(kMissing, "sysctl name2oid %.*s", static_cast<int>(nl), nm);
      return Sys::fail(d::ENOENT_);
    }
    int oid[2];
    unsigned on = e->oid[0] ? 2 : 1;
    if (e->oid[0]) { oid[0] = e->oid[0]; oid[1] = e->oid[1]; }
    else oid[0] = kSyntheticBase + static_cast<int>(e - kEntries);
    return reply_oid(oid, on * sizeof(int));
  }
  if (n >= 3 && name[0] == 0 && (name[1] == 1 || name[1] == 4))
    return oid_meta(name[1], name + 2, n - 2, a[2], a[3]);
  if (n == 1 && name[0] == kResolve4Oid) return resolve4(a);
  if (n == 1 && name[0] == kDns4Oid) return dns4(a);
  if ((n == 1 || n == 2) && name[0] == kProcCpuType)
    return read_proc_cputype(n == 2 ? name[1] : proc::self_pid(), a[2], a[3], a[4]);
  if (n == 1 && name[0] == kMotionOid) return motion_value(a);
  if (n == 1 && name[0] == kLocationOid) return location_value(a, false, c.th);
  if (n == 1 && name[0] == kLocationWaitOid) return location_value(a, true, c.th);
  if (n == 1 && name[0] >= kDynBase && name[0] < kDynBase + g_ndyn) {
    Dyn& dv = g_dyn[name[0] - kDynBase];
    if (a[4]) {
      dv.len = static_cast<uint32_t>(a[5] < sizeof dv.val ? a[5] : sizeof dv.val);
      memcpy(dv.val, reinterpret_cast<void*>(a[4]), dv.len);
      dv.set = true;
      return Sys::ok();
    }
    if (!dv.set) return Sys::fail(d::ENOENT_);
    return dyn_read(dv, a[2], a[3]);
  }
  const Entry* e = by_oid(name, n);
  if (!e) {
    if (n == 3 && name[0] == 1 && name[1] == 49)  // KERN_PROCARGS2
      return kern_procargs2(name[2], a[2], a[3], a[4]);
    if (n >= 2 && name[0] == 4 && (name[1] == 17 || name[1] == 18))
      return net_mib(name, n, a[2], a[3]);
    if (n == 4 && name[0] == 1 && name[1] == 14 && name[2] == 1)  // KERN_PROC, KERN_PROC_PID
      return kern_proc_pid(name[3], a[2], a[3]);
    if (n >= 2 && name[0] == 1 && name[1] == 14) {  // KERN_PROC: no process list yet
      ILOG(kMissing, "sysctl kern.proc %d", n > 2 ? name[2] : -1);
      if (a[3]) { uint64_t z = 0; memcpy(reinterpret_cast<void*>(a[3]), &z, 8); }
      return Sys::ok();
    }
    ILOG(kMissing, "sysctl oid %d.%d (%u)", n > 0 ? name[0] : -1, n > 1 ? name[1] : -1, n);
    return Sys::fail(d::ENOENT_);
  }
  if (a[4]) return Sys::ok();  // writes are accepted and ignored
  return read_value(*e, a[2], a[3]);
}

// sysctlbyname(const char* name, size_t namelen, void* oldp, size_t* oldlenp, void* newp, size_t newlen)
Sys sysctlbyname(Ctx& c, const uint64_t* a) {
  if (!g_boottime.sec) g_boottime.sec = time(nullptr) - 60;
  const char* nm = reinterpret_cast<const char*>(a[0]);
  if (a[1] == sizeof(kIfCountName) - 1 && !memcmp(nm, kIfCountName, a[1]))
    return net_mib(kIfCountOid, 5, a[2], a[3]);
  if (a[1] == sizeof(kResolve4Name) - 1 && !memcmp(nm, kResolve4Name, a[1])) return resolve4(a);
  if (a[1] == sizeof(kDns4Name) - 1 && !memcmp(nm, kDns4Name, a[1])) return dns4(a);
  if (a[1] == sizeof(kProcCpuTypeName) - 1 && !memcmp(nm, kProcCpuTypeName, a[1]))
    return read_proc_cputype(proc::self_pid(), a[2], a[3], a[4]);
  if (a[1] == sizeof(kMotionName) - 1 && !memcmp(nm, kMotionName, a[1])) return motion_value(a);
  if (a[1] == sizeof(kLocationName) - 1 && !memcmp(nm, kLocationName, a[1]))
    return location_value(a, false, c.th);
  if (a[1] == sizeof(kLocationWaitName) - 1 && !memcmp(nm, kLocationWaitName, a[1]))
    return location_value(a, true, c.th);
  const Entry* e = by_name(nm, a[1]);
  if (!e) {
    Dyn* dv = dyn_find(nm, a[1]);
    if (a[4] && a[1] < sizeof g_dyn[0].name) {  // a write: remember it
      if (!dv && g_ndyn < 64) {
        dv = &g_dyn[g_ndyn++];
        memcpy(dv->name, nm, a[1]);
        dv->name[a[1]] = 0;
      }
      if (dv) {
        dv->len = static_cast<uint32_t>(a[5] < sizeof dv->val ? a[5] : sizeof dv->val);
        memcpy(dv->val, reinterpret_cast<void*>(a[4]), dv->len);
        dv->set = true;
      }
      ILOG(kMissing, "sysctlbyname %.*s set (kept)", static_cast<int>(a[1]), nm);
      return Sys::ok();
    }
    if (dv && dv->set) return dyn_read(*dv, a[2], a[3]);
    ILOG(kMissing, "sysctlbyname %.*s", static_cast<int>(a[1]), nm);
    return Sys::fail(d::ENOENT_);
  }
  if (a[4]) return Sys::ok();
  return read_value(*e, a[2], a[3]);
}

void init_boot_session_uuid() {
  if (g_boot_session_uuid[0]) return;
  uint8_t b[16]{};
  if (getrandom(b, sizeof b, 0) != static_cast<ssize_t>(sizeof b)) {
    struct timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    uint64_t s1 = static_cast<uint64_t>(ts.tv_nsec) ^ (static_cast<uint64_t>(getpid()) << 32);
    uint64_t s2 = static_cast<uint64_t>(ts.tv_sec) ^ 0x9e3779b97f4a7c15ULL;
    memcpy(b, &s1, 8);
    memcpy(b + 8, &s2, 8);
  }
  b[6] = static_cast<uint8_t>((b[6] & 0x0f) | 0x40);  // UUID version 4
  b[8] = static_cast<uint8_t>((b[8] & 0x3f) | 0x80);  // RFC 4122 variant 1
  snprintf(g_boot_session_uuid, sizeof g_boot_session_uuid,
           "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
           b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
           b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
}

}  // namespace idroid::trap
