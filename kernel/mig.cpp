// SPDX-License-Identifier: GPL-3.0-or-later

#include "mig.h"

#include <cstdio>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/sysinfo.h>
#include <sys/uio.h>
#include <unistd.h>
#include <time.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <vector>

#include "identity.h"
#include "log.h"
#include "maps_reader.h"
#include "vm.h"
#include "threads.h"
#include "ipc.h"
#include "proc.h"
#include "memobj.h"
#include "iokit.h"
#include "isa_compat.h"
#include "signals.h"
#include "trap.h"
#include "gen/mig_names.inc"

namespace idroid { extern char g_exe_path[1024]; }

namespace idroid::mig {
namespace {


constexpr int32_t KERN_SUCCESS = 0;
constexpr int32_t KERN_INVALID_ARGUMENT = 4;
constexpr int32_t KERN_NOT_SUPPORTED = 46;
constexpr int32_t MIG_BAD_ID = -303;

constexpr uint32_t MACH_MSGH_BITS_COMPLEX = 0x80000000u;
constexpr uint32_t MACH_MSG_TYPE_MOVE_SEND = 17;
constexpr uint32_t MACH_MSG_TYPE_MOVE_SEND_ONCE = 18;
constexpr uint32_t MACH_MSG_TYPE_COPY_SEND = 19;
constexpr uint32_t MACH_MSG_PORT_DESCRIPTOR = 0;

const char* routine_name(uint32_t id) {
  for (const auto& m : gen::kMigNames)
    if (m.id == id) return m.name;
  return "?";
}

template <typename T>
T arg(const Request& rq, uint32_t off) {  // offset into the inline data (after NDR)
  T v;
  memcpy(&v, rq.data + off, sizeof v);
  return v;
}

// Reply writer. Simple: header, NDR, RetCode, data. Complex: header, descriptor count,
// descriptors, NDR, data (no RetCode).
class Reply {
 public:
  Reply(const Request& rq, uint8_t* out, uint32_t cap) : rq_(rq), out_(out), cap_(cap) {}

  // Simple reply carrying ret and the given payload.
  uint32_t simple(int32_t ret, const void* data = nullptr, uint32_t len = 0) {
    header(false);
    put_ndr();
    put(&ret, 4);
    if (len) put(data, len);
    return finish();
  }

  // Complex reply with one OOL ports descriptor (names in this task, disposition) and
  // payload after the NDR record.
  uint32_t ool_ports(const uint32_t* names, uint32_t count, uint32_t disposition, const void* data,
                     uint32_t len) {
    header(true);
    uint32_t one = 1;
    put(&one, 4);
    uint64_t addr = reinterpret_cast<uint64_t>(names);
    uint8_t d[16] = {};
    memcpy(d, &addr, 8);
    d[8] = 0;            // deallocate
    d[9] = 1;            // copy: virtual copy
    d[10] = static_cast<uint8_t>(disposition);
    d[11] = 2;           // MACH_MSG_OOL_PORTS_DESCRIPTOR
    memcpy(d + 12, &count, 4);
    put(d, 16);
    put_ndr();
    if (len) put(data, len);
    return finish();
  }

  uint32_t spec(const ReplySpec& sp) {
    bool complex = sp.ret == 0 && (!sp.ports.empty() || sp.has_ool);
    if (!complex) return simple(sp.ret, sp.payload.data(), static_cast<uint32_t>(sp.payload.size()));
    header(true);
    uint32_t count = static_cast<uint32_t>(sp.ports.size()) + (sp.has_ool ? 1 : 0);
    put(&count, 4);
    for (uint32_t name : sp.ports) {
      uint32_t pad1 = 0, bits = (sp.port_disposition << 16);
      put(&name, 4);
      put(&pad1, 4);
      put(&bits, 4);
    }
    if (sp.has_ool) {
      uint64_t addr = reinterpret_cast<uint64_t>(sp.ool);
      uint8_t d[16] = {};
      memcpy(d, &addr, 8);
      d[9] = 0;   // physical copy
      d[11] = 1;  // MACH_MSG_OOL_DESCRIPTOR
      memcpy(d + 12, &sp.ool_len, 4);
      put(d, 16);
    }
    if (!sp.payload.empty()) {
      put_ndr();
      put(sp.payload.data(), static_cast<uint32_t>(sp.payload.size()));
    }
    return finish();
  }

  // Complex reply with port descriptors, then payload.
  uint32_t ports(const uint32_t* names, const uint32_t* dispositions, uint32_t n,
                 const void* data = nullptr, uint32_t len = 0) {
    header(true);
    put(&n, 4);
    for (uint32_t i = 0; i < n; ++i) {
      uint32_t name = names[i], pad1 = 0;
      uint32_t bits = (dispositions[i] << 16) | (MACH_MSG_PORT_DESCRIPTOR << 24);
      put(&name, 4);
      put(&pad1, 4);
      put(&bits, 4);
    }
    // MIG puts an NDR record after the descriptors only when inline data follows.
    if (len) {
      put_ndr();
      put(data, len);
    }
    return finish();
  }

 private:
  void header(bool complex) {
    size_ = 24;
    complex_ = complex;
  }
  void put(const void* p, uint32_t n) {
    if (size_ + n <= cap_) memcpy(out_ + size_, p, n);
    size_ += n;
  }
  void put_ndr() {
    static const uint8_t kNdr[8] = {0, 0, 0, 0, 1, 0, 0, 0};
    put(kNdr, 8);
  }
  uint32_t finish() {
    // Received header: remote = null, local = the reply port, id = request + 100.
    uint32_t bits = (MACH_MSG_TYPE_MOVE_SEND_ONCE << 8) | (complex_ ? MACH_MSGH_BITS_COMPLEX : 0);
    uint32_t h[6] = {bits, size_, 0, rq_.local, 0, rq_.id + 100};
    if (cap_ >= 24) memcpy(out_, h, 24);
    // Minimal trailer (format 0, size 8) after the message.
    uint32_t trailer[2] = {0, 8};
    if (size_ + 8 <= cap_) memcpy(out_ + size_, trailer, 8);
    return size_;
  }
  const Request& rq_;
  uint8_t* out_;
  uint32_t cap_;
  uint32_t size_ = 0;
  bool complex_ = false;
};

int ncpu() { return static_cast<int>(sysconf(_SC_NPROCESSORS_CONF)); }

// mach/processor_info.h and mach/machine.h: four cumulative natural_t
// counters per processor, in user, system, idle, nice order.
void processor_load(uint32_t* ticks, int count) {
  if (FILE* stat = fopen("/proc/stat", "re")) {
    char line[512];
    while (fgets(line, sizeof line, stat)) {
      int cpu;
      unsigned long long user, nice, system, idle, wait, irq, soft;
      if (sscanf(line, "cpu%d %llu %llu %llu %llu %llu %llu %llu", &cpu, &user, &nice,
                 &system, &idle, &wait, &irq, &soft) != 8 || cpu < 0 || cpu >= count) continue;
      auto* row = ticks + cpu * 4;
      row[0] = user;
      row[1] = system + irq + soft;
      row[2] = idle + wait;
      row[3] = nice;
    }
    fclose(stat);
    return;
  }
  // Android apps often cannot read /proc/stat. cpuidle exposes aggregate
  // idle residency in microseconds, but cannot split busy time by privilege.
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  uint64_t elapsed = ts.tv_sec * 1000000ull + ts.tv_nsec / 1000;
  for (int cpu = 0; cpu < count; ++cpu) {
    uint64_t idle = 0;
    int state = 0;
    for (;; ++state) {
      char path[128];
      snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpuidle/state%d/time", cpu, state);
      FILE* f = fopen(path, "re");
      if (!f) break;
      unsigned long long us;
      int got = fscanf(f, "%llu", &us);
      fclose(f);
      if (got != 1) break;
      idle += us;
    }
    if (state && idle <= elapsed) {
      ticks[cpu * 4] = (elapsed - idle) / 10000;
      ticks[cpu * 4 + 2] = idle / 10000;
    }
  }
}
uint64_t memsize() {
  struct sysinfo si;
  sysinfo(&si);
  return static_cast<uint64_t>(si.totalram) * si.mem_unit;
}

// HOST_VM_INFO64 reports counts in guest pages (16 KiB), even on 4 KiB hosts.
uint32_t vm_stats(int32_t* out, uint32_t cap) {
  uint32_t v[40] = {};
  FILE* f = fopen("/proc/meminfo", "re");
  if (f) {
    char line[128], key[32];
    unsigned long long kb = 0;
    while (fgets(line, sizeof line, f)) {
      if (sscanf(line, "%31s %llu", key, &kb) != 2) continue;
      uint32_t pages = static_cast<uint32_t>(kb / 16);
      if (!strcmp(key, "MemFree:")) v[0] = pages;
      else if (!strcmp(key, "Active:")) v[1] = pages;
      else if (!strcmp(key, "Inactive:")) v[2] = pages;
      else if (!strcmp(key, "Unevictable:") || !strcmp(key, "SUnreclaim:") ||
               !strcmp(key, "KernelStack:") || !strcmp(key, "PageTables:")) v[3] += pages;
      else if (!strcmp(key, "Active(file):") || !strcmp(key, "Inactive(file):")) v[34] += pages;
      else if (!strcmp(key, "Active(anon):") || !strcmp(key, "Inactive(anon):")) v[35] += pages;
    }
    fclose(f);
  }
  uint32_t n = cap < 40 ? cap : 40;
  memcpy(out, v, n * 4);
  return n;
}

// host_info / host_statistics flavors, as integer_t arrays.
uint32_t host_info(int32_t flavor, int32_t* out, uint32_t cap) {
  switch (flavor) {
    case 1: {  // HOST_BASIC_INFO
      int32_t v[12] = {ncpu(), ncpu(), static_cast<int32_t>(memsize() > 0x80000000ull ? 0x80000000u : memsize()),
                       0x0100000C, 2, 0, ncpu(), ncpu(), ncpu(), ncpu(), 0, 0};
      uint64_t mm = memsize();
      memcpy(&v[10], &mm, 8);
      uint32_t n = cap < 12 ? cap : 12;
      memcpy(out, v, n * 4);
      return n;
    }
    case 3: {  // HOST_SCHED_INFO: min_timeout, min_quantum (ms)
      int32_t v[2] = {1, 1};
      memcpy(out, v, 8);
      return 2;
    }
    case 5: {  // HOST_PRIORITY_INFO
      int32_t v[8] = {31, 47, 31, 0, 4, 63, 80, 127};
      uint32_t n = cap < 8 ? cap : 8;
      memcpy(out, v, n * 4);
      return n;
    }
    case 11: {  // HOST_CAN_HAS_DEBUGGER
      out[0] = 0;
      return 1;
    }
    case 12: {  // HOST_PREFERRED_USER_ARCH
      out[0] = 0x0100000C;
      out[1] = 2;
      return 2;
    }
    default: {
      // Statistics flavors: zeroes of the requested size.
      uint32_t n = cap > 64 ? 64 : cap;
      memset(out, 0, n * 4);
      ILOG(kMissing, "host_info flavor %d: zeroes", flavor);
      return n;
    }
  }
}

uint32_t task_info(int task, int32_t flavor, int32_t* out, uint32_t cap) {
  memset(out, 0, cap * 4);
  switch (flavor) {
    case 15: {  // TASK_AUDIT_TOKEN: auid euid egid ruid rgid pid asid pidversion
      if (cap < 8) return 0;
      int32_t pid = ipc::pid_of_task(task);
      proc::Cred cr{};
      if (pid < 0 || !proc::cred_of_pid(pid, &cr)) return 0;
      int32_t asid = proc::asid_of_pid(pid);
      int32_t v[8] = {trap::audit_auid_of(asid), static_cast<int32_t>(cr.euid), static_cast<int32_t>(cr.egid),
                      static_cast<int32_t>(cr.ruid), static_cast<int32_t>(cr.rgid), pid, asid, 1};
      memcpy(out, v, 32);
      return 8;
    }
    case 17: {  // TASK_DYLD_INFO: all_image_info_addr, size, format
      int32_t pid = ipc::pid_of_task(task);
      uint64_t addr = 0, size = 0;
      if (pid < 0 || !proc::dyld_info_of_pid(pid, &addr, &size)) return 0;
      uint64_t v[2] = {addr, size};
      memcpy(out, v, 16);
      out[4] = 1;  // TASK_DYLD_ALL_IMAGE_INFO_64
      return cap < 5 ? cap : 5;
    }
    case 25:  // TASK_WAIT_STATE_INFO (osfmk/mach/task_info.h: 2 u64 + 4 u32 = 8 words)
      return cap < 8 ? 0 : 8;
    case 20: {  // MACH_TASK_BASIC_INFO
      uint64_t v[5] = {memsize(), 64ull << 20, 64ull << 20, 0, 0};
      memcpy(out, v, 40);
      out[10] = 1;  // policy
      return cap < 12 ? cap : 12;
    }
    default:
      ILOG(kMissing, "task_info flavor %d: zeroes", flavor);
      return cap > 128 ? 128 : cap;
  }
}


}  // namespace

bool parse(Request& rq) {
  if (rq.size < 24) return false;
  const uint8_t* p = rq.body;
  const uint8_t* end = p + (rq.size - 24);
  if (rq.bits & MACH_MSGH_BITS_COMPLEX) {
    if (end - p < 4) return false;
    uint32_t count;
    memcpy(&count, p, 4);
    p += 4;
    if (count > 64) return false;
    for (uint32_t i = 0; i < count; ++i) {
      if (end - p < 12) return false;
      uint8_t type = p[11];
      if (type == 0 /*port*/) {
        if (rq.nports < 8) memcpy(&rq.ports[rq.nports++], p, 4);
        p += 12;
      } else {
        if (end - p < 16) return false;
        p += 16;  // OOL, OOL ports, guarded port
      }
    }
  }
  rq.data = end - p >= 8 ? p + 8 : end;  // Skip NDR when the request has inline data.
  rq.data_size = static_cast<uint32_t>(end - rq.data);
  return true;
}

Kobj kobject(uint32_t name) { return ipc::kobject_of(name); }

uint64_t serve(trap::Ctx& c, Kobj kind, const Request& rq, uint8_t* out, uint32_t cap,
               uint32_t* out_size, uint64_t* reply_notifier) {
  Reply r(rq, out, cap);
  uint32_t& n = *out_size;
  auto resolve_task = [&]() -> int {
    if (kind == Kobj::kTask) return static_cast<int>(rq.kobj_data);
    if (kind == Kobj::kTaskInfo) {
      int32_t want_pid = static_cast<int32_t>(rq.kobj_data >> 32);
      int want_task = static_cast<int>(static_cast<uint32_t>(rq.kobj_data));
      return (want_pid > 0 && proc::task_of_pid(want_pid) == want_task &&
              ipc::pid_of_task(want_task) == want_pid)
                 ? want_task
                 : -1;
    }
    return -1;
  };
  if ((kind == Kobj::kTaskInfo && rq.id != gen::MIG_task_info_from_user &&
       rq.id != gen::MIG_mach_port_space_basic_info && rq.id != gen::MIG_mach_vm_region_recurse) ||
      (kind == Kobj::kProcessorSet && rq.id != gen::MIG_processor_set_statistics)) {
    n = r.simple(MIG_BAD_ID);
    return 0;
  }
  int32_t buf[128];
  switch (rq.id) {
    case gen::MIG_host_processor_sets: {
      if ((kind != Kobj::kHost && kind != Kobj::kHostPriv) ||
          (identity::ios() && proc::cred().euid != 0)) {
        n = r.simple(KERN_INVALID_ARGUMENT);
        return 0;
      }
      // A single processor set. Its name exposes only aggregate statistics.
      static thread_local uint32_t name;
      name = ipc::kobject_port(Kobj::kProcessorSet, 0);
      uint32_t one = 1;
      n = r.ool_ports(&name, one, MACH_MSG_TYPE_MOVE_SEND, &one, 4);
      return 0;
    }
    case gen::MIG_processor_set_statistics: {
      if (kind != Kobj::kProcessorSet || rq.data_size < 8 ||
          arg<int32_t>(rq, 0) != 4 || arg<uint32_t>(rq, 4) < 4) {
        n = r.simple(KERN_INVALID_ARGUMENT);
        return 0;
      }
      // osfmk/mach/processor_info.h: processor_set_load_info (count, task_count, thread_count, load_average, mach_factor).
      uint32_t load[5] = {4};
      ipc::processor_set_counts(load[1], load[2]);
      n = r.simple(KERN_SUCCESS, load, sizeof load);
      return 0;
    }
    case gen::MIG_mach_port_space_basic_info: {
      if (kind != Kobj::kTask && kind != Kobj::kTaskInfo) {
        n = r.simple(MIG_BAD_ID);
        return 0;
      }
      int task = resolve_task();
      if (task < 0 || (task != ipc::current_task() && proc::cred().euid != 0)) {
        n = r.simple(KERN_INVALID_ARGUMENT);
        return 0;
      }
      // osfmk/mach_debug/ipc_info.h: ipc_info_space_basic_t (6 natural_t words).
      uint32_t info[6] = {};
      if (!ipc::port_space_basic_info(task, info[1], info[3])) {
        n = r.simple(KERN_INVALID_ARGUMENT);
        return 0;
      }
      n = r.simple(KERN_SUCCESS, info, sizeof info);
      return 0;
    }
    case gen::MIG_host_processor_info: {
      // mach_host.defs: one out-of-line array, then processor and word counts.
      if (rq.data_size < 4) { n = r.simple(KERN_INVALID_ARGUMENT); return 0; }
      int32_t flavor = arg<int32_t>(rq, 0);
      int count = ncpu();
      if (count <= 0 || (flavor != 1 && flavor != 2)) {
        n = r.simple(KERN_INVALID_ARGUMENT);
        return 0;
      }
      // The IPC layer copies the descriptor after serve() returns.
      static thread_local std::vector<uint32_t> words;
      if (flavor == 1) {  // PROCESSOR_BASIC_INFO
        words.clear();
        for (int i = 0; i < count; ++i)
          words.insert(words.end(), {0x0100000c, 2, 1, uint32_t(i), uint32_t(i == 0)});
      } else {  // PROCESSOR_CPU_LOAD_INFO
        words.assign(count * 4, 0);
        processor_load(words.data(), count);
      }
      ReplySpec sp;
      sp.has_ool = true;
      sp.ool = words.data();
      sp.ool_len = words.size() * sizeof(uint32_t);
      sp.u32(count);
      sp.u32(words.size());
      n = r.spec(sp);
      return 0;
    }
    case gen::MIG_host_info: case gen::MIG_host_statistics64_from_user: case gen::MIG_host_statistics_from_user: {
      int32_t flavor = arg<int32_t>(rq, 0);
      uint32_t cnt = arg<uint32_t>(rq, 4);
      if (cnt > 128) cnt = 128;
      uint32_t got = rq.id == gen::MIG_host_statistics64_from_user && flavor == 4
                         ? vm_stats(buf, cnt) : host_info(flavor, buf, cnt);
      // reply: NDR, RetCode, count, data
      uint8_t payload[4 + 128 * 4];
      memcpy(payload, &got, 4);
      memcpy(payload + 4, buf, got * 4);
      n = r.simple(KERN_SUCCESS, payload, 4 + got * 4);
      return 0;
    }
    case gen::MIG_host_page_size: {
      uint64_t ps = 16384;
      n = r.simple(KERN_SUCCESS, &ps, 8);
      return 0;
    }
    case gen::MIG_host_get_clock_service: {
      uint32_t name = ipc::kClockName, disp = MACH_MSG_TYPE_COPY_SEND;
      n = r.ports(&name, &disp, 1);
      return 0;
    }
    case gen::MIG_host_get_special_port_from_user: {
      // (node, which): a send right moved into the reply
      uint32_t name = 0, disp = MACH_MSG_TYPE_MOVE_SEND;
      int which = arg<int32_t>(rq, 4);
      int kr = 0;
      if (which == 3) name = ipc::kobject_port(Kobj::kIoMain, 0);  // HOST_IO_MAIN_PORT
      else kr = ipc::host_special_get(which, &name);
      n = kr ? r.simple(kr) : r.ports(&name, &disp, 1);
      return 0;
    }
    case gen::MIG_task_get_special_port_from_user: {
      // A send right is inserted into the caller's space and moved into the reply.
      uint32_t name = 0, disp = MACH_MSG_TYPE_MOVE_SEND;
      int kr = ipc::special_port_get(static_cast<int>(rq.kobj_data), arg<int32_t>(rq, 0), &name);
      ILOG(kTrap, "  task_get_special_port task %llu which %d -> kr %d name %#x",
           (unsigned long long)rq.kobj_data, arg<int32_t>(rq, 0), kr, name);
      n = kr ? r.simple(kr) : r.ports(&name, &disp, 1);
      return 0;
    }
    case gen::MIG_task_set_special_port_from_user: {
      // (which, special_port: port descriptor, COPY_SEND)
      uint32_t name = rq.nports ? rq.ports[0] : 0;
      ILOG(kLoad, "task_set_special_port task %llu which %d name %#x", (unsigned long long)rq.kobj_data,
           arg<int32_t>(rq, 0), name);
      n = r.simple(ipc::special_port_set(static_cast<int>(rq.kobj_data), arg<int32_t>(rq, 0), name));
      return 0;
    }
    case gen::MIG_task_info_from_user: {
      int32_t flavor = arg<int32_t>(rq, 0);
      uint32_t cnt = arg<uint32_t>(rq, 4);
      if (cnt > 128) cnt = 128;
      int task = static_cast<int>(rq.kobj_data);
      if (kind == Kobj::kTaskInfo) {
        int32_t want_pid = static_cast<int32_t>(rq.kobj_data >> 32);
        int want_task = static_cast<int>(static_cast<uint32_t>(rq.kobj_data));
        task = (want_pid > 0 && proc::task_of_pid(want_pid) == want_task &&
                ipc::pid_of_task(want_task) == want_pid)
                   ? want_task
                   : -1;
      }
      uint32_t got = task < 0 ? 0 : task_info(task, flavor, buf, cnt);
      if (!got) {  // the task is gone
        n = r.simple(KERN_INVALID_ARGUMENT);
        return 0;
      }
      uint8_t payload[4 + 128 * 4];
      memcpy(payload, &got, 4);
      memcpy(payload + 4, buf, got * 4);
      n = r.simple(KERN_SUCCESS, payload, 4 + got * 4);
      return 0;
    }
    case gen::MIG_task_set_info: {
      int32_t flavor = arg<int32_t>(rq, 0);
      uint32_t cnt = arg<uint32_t>(rq, 4);
      if (flavor == 17 /* TASK_DYLD_INFO */ && cnt >= 4 && cnt <= 1024 && rq.data_size >= 8 + cnt * 4) {
        int32_t pid = ipc::pid_of_task(static_cast<int>(rq.kobj_data));
        uint64_t addr = arg<uint64_t>(rq, 8);
        uint64_t size = arg<uint64_t>(rq, 16);
        if (pid >= 0 && vm::in_guest(addr)) proc::set_dyld_info(pid, addr, size);
      }
      n = r.simple(KERN_SUCCESS);
      return 0;
    }
    case gen::MIG_mach_voucher_attr_command: {
      // (voucher) key, command, in_content[*], out_content size -> out_content[*].
      // The bank attribute's BANK_PERSONA_ID (3) returns the voucher's persona;
      // BANK_PERSONA_ADOPT_ANY (4) reports whether the caller may adopt arbitrary personas.
      if (kind != Kobj::kVoucher) break;
      uint32_t key = arg<uint32_t>(rq, 0), command = arg<uint32_t>(rq, 4), in_count = arg<uint32_t>(rq, 8);
      uint32_t out_cap = in_count <= 4096 ? arg<uint32_t>(rq, 12 + ((in_count + 3) & ~3u)) : 0;
      if (key != 3 || (command != 3 && command != 4) || out_cap < 4) {
        n = r.simple(KERN_INVALID_ARGUMENT);
        return 0;
      }
      uint32_t val = command == 3 ? static_cast<uint32_t>(rq.kobj_data) : 1u;
      uint32_t payload[2] = {4, val};
      n = r.simple(KERN_SUCCESS, payload, 8);
      return 0;
    }
    case gen::MIG_semaphore_destroy:
      // (task) semaphore: a port descriptor
      n = r.simple(rq.nports ? static_cast<int>(ipc::semaphore_destroy(rq.ports[0])) : KERN_INVALID_ARGUMENT);
      return 0;
    case gen::MIG_semaphore_create: {
      // policy, value
      // The new right is the caller's only one: hand it over (MOVE_SEND).
      // The policies are FIFO (0), LIFO (2), prepost (4) and the two together.
      int32_t policy = arg<int32_t>(rq, 0), value = arg<int32_t>(rq, 4);
      if (value < 0 || (policy & ~6)) {
        n = r.simple(KERN_INVALID_ARGUMENT);
        return 0;
      }
      uint32_t name = ipc::semaphore_create(value), disp = MACH_MSG_TYPE_MOVE_SEND;
      n = r.ports(&name, &disp, 1);
      return 0;
    }
    case gen::MIG_mach_eventlink_create: {
      // (task) option -> the two ends, two port descriptors. MELC_OPTION_WITH_COPYIN (2),
      // counts kept at addresses in the caller, is not supported (by XNU either).
      if (kind != Kobj::kTask || (arg<uint32_t>(rq, 0) & 2)) {
        n = r.simple(KERN_NOT_SUPPORTED);
        return 0;
      }
      uint32_t names[2], disp[2] = {MACH_MSG_TYPE_MOVE_SEND, MACH_MSG_TYPE_MOVE_SEND};
      ipc::eventlink_create(names);
      n = r.ports(names, disp, 2);
      return 0;
    }
    case gen::MIG_task_create_identity_token: {
      // (task) -> a token naming the task, which another process can pass back for a port
      // of it (Core Audio's converters bill shared memory to their client this way). The
      // pid with the task's index: a token outlives its task, whose slot is reused.
      const int t = static_cast<int>(rq.kobj_data);
      const int32_t pid = ipc::pid_of_task(t);
      if (kind != Kobj::kTask || pid < 0) {
        n = r.simple(KERN_INVALID_ARGUMENT);
        return 0;
      }
      uint32_t name = ipc::kobject_port(Kobj::kTaskIdentityToken, static_cast<uint64_t>(pid) << 32 | static_cast<uint32_t>(t)),
               disp = MACH_MSG_TYPE_MOVE_SEND;
      n = r.ports(&name, &disp, 1);
      return 0;
    }
    case gen::MIG_task_identity_token_get_task_port: {
      // (token) flavor -> the task's port: every flavor is the task port here, as
      // task_get_special_port has it.
      if (kind != Kobj::kTaskIdentityToken) break;
      const int t = static_cast<int>(static_cast<uint32_t>(rq.kobj_data));
      uint32_t name = ipc::task_port_name(t, static_cast<int32_t>(rq.kobj_data >> 32)), disp = MACH_MSG_TYPE_MOVE_SEND;
      n = name ? r.ports(&name, &disp, 1) : r.simple(KERN_INVALID_ARGUMENT);
      return 0;
    }
    case gen::MIG_mach_eventlink_destroy:
      if (kind != Kobj::kEventlink) break;
      n = r.simple(static_cast<int>(ipc::eventlink_destroy(rq.remote)));
      return 0;
    case gen::MIG_mach_eventlink_associate:
      // (eventlink) thread, the copyin addresses and masks (unsupported, as above), option:
      // MELA_OPTION_ASSOCIATE_ON_WAIT (1) associates whichever thread waits. Which thread
      // was named is not kept (a thread's port here can be made again), only that one was.
      if (kind != Kobj::kEventlink) break;
      n = r.simple(static_cast<int>(ipc::eventlink_associate(
          rq.remote, rq.size >= 84 && (arg<uint32_t>(rq, 32) & 1) ? ipc::kEventlinkOnWait : ipc::kEventlinkThread)));
      return 0;
    case gen::MIG_mach_eventlink_disassociate:
      if (kind != Kobj::kEventlink) break;
      n = r.simple(static_cast<int>(ipc::eventlink_associate(rq.remote, ipc::kEventlinkNoThread)));
      return 0;
    case gen::MIG_mach_vm_allocate: {
      // address, size, flags
      uint64_t addr = arg<uint64_t>(rq, 0);
      int kr = vm::map_anon(&addr, arg<uint64_t>(rq, 8), 0, arg<uint32_t>(rq, 16), 3);
      n = kr ? r.simple(kr) : r.simple(KERN_SUCCESS, &addr, 8);
      return 0;
    }
    case gen::MIG_mach_vm_deallocate:
      n = r.simple(vm::deallocate(arg<uint64_t>(rq, 0), arg<uint64_t>(rq, 8)));
      return 0;
    case gen::MIG_mach_vm_protect:
      // address, size, set_maximum, new_protection
      n = r.simple(arg<int32_t>(rq, 16) ? KERN_SUCCESS
                                        : vm::protect(arg<uint64_t>(rq, 0), arg<uint64_t>(rq, 8), arg<int32_t>(rq, 20) & 7));
      return 0;
    case gen::MIG_mach_ports_lookup: {
      // _kernelrpc_mach_ports_lookup3 (same id): three port descriptors
      uint32_t names[3] = {0, 0, 0}, disp[3] = {MACH_MSG_TYPE_MOVE_SEND, MACH_MSG_TYPE_MOVE_SEND, MACH_MSG_TYPE_MOVE_SEND};
      for (int k = 0; k < 3; ++k) ipc::registered_get(static_cast<int>(rq.kobj_data), k, &names[k]);
      n = r.ports(names, disp, 3);
      return 0;
    }
    case gen::MIG_host_get_io_main: {
      // A new send right each time (names cached across fork would be stale).
      uint32_t name = ipc::kobject_port(Kobj::kIoMain, 0), disp = MACH_MSG_TYPE_MOVE_SEND;
      n = r.ports(&name, &disp, 1);
      return 0;
    }
    case gen::MIG_host_get_exception_ports:
    case gen::MIG_task_get_exception_ports_from_user:
    case gen::MIG_thread_get_exception_ports_from_user: {
      // No handlers: 32 null port descriptors, then NDR, masksCnt 0 (the other arrays
      // share that count and take no space).
      uint32_t names[32] = {}, disp[32];
      for (auto& x : disp) x = MACH_MSG_TYPE_MOVE_SEND;
      uint32_t zero = 0;
      n = r.ports(names, disp, 32, &zero, 4);
      return 0;
    }
    case gen::MIG_host_set_special_port_from_user:
      // (which, port descriptor)
      n = r.simple(ipc::host_special_set(arg<int32_t>(rq, 0), rq.nports ? rq.ports[0] : 0));
      return 0;
    case gen::MIG_host_set_exception_ports:
    case gen::MIG_task_set_exception_ports:
    case gen::MIG_thread_set_exception_ports:
      // Exceptions become signals here (no exception messages are sent): accepted.
      n = r.simple(KERN_SUCCESS);
      return 0;
    case gen::MIG_mach_ports_register:  // _kernelrpc_mach_ports_register3: three ports
      for (uint32_t k = 0; k < 3 && k < rq.nports; ++k)
        ipc::registered_set(static_cast<int>(rq.kobj_data), static_cast<int>(k), rq.ports[k]);
      n = r.simple(KERN_SUCCESS);
      return 0;
    case gen::MIG_host_set_atm_diagnostic_flag:
      n = r.simple(KERN_SUCCESS);
      return 0;
    case 8000:  // task_restartable_ranges_register (objc_msgSend's ranges)
    case 8001:  // task_restartable_ranges_synchronize
      n = r.simple(KERN_SUCCESS);
      return 0;
    case gen::MIG_mach_port_is_connection_for_service: {
      // (connection_port, service_port) -> filter_policy_id: an XPC listener checks that
      // a new peer's port belongs to its service. Every connection does; no filter policy.
      uint64_t policy = 0;
      n = r.simple(KERN_SUCCESS, &policy, 8);
      return 0;
    }
    case gen::MIG_task_suspend:
    case gen::MIG_task_resume:
      n = r.simple(proc::task_suspend_resume(static_cast<int>(rq.kobj_data), rq.id == gen::MIG_task_suspend));
      return 0;
    case gen::MIG__mach_make_memory_entry:
    case gen::MIG_mach_make_memory_entry_64: {
      // [parent port] size, offset, permission -> object_handle, size
      uint64_t size = arg<uint64_t>(rq, 0), offset = arg<uint64_t>(rq, 8);
      uint32_t perm = arg<uint32_t>(rq, 16), name = 0;
      int kr = memobj::make_entry(&size, offset, perm, rq.nports ? rq.ports[0] : 0, &name);
      if (kr) {
        n = r.simple(kr);
      } else {
        uint32_t disp = MACH_MSG_TYPE_MOVE_SEND;
        n = r.ports(&name, &disp, 1, &size, 8);
      }
      return 0;
    }
    case gen::MIG_mach_memory_entry_ownership_from_user: {
      // (memory entry) [owner] ledger_tag, ledger_flags: whose footprint the entry's pages count
      // in. Core Audio's MemorySample gives a client's sound (a system sound, the keyboard's
      // click) to the client's identity token this way before it maps it, and drops the sound
      // where the call fails. There are no ledgers here, so nothing moves; what XNU answers
      // (tests/abi/memory_entry_ownership.c), in its order: flags other than
      // VM_LEDGER_FLAGS_USER are refused; giving the pages to another task, the network tag
      // and the no-footprint flags need com.apple.private.memory.ownership_transfer (audiomxd
      // has it); then refused are tags outside VM_LEDGER_TAG_UNCHANGED..VM_LEDGER_TAG_MAX and
      // what is no entry or has no object of its own to give, and VM_LEDGER_TAG_NONE for one
      // that is not purgeable. An owner that is no task is none.
      const int32_t tag = arg<int32_t>(rq, 0), flags = arg<int32_t>(rq, 4);
      if (flags & ~3) {
        n = r.simple(KERN_INVALID_ARGUMENT);
        return 0;
      }
      const int me = ipc::current_task();
      uint64_t od = 0;
      const Kobj owner = rq.nports ? ipc::kobject_of(rq.ports[0], &od) : Kobj::kNone;
      const bool other = (owner == Kobj::kTask && static_cast<int>(od) != me) ||
                         (owner == Kobj::kTaskIdentityToken &&
                          (static_cast<int>(static_cast<uint32_t>(od)) != me ||
                           static_cast<int32_t>(od >> 32) != ipc::pid_of_task(me)));
      char value[16];
      if ((other || tag == 2 /*VM_LEDGER_TAG_NETWORK*/ || flags) &&
          !trap::entitlement(g_exe_path, "com.apple.private.memory.ownership_transfer", value, sizeof value)) {
        n = r.simple(8 /*KERN_NO_ACCESS*/);
        return 0;
      }
      const memobj::Ledger ledger =
          kind == Kobj::kMemEntry ? memobj::ledger_of(rq.kobj_data) : memobj::Ledger::kNone;
      const bool ok = tag >= -1 && tag <= 5 && ledger != memobj::Ledger::kNone &&
                      (tag != 0 || ledger == memobj::Ledger::kPurgeable);
      n = r.simple(ok ? KERN_SUCCESS : KERN_INVALID_ARGUMENT);
      return 0;
    }
    default:
      break;
  }
  if (rq.id >= 2800 && rq.id < 2900) {
    ReplySpec sp;
    if (iokit::serve(kind, rq, sp)) {
      *reply_notifier = sp.reply_notifier;
      n = r.spec(sp);
      return 0;
    }
  }
  switch (rq.id) {
    case gen::MIG_mach_vm_range_create:
      // malloc's own ranges in the right hole: nothing to reserve in a flat allocator,
      // fixed mappings into them succeed as long as they are free.
      n = r.simple(KERN_SUCCESS);
      return 0;
    case gen::MIG_mach_vm_inherit:
    case gen::MIG_mach_vm_behavior_set:
      n = r.simple(KERN_SUCCESS);
      return 0;
    case gen::MIG_mach_vm_map: {
      // [object port] address, size, mask, flags, offset, copy, cur, max, inheritance
      uint64_t addr = arg<uint64_t>(rq, 0);
      uint64_t size = arg<uint64_t>(rq, 8), mask = arg<uint64_t>(rq, 16);
      uint32_t flags = arg<uint32_t>(rq, 24);
      int32_t cur = arg<int32_t>(rq, 40);
      int target_task = static_cast<int>(rq.kobj_data);
      if (rq.nports && rq.ports[0]) {
        uint64_t idx = 0;
        if (ipc::kobject_of(rq.ports[0], &idx) != Kobj::kMemEntry) {
          ILOG(kMissing, "mach_vm_map of object %#x (not a memory entry)", rq.ports[0]);
          n = r.simple(KERN_INVALID_ARGUMENT);
          return 0;
        }
        int kr = (target_task != ipc::current_task())
                     ? memobj::map_entry_remote(target_task, idx, &addr, size, mask, flags,
                                                arg<uint64_t>(rq, 28), arg<int32_t>(rq, 36) != 0, cur & 7)
                     : memobj::map_entry(idx, &addr, size, mask, flags, arg<uint64_t>(rq, 28),
                                         arg<int32_t>(rq, 36) != 0, cur & 7);
        n = kr ? r.simple(kr) : r.simple(KERN_SUCCESS, &addr, 8);
        return 0;
      }
      if (target_task != ipc::current_task()) {
        uint64_t msz = size;
        uint32_t mport = 0;
        int kr = memobj::make_entry(&msz, 0, static_cast<uint32_t>(cur & 7) | 0x020000u /*NAMED_CREATE*/, 0, &mport);
        if (!kr) {
          uint64_t idx = 0;
          if (ipc::kobject_of(mport, &idx) == Kobj::kMemEntry)
            kr = memobj::map_entry_remote(target_task, idx, &addr, size, mask, flags, 0, false, cur & 7);
          else
            kr = KERN_INVALID_ARGUMENT;
          ipc::port_deallocate(mport);
        }
        n = kr ? r.simple(kr) : r.simple(KERN_SUCCESS, &addr, 8);
        return 0;
      }
      int kr = vm::map_anon(&addr, size, mask, flags, cur & 7);
      n = kr ? r.simple(kr) : r.simple(KERN_SUCCESS, &addr, 8);
      return 0;
    }
    case gen::MIG_mach_vm_remap: {
      // [src_task port] target_address, size, mask, flags, src_address, copy, inheritance
      // -> target_address, cur_protection, max_protection
      uint64_t addr = arg<uint64_t>(rq, 0), size = arg<uint64_t>(rq, 8), mask = arg<uint64_t>(rq, 16);
      uint32_t flags = arg<uint32_t>(rq, 24);
      uint64_t src = arg<uint64_t>(rq, 28);
      bool copy = arg<int32_t>(rq, 36) != 0;
      int cur = 0, max = 0;
      int target_task = static_cast<int>(rq.kobj_data);
      int kr = (target_task != ipc::current_task())
                   ? memobj::remap_remote(target_task, &addr, size, mask, flags, src, copy, &cur, &max)
                   : memobj::remap(&addr, size, mask, flags, src, copy, &cur, &max);
      if (!kr && cur == 5 /* read + execute */ && target_task == ipc::current_task())
        isa_compat::note_copy(src, addr, size);
      if (kr) {
        n = r.simple(kr);
      } else {
        uint8_t out8[16];
        memcpy(out8, &addr, 8);
        memcpy(out8 + 8, &cur, 4);
        memcpy(out8 + 12, &max, 4);
        n = r.simple(KERN_SUCCESS, out8, 16);
      }
      return 0;
    }
    case gen::MIG_mach_vm_region_recurse:
    case gen::MIG_mach_vm_region: {
      // (address, flavor/depth, infoCnt) -> address, size, [depth,] info, [object_name]:
      // the first mapped region at or above address from the host's map (a region here
      // is one host mapping; the PROT_NONE reservation counts as unmapped).
      uint64_t want = arg<uint64_t>(rq, 0);
      int32_t flavor = arg<int32_t>(rq, 8);
      uint32_t cnt = arg<uint32_t>(rq, 12);
      bool recurse = rq.id == gen::MIG_mach_vm_region_recurse;
      if (recurse && ((kind != Kobj::kTask && kind != Kobj::kTaskInfo) || rq.data_size < 16 || cnt < 12)) {
        n = r.simple(KERN_INVALID_ARGUMENT);
        return 0;
      }
      int target_task = resolve_task();
      bool self_task = (target_task == ipc::current_task() && target_task >= 0);
      if ((!recurse && (kind != Kobj::kTask || !self_task || (flavor != 9 && flavor != 10))) || target_task < 0) {
        ILOG(kMissing, "mach_vm_region task %llu flavor %d", (unsigned long long)rq.kobj_data, flavor);
        n = r.simple(KERN_INVALID_ARGUMENT);
        return 0;
      }
      uint64_t lo = 0, hi = 0, off = 0;
      int prot = 0;
      bool shared = false;
      if (self_task) {
        memobj::Region region;
        if (!memobj::region(want, &region)) { n = r.simple(1); return 0; }  // KERN_INVALID_ADDRESS: nothing above
        lo = region.lo;
        hi = region.hi;
        off = region.offset;
        prot = region.prot;
        shared = region.shared;
      } else {
        int32_t target_pid = ipc::pid_of_task(target_task);
        if (proc::cred().euid != 0) {
          proc::Cred tc{};
          if (identity::ios() || target_pid <= 0 || !proc::cred_of_pid(target_pid, &tc) ||
              tc.euid != proc::cred().euid) {
            n = r.simple(KERN_INVALID_ARGUMENT);
            return 0;
          }
        }
        int hp = proc::host_pid_of(target_pid);
        if (hp <= 0) { n = r.simple(KERN_INVALID_ARGUMENT); return 0; }
        char maps_path[64];
        snprintf(maps_path, sizeof maps_path, "/proc/%d/maps", hp);
        int fd = open(maps_path, O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
          memobj::MapsReader reader(want, vm::kGuestLo, vm::guest_hi());
          static thread_local char text[1 << 16];
          for (;;) {
            ssize_t got = read(fd, text, sizeof text);
            if (got <= 0) break;
            if (reader.take(text, static_cast<size_t>(got))) {
              lo = reader.lo;
              hi = reader.hi;
              off = reader.offset;
              prot = reader.prot;
              shared = reader.shared;
              break;
            }
          }
          close(fd);
        }
        if (!hi) { n = r.simple(1); return 0; }  // KERN_INVALID_ADDRESS: nothing above
      }
      ReplySpec sp;
      if (recurse) {
        // Linux exposes a flat address space. Return a leaf at depth zero.
        // osfmk/mach/vm_region.h: vm_region_submap_info_64 v0 (16 words) / short (12 words),
        // packed to four-byte alignment.
        uint32_t info[16] = {};
        info[0] = prot;
        info[1] = 7;
        info[2] = 1;
        memcpy(info + 3, &off, 8);
        // Short info omits the four per-page counts.
        uint32_t words = cnt < 16 ? 12 : 16;
        if (words == 16 && self_task) {
          long host_page = sysconf(_SC_PAGESIZE);
          if (host_page > 0 && vm::kPage >= static_cast<uint64_t>(host_page)) {
            uint64_t per = vm::kPage / static_cast<uint64_t>(host_page);
            uint64_t scan_lo = vm::round_down(lo);
            uint64_t scan_hi = vm::round_up(hi);
            uint64_t max_bytes = 64ull << 20;
            if (scan_hi > scan_lo && scan_hi - scan_lo > max_bytes) scan_hi = scan_lo + max_bytes;
            uint32_t resident = 0;
            unsigned char vec[1024];
            uint64_t chunk_bytes = ((sizeof vec / per) * per) * static_cast<uint64_t>(host_page);
            for (uint64_t cur = scan_lo; cur < scan_hi; cur += chunk_bytes) {
              size_t len = static_cast<size_t>(std::min(chunk_bytes, scan_hi - cur));
              if (::mincore(reinterpret_cast<void*>(cur), len, vec) != 0) break;
              size_t hpages = len / static_cast<size_t>(host_page);
              for (size_t i = 0; i + per <= hpages; i += per) {
                bool in = false;
                for (uint64_t k = 0; k < per; ++k) in |= (vec[i + k] & 1) != 0;
                if (in) ++resident;
              }
            }
            info[6] = resident;  // pages_resident
          }
        }
        info[words - 5] = (shared ? 4u : 2u) << 24;  // SM_SHARED / SM_PRIVATE
        sp.u64(lo);
        sp.u64(hi - lo);
        sp.u32(0);
        sp.u32(words);
        sp.append(info, words * 4);
        n = r.spec(sp);
        return 0;
      }
      sp.ports.push_back(0);  // object_name: always null
      sp.u64(lo);
      sp.u64(hi - lo);
      // vm_region_basic_info_64 (packed, 36 bytes): protection, max_protection, inheritance,
      // shared, reserved, offset, behavior, user_wired_count. Flavor 10 is the 32-bit form.
      uint32_t words = flavor == 9 ? 9 : 8;
      if (cnt < words) words = cnt;
      uint8_t info[36] = {};
      int32_t v32[5] = {prot, 7, 1 /*VM_INHERIT_COPY*/, shared, 0};
      memcpy(info, v32, 20);
      if (flavor == 9) memcpy(info + 20, &off, 8);
      else { uint32_t o32 = static_cast<uint32_t>(off); memcpy(info + 20, &o32, 4); }
      sp.u32(words);
      sp.append(info, words * 4);
      n = r.spec(sp);
      return 0;
    }
    case gen::MIG_mach_vm_copy: {
      // (source_address, size, dest_address), in the caller's own address space
      uint64_t src = arg<uint64_t>(rq, 0), size = arg<uint64_t>(rq, 8), dst = arg<uint64_t>(rq, 16);
      if (static_cast<int>(rq.kobj_data) != ipc::current_task() || !vm::range_in_guest(src, size) ||
          !vm::range_in_guest(dst, size)) {
        ILOG(kMissing, "mach_vm_copy task %llu %#llx+%#llx -> %#llx: not this task's memory",
             (unsigned long long)rq.kobj_data, (unsigned long long)src, (unsigned long long)size,
             (unsigned long long)dst);
        n = r.simple(1);  // KERN_INVALID_ADDRESS
        return 0;
      }
      int kr = memobj::vm_copy(src, size, dst);
      n = r.simple(kr);
      return 0;
    }
    case gen::MIG_mach_port_get_refs: {
      if (kind != Kobj::kTask) {
        n = r.simple(KERN_INVALID_ARGUMENT);
        return 0;
      }
      uint32_t refs = 0;
      int kr = ipc::port_get_refs(static_cast<int>(rq.kobj_data), arg<uint32_t>(rq, 0),
                                  arg<uint32_t>(rq, 4), &refs);
      n = kr ? r.simple(kr) : r.simple(KERN_SUCCESS, &refs, sizeof refs);
      return 0;
    }
    case gen::MIG_mach_port_extract_right: {
      // (name, msgt_name) -> the right, taken from the caller's space as a message would
      // (MOVE_RECEIVE, MAKE_SEND, COPY_SEND, ...) and handed back in the reply.
      uint32_t name = arg<uint32_t>(rq, 0), disp = arg<uint32_t>(rq, 4);
      if (static_cast<int>(rq.kobj_data) != ipc::current_task()) { n = r.simple(KERN_INVALID_ARGUMENT); return 0; }
      n = r.ports(&name, &disp, 1);
      return 0;
    }
    case gen::MIG_mach_vm_read: {
      // (address, size) -> data (out-of-line copy), dataCnt; the target task's memory
      uint64_t addr = arg<uint64_t>(rq, 0), size = arg<uint64_t>(rq, 8);
      int32_t hp = proc::host_pid_of(ipc::pid_of_task(static_cast<int>(rq.kobj_data)));
      if (hp < 0 || !size || size > (64u << 20)) { n = r.simple(KERN_INVALID_ARGUMENT); return 0; }
      static thread_local std::vector<uint8_t> buf;
      buf.assign(size, 0);
      struct iovec l{buf.data(), size}, rm{reinterpret_cast<void*>(addr), size};
      if (process_vm_readv(hp, &l, 1, &rm, 1, 0) != static_cast<ssize_t>(size)) {
        n = r.simple(1);  // KERN_INVALID_ADDRESS
        return 0;
      }
      ReplySpec sp;
      sp.has_ool = true;
      sp.ool = buf.data();
      sp.ool_len = static_cast<uint32_t>(size);
      uint32_t cnt = static_cast<uint32_t>(size);
      sp.payload.assign(reinterpret_cast<uint8_t*>(&cnt), reinterpret_cast<uint8_t*>(&cnt) + 4);
      n = r.spec(sp);
      return 0;
    }
    case gen::MIG_mach_port_get_context_from_user: {
      // (name) -> context (this task's own ports)
      uint64_t ctx = 0;
      int kr = ipc::port_get_context(arg<uint32_t>(rq, 0), &ctx);
      n = kr ? r.simple(kr) : r.simple(KERN_SUCCESS, &ctx, 8);
      return 0;
    }
    case gen::MIG_mach_port_set_context: {
      // (name: u32, context: u64 at offset 4 after NDR)
      n = r.simple(ipc::port_set_context(arg<uint32_t>(rq, 0), arg<uint64_t>(rq, 4)));
      return 0;
    }
    case gen::MIG_host_request_notification:  // calendar changes: never sent here
      n = r.simple(KERN_SUCCESS);
      return 0;
    case gen::MIG_clock_get_time: {
      struct timespec ts;
      clock_gettime(CLOCK_MONOTONIC, &ts);
      uint32_t v[2] = {static_cast<uint32_t>(ts.tv_sec), static_cast<uint32_t>(ts.tv_nsec)};
      n = r.simple(KERN_SUCCESS, v, 8);
      return 0;
    }
    // A garbage collector stopping the world (Boehm GC in Unity's IL2CPP): the thread is the
    // one the message was sent to, named by the port in the sender's space (this process's).
    case gen::MIG_thread_suspend:
      n = r.simple(thread_suspend_port(rq.remote));
      return 0;
    case gen::MIG_thread_resume:
      n = r.simple(thread_resume_port(rq.remote));
      return 0;
    case gen::MIG_thread_get_state_to_user: {
      // (flavor, old_stateCnt) -> old_stateCnt, old_state[old_stateCnt]
      uint32_t flavor = arg<uint32_t>(rq, 0), count = arg<uint32_t>(rq, 4);
      uint32_t reply[1 + 70] = {};
      if (count > 70) count = 70;
      int kr = thread_get_state_port(rq.remote, flavor, reply + 1, &count);
      reply[0] = count;
      n = kr ? r.simple(kr) : r.simple(KERN_SUCCESS, reply, 4 * (1 + count));
      return 0;
    }
    case gen::MIG_thread_policy_get: {
      // (flavor, count, get_default) -> policy_info[count], get_default. Policies set
      // are not kept (thread_policy_set is a hint here), so every thread is a timeshare
      // thread with nothing set. get_default comes back true where XNU sets it: for a
      // policy the thread does not have (CoreAudio reads "this is a real-time thread"
      // from THREAD_EXTENDED_POLICY coming back as a default).
      uint32_t flavor = arg<uint32_t>(rq, 0), want = arg<uint32_t>(rq, 4), get_default = arg<uint32_t>(rq, 8);
      uint32_t info[5] = {};
      uint32_t cnt;
      switch (flavor) {
        case 1: cnt = 1; info[0] = 1; break;  // THREAD_EXTENDED_POLICY: timeshare
        case 2: case 10:  // THREAD_TIME_CONSTRAINT(_WITH_PRIORITY)_POLICY: not real-time, the defaults
          cnt = flavor == 2 ? 4 : 5;
          get_default = 1;
          info[1] = 120000;  // half a quantum (10 ms) of computation, in timebase units
          info[2] = 240000;
          info[3] = 1;  // preemptible
          info[4] = 97;  // BASEPRI_RTQUEUES
          break;
        case 3: case 4: case 5: case 7: case 8: cnt = 1; break;  // PRECEDENCE, AFFINITY, BACKGROUND, LATENCY_QOS, THROUGHPUT_QOS
        case 9: cnt = 2; break;  // THREAD_QOS_POLICY: unspecified
        default: cnt = 0; break;
      }
      if (!cnt || (want < cnt && flavor != 1)) {
        n = r.simple(4 /*KERN_INVALID_ARGUMENT*/);
        return 0;
      }
      if (want < cnt) cnt = want;
      uint32_t reply[7] = {cnt};
      memcpy(reply + 1, info, 4 * cnt);
      reply[1 + cnt] = get_default;
      n = r.simple(KERN_SUCCESS, reply, 4 * (cnt + 2));
      return 0;
    }
    default:
      break;
  }
  // Routines that only need success: set-calls and policy hints.
  switch (rq.id) {
    case gen::MIG_mach_port_assert_attributes:  // launchd checks its service ports' attributes
    case gen::MIG_task_policy_set:
    case gen::MIG_thread_policy_set:
    case gen::MIG_thread_policy:
    case gen::MIG_mach_port_set_attributes:
      n = r.simple(KERN_SUCCESS);
      return 0;
    default:
      break;
  }
  ILOG(kMissing, "MIG %u %s on kobject %d", rq.id, routine_name(rq.id), static_cast<int>(kind));
  n = r.simple(MIG_BAD_ID);
  (void)c;
  (void)KERN_NOT_SUPPORTED;
  return 0;
}

}  // namespace idroid::mig
