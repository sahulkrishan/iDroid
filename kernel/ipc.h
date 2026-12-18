// SPDX-License-Identifier: GPL-3.0-or-later

// Mach IPC: ports, port sets, rights in the task's name space, messages and their
// queues, mk_timer ports. One task for now (P1); everything is reachable through ids
// rather than pointers so the tables can move to memory shared between processes (P2).
#pragma once
#include <cstdint>
#include <optional>

#include "mig.h"
#include "trap.h"

namespace idroid::ipc {

// Fixed names of this task's kernel-object ports (as XNU hands them out at exec).
inline constexpr uint32_t kTaskName = 0x103;
inline constexpr uint32_t kHostName = 0x203;
inline constexpr uint32_t kHostPrivName = 0x303;
inline constexpr uint32_t kClockName = 0x403;

inline constexpr int kMaxTasks = 512;
// Per-task allocation threshold on live Kind::kNormal receive ports for non-launchd tasks
// (pid != 1): enforced on port_allocate and port_construct so a leaking daemon gets
// KERN_NO_SPACE instead of exhausting the global port table. Incoming MOVE_RECEIVE and
// PORT_DESTROYED transfers still deliver above this threshold so in-flight rights are not lost.
inline constexpr uint32_t kMaxTaskRecvPorts = 16384;
void processor_set_counts(uint32_t& tasks, uint32_t& threads);
bool port_space_basic_info(int t, uint32_t& table_size, uint32_t& inuse);

// Creates the shared IPC tables (in the shared arena) and the first task.
void init(int32_t pid);
int current_task();
// Subscribe the current task to remote fileport releases. Returns its slot or -1.
int watch_fileports();
void notify_fileport_drop(int task);

// Processes: a new task for a spawned child (inherits the parent's special ports), the
// switch to it in the new process, and its teardown when the process ends.
// The guest pid of task t (-1: none).
int32_t pid_of_task(int t);
void set_task_comm(int task, const char* path_or_comm);
int task_create_for_spawn(int32_t pid, int parent_task, bool inherit_vm = false);
void become_task(int task);
// A late reaper must not destroy another process that reused the slot.
void task_destroy(int task, int32_t pid);
// A send right to task t's task port, inserted into this task's space; with a pid, only
// while task t is that process's (0 when it is not).
uint32_t task_port_name(int task, int32_t pid = -1);
// Published deferred reclamation ring range per task (for mach_vm_deferred_reclamation_buffer_query).
void set_reclaim_buffer(uint64_t addr, uint64_t size);
bool get_reclaim_buffer(int task, uint64_t* addr, uint64_t* size);
// A send right to the restricted task_name port.
uint32_t task_name_port_name(int task, int32_t expected_pid);
// Task special ports (TASK_BOOTSTRAP_PORT 4, ...): get inserts a send right into this
// task's space; set takes a name from this task's space.
int special_port_get(int task, int which, uint32_t* name);
int special_port_set(int task, int which, uint32_t name);
// Host special ports (HOST_PORT 1, HOST_PRIV_PORT 2, others set by launchd).
int host_special_get(int which, uint32_t* name);
int host_special_set(int which, uint32_t name);
// Registered ports (mach_ports_register/lookup, posix_spawn PSPA_REGISTERED_PORTS).
int registered_get(int task, int which, uint32_t* name);
int registered_set(int task, int which, uint32_t name);

uint32_t semaphore_create(int32_t value);
uint64_t semaphore_destroy(uint32_t name);
uint64_t semaphore_signal(uint32_t name, bool all);
// timeout_ns < 0: forever. A supplied signal name (even zero) must be checked before waiting.
uint64_t semaphore_wait(uint32_t name, int64_t timeout_ns, std::optional<uint32_t> signal_name = std::nullopt);
// How many threads are in semaphore_wait on it, asleep or about to be (tests/host); -1: no semaphore.
int semaphore_waiters(uint32_t name);

// Mach eventlinks: a pair of ends, a send right to each in the caller's space.
void eventlink_create(uint32_t names[2]);
// Ends the eventlink: both ends stay ports, and their waits and signals return KERN_TERMINATED.
// Consumes the send right `name` holds, as mach_eventlink_destroy does.
uint64_t eventlink_destroy(uint32_t name);
// How a thread is associated with an end: none (disassociates), the one thread, or
// whichever thread waits (MELA_OPTION_ASSOCIATE_ON_WAIT). KERN_TERMINATED once it ended.
inline constexpr uint8_t kEventlinkNoThread = 0, kEventlinkThread = 1, kEventlinkOnWait = 2;
uint64_t eventlink_associate(uint32_t name, uint8_t mode);
// Counts one on the other end and wakes its waiter.
uint64_t eventlink_signal(uint32_t name);
// Waits until this end's count is past *count (after signaling the other end, with
// `signal`), and sets *count to it (timed out: to the count it had when the wait began).
// timeout_ns < 0: forever; 0: not at all. Returns a kern_return_t: 0, KERN_INVALID_ARGUMENT
// (no thread associated), KERN_OPERATION_TIMED_OUT or KERN_TERMINATED.
uint64_t eventlink_wait(uint32_t name, uint64_t* count, bool signal, int64_t timeout_ns);

// A new kernel-object port (thread, semaphore, ...) with a send right in the task's
// space; returns its name.
uint32_t kobject_port(mig::Kobj kind, uint64_t data);
// Includes rights queued in messages, not just names in a task's space.
bool audit_session_has_port(int32_t asid);
// A send right to the one port of the registry entry `node` (kernel/iokit.cpp's index); returns
// its name, which a task that has one already keeps.
uint32_t io_object_port(uint64_t node);
// Ends the kernel object of this task that `name` stands for (a thread, a semaphore).
void kobject_destroy(uint32_t name);
// The same for the thread port of kobject_key `key`, whatever names it has now.
void kobject_destroy_key(uint64_t key);
// The kernel object behind a name (kNone if it is not one).
mig::Kobj kobject_of(uint32_t name, uint64_t* data = nullptr);
// Stable identity of an alive `kind` kernel object owned by this task behind `name` (0 if not).
uint64_t kobject_key(uint32_t name, mig::Kobj kind);
// Inserts a send right in this task's space to the alive `kind` kernel object identified
// by `key` (returns its name, or 0 if it is no longer alive in this task).
uint32_t kobject_copyout_send(uint64_t key, mig::Kobj kind);

// mach_msg return codes.
enum : uint32_t {
  MACH_MSG_SUCCESS = 0,
  MACH_SEND_INVALID_DATA = 0x10000002,
  MACH_SEND_INVALID_DEST = 0x10000003,
  MACH_SEND_TIMED_OUT = 0x10000004,
  MACH_SEND_MSG_TOO_SMALL = 0x10000008,
  MACH_SEND_INVALID_RIGHT = 0x1000000a,
  MACH_SEND_TOO_LARGE = 0x1000000e,
  MACH_SEND_INVALID_TYPE = 0x1000000f,
  MACH_SEND_INVALID_HEADER = 0x10000010,
  MACH_RCV_INVALID_NAME = 0x10004002,
  MACH_RCV_TIMED_OUT = 0x10004003,
  MACH_RCV_TOO_LARGE = 0x10004004,
  MACH_RCV_INTERRUPTED = 0x10004005,
  MACH_RCV_PORT_CHANGED = 0x10004006,
  MACH_RCV_PORT_DIED = 0x10004009,
};

// Port rights (mach_port_type_t bits).
enum : uint32_t {
  TYPE_SEND = 1u << 16,
  TYPE_RECEIVE = 1u << 17,
  TYPE_SEND_ONCE = 1u << 18,
  TYPE_PORT_SET = 1u << 19,
  TYPE_DEAD_NAME = 1u << 20,
};

// --- name space -------------------------------------------------------------------
uint32_t port_allocate(uint32_t right, int* kr_out = nullptr);  // MACH_PORT_RIGHT_RECEIVE 1, PORT_SET 3, DEAD_NAME 4
// mach_port_allocate in the space `task` (a name in this task's space) stands for: another
// task's through its task port, else this task's. A kern_return_t; *name is in that space.
int port_allocate_task(uint32_t task, uint32_t right, uint32_t* name);
// mach_port_extract_right: the checks XNU's ipc_right_copyin makes first, then, for another
// task's port, the right leaves task's space as a message would take it (copyin with
// `disposition`) and arrives in this one as *out_name, to be handed on with *out_disposition
// (MOVE_RECEIVE, MOVE_SEND or MOVE_SEND_ONCE). For this task's own port only the checks: the
// name and disposition come back as they were, for the reply to carry. KERN_INVALID_VALUE: no
// right's disposition; KERN_INVALID_NAME: a name the space does not hold; KERN_INVALID_RIGHT:
// MACH_PORT_NULL or MACH_PORT_DEAD, or a right the name does not hold (a dead name gives
// MACH_PORT_DEAD to COPY_SEND, MOVE_SEND and MOVE_SEND_ONCE only). KERN_INVALID_CAPABILITY:
// MOVE_SEND of the last reference to the space's own task or thread port, which XNU pins
// there. KERN_INVALID_TASK unless
// another task is still the one with expected_pid (mig::Request::kobj_pid).
int port_extract_right(int task, int32_t expected_pid, uint32_t name, uint32_t disposition,
                       uint32_t* out_name, uint32_t* out_disposition);
// The task whose space a task-taking call naming `task` (a name in this task's space) acts
// on: another task's through its live task port, this task's through its own. Otherwise a
// negative value, whose kern_return_t task_target_error gives, as XNU answers:
//   kTaskNoDest (MACH_SEND_INVALID_DEST): no send right by that name (MACH_PORT_NULL, a name
//     it does not hold, a dead name, a receive right or port set alone): the trap fails, and
//     so does the MIG message libsyscall falls back to;
//   kTaskNotTask (KERN_INVALID_TASK): a send right to a kernel object that is no task control
//     port (a task name port, a thread's), or a task port whose slot another task has taken
//     since. Also a send right to an ordinary port, where XNU's trap falls back to MIG and
//     sends that port the request (a Mac kills the process for it): nothing here serves it.
inline constexpr int kTaskNoDest = -1, kTaskNotTask = -2;
inline int task_target_error(int t) { return t == kTaskNoDest ? static_cast<int>(MACH_SEND_INVALID_DEST) : 16; }
int task_target(uint32_t task);
// The *_task forms act in that space (task_target_error for a negative one), resolved under
// the same lock hold as the operation: `name` is a name there, rights passed in (poly,
// notify) come from this space and rights handed back (previous) arrive in it.
int port_deallocate_task(uint32_t task, uint32_t name);
int port_mod_refs_task(uint32_t task, uint32_t name, uint32_t right, int32_t delta);
int port_insert_right_task(uint32_t task, uint32_t name, uint32_t poly, uint32_t disposition);
int port_type_task(uint32_t task, uint32_t name, uint32_t* type);
int port_request_notification_task(uint32_t task, uint32_t name, int32_t msgid, uint32_t sync,
                                   uint32_t notify, uint32_t disposition, uint32_t* previous);
uint32_t port_construct(uint64_t options_ptr, uint64_t context, int* kr_out = nullptr);
int port_destruct(uint32_t name, int32_t srdelta, uint64_t guard);
int port_destroy(int task, uint32_t name, int32_t expected_pid = -1);
int port_deallocate(uint32_t name);
int port_mod_refs(uint32_t name, uint32_t right, int32_t delta);
int port_get_refs(int task, uint32_t name, uint32_t right, uint32_t* refs);
int port_insert_right(uint32_t name, uint32_t poly, uint32_t disposition);
int port_move_member(uint32_t member, uint32_t after);   // after = 0: remove from its set
int port_insert_member(uint32_t name, uint32_t pset);
int port_extract_member(uint32_t name, uint32_t pset);
int port_type(uint32_t name, uint32_t* type);
int port_request_notification(uint32_t name, int32_t msgid, uint32_t sync, uint32_t notify,
                              uint32_t disposition, uint32_t* previous);
int port_get_attributes(uint32_t name, int32_t flavor, uint64_t info, uint64_t count_ptr);
int port_set_attributes(uint32_t name, int32_t flavor, const int32_t* info, uint32_t count);
int port_get_context(uint32_t name, uint64_t* context);
int port_set_context(uint32_t name, uint64_t context);
bool port_is_receive(uint32_t name);
// Threads blocked receiving on the port or port set `name` is in task's space (-1: neither
// there); for tests, as semaphore_waiters.
int port_receive_waiters(int task, uint32_t name);

// --- messages ----------------------------------------------------------------------
// mach_msg2 in scalar form: the header comes in registers, the rest from `buf`.
struct MsgArgs {
  uint64_t options;  // mach_msg_option64_t
  uint32_t bits, send_size, remote, local, voucher, id;
  uint64_t buf;       // user message buffer (send data and receive area)
  uint32_t rcv_size;
  uint32_t rcv_name;
  uint64_t timeout_ms;
};
uint64_t mach_msg(trap::Ctx& c, const MsgArgs& m);

// Sends a message the kernel built (a MIG reply, a notification, a timer expiry) to
// `port_name` in the task's space with `disposition` (MOVE_SEND_ONCE, ...). `msg` is a
// complete message with header; port descriptors carry names in the task's space.
uint64_t kernel_send(uint32_t dest_name, uint32_t dest_disposition, const uint8_t* msg, uint32_t size,
                     uint64_t reply_notifier = 0);

// Create the initial notifier right in the kernel. kernel_send transfers it with
// the registration reply. The watcher holds a weak key.
uint64_t io_interest_create(uint32_t wake_port, uint64_t service_node);
// Matching notifications carry the iterator itself, without a provider descriptor.
uint64_t io_matching_create(uint32_t wake_port, uint32_t iterator);
void io_interest_cancel(uint64_t key);
bool io_interest_alive(uint64_t key);
bool io_interest_notify(uint64_t key, uint32_t msg_id, const void* body, uint32_t size);

// Receive readiness for kevent: does the port or port set have a message, and its size.
bool peek(uint32_t name, uint32_t* size, uint32_t* member_name = nullptr);
// Receives into buf (kevent's MACH_RCV_MSG); returns a mach_msg return code.
uint64_t receive_into(uint32_t name, uint64_t options, uint64_t buf, uint32_t size,
                      uint32_t* out_size, uint32_t* out_member = nullptr,
                      bool* out_more = nullptr);

// kevent hooks: a knote is told when its port or set gets a message.
using ReadyHook = void (*)(uint64_t cookie);
using ReadyBatchHook = void (*)(const uint64_t* cookies, int n);
void set_ready_hook(uint32_t name, ReadyHook hook, uint64_t cookie);
void set_ready_batch_hook(ReadyBatchHook hook);
void clear_ready_hook(uint32_t name, uint64_t cookie);

// --- mk_timer ----------------------------------------------------------------------
uint32_t mk_timer_create();
int mk_timer_destroy(uint32_t name);
int mk_timer_arm(uint32_t name, uint64_t deadline_abs);
int mk_timer_cancel(uint32_t name, uint64_t* result_time);

}  // namespace idroid::ipc
