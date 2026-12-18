// SPDX-License-Identifier: GPL-3.0-or-later

// Kernel-object MIG services: messages sent to the task, host and thread ports are
// requests to the kernel. P1 answers them synchronously inside mach_msg (the reply is
// written into the caller's receive buffer).
#pragma once
#include <cstdint>
#include <vector>

#include "trap.h"

namespace idroid::mig {

enum class Kobj : uint8_t { kNone, kTask, kHost, kHostPriv, kThread, kClock, kSemaphore, kIoMain, kMemEntry, kIoObject, kIoIterator, kIoConnect, kFileport, kIoSurface, kVoucher, kWorkInterval, kIoInterest, kEventlink, kTaskIdentityToken, kAuditSession, kTaskInfo, kProcessorSet, kTaskName, kCount };
inline constexpr int kKobjCount = static_cast<int>(Kobj::kCount);

// Identifies a port name as a kernel object of this process (0: not one).
Kobj kobject(uint32_t name);

struct Request {
  uint32_t bits, size, remote, local, voucher, id;
  const uint8_t* body;  // after the 24-byte header
  // Filled by parse(): inline data after the descriptors and the NDR record, and the
  // port names carried by port descriptors (in order).
  uint64_t kobj_data = 0;  // the destination kernel object's data (task index, ...)
  int32_t kobj_pid = -1;   // stable guest pid captured under IPC lock for kTask/kTaskName
  const uint8_t* data = nullptr;
  uint32_t data_size = 0;
  uint32_t nports = 0;
  uint32_t ports[8] = {};
};

// Locates the inline data and the port descriptors of a request.
bool parse(Request& rq);

// A reply other modules describe: simple (ret + payload) when ret != 0 or there are no
// descriptors; otherwise complex (port descriptors, then an OOL descriptor, then NDR +
// payload when the payload is not empty).
struct ReplySpec {
  int32_t ret = 0;
  std::vector<uint32_t> ports;  // names in the caller's space
  uint32_t port_disposition = 17;  // MOVE_SEND
  uint64_t reply_notifier = 0;  // initial notifier right for the reply's first port descriptor
  const void* ool = nullptr;
  uint32_t ool_len = 0;
  bool has_ool = false;
  std::vector<uint8_t> payload;
  void u32(uint32_t v) { append(&v, 4); }
  void u64(uint64_t v) { append(&v, 8); }
  void append(const void* p, size_t n) {
    auto* b = static_cast<const uint8_t*>(p);
    payload.insert(payload.end(), b, b + n);
  }
  void pad() { while (payload.size() & 3) payload.push_back(0); }
  // MIG c_string[*:N] / array[*:N] of char outputs.
  void cstr(const char* s, size_t n) { u32(0); u32(static_cast<uint32_t>(n)); append(s, n); pad(); }
  void inband(const void* p, uint32_t n) { u32(n); append(p, n); pad(); }
};

// Builds the reply for a kernel-object request into out (capacity cap). Returns
// the MACH_MSG return code for the receive side (0 on success) and the reply size.
uint64_t serve(trap::Ctx& c, Kobj kind, const Request& rq, uint8_t* out, uint32_t cap,
               uint32_t* out_size, uint64_t* reply_notifier);

// Remaining per-process Jetsam budget in bytes (shared by TASK_VM_INFO.limit_bytes_remaining
// and BSD syscall 534 memorystatus_available_memory / os_proc_available_memory).
uint64_t self_limit_bytes_remaining();

}  // namespace idroid::mig
