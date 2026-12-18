// SPDX-License-Identifier: GPL-3.0-or-later

// kqueue/kevent: knotes for mach ports and port sets, timers, user events and file
// descriptors (through a host epoll), on plain kqueues and on the process's workqueue
// kqueue, whose events are delivered to workqueue threads (WQ_FLAG_THREAD_KEVENT).
#pragma once
#include <cstdint>

#include "trap.h"

namespace idroid::kevent {

constexpr int kMaxKqs = 4096;

trap::Sys kqueue_create();
bool is_kqueue(int fd);
bool is_internal_fd(int fd);
// Register the process's NECP notification source on the existing epoll thread.
bool watch_network(int fd);
// After publishing a child or registering an EVFILT_PROC, enable the local
// process watcher. Safe before kqueue creation and while holding a table lock.
void watch_processes();
// Wake timer_main if running (without starting helper threads).
void wake_timers();
// A new stream socket: its read and write filters stay quiet until socket_ready (a connect,
// connectx or listen through any descriptor for it) or socket_connecting. Argument
// validation failures before connect leave it waiting. A child starts with none.
void socket_waiting(int fd);
void socket_ready(int fd);
// Track kqueue aliases and socket state across dup, replacement and spawn actions.
void fd_duplicated(int from, int to);
void fd_gone(int fd);
void socket_connecting(int fd);
// Reserve a dup2/dup3 destination across watch teardown and host replacement.
class FdReplacement {
 public:
  explicit FdReplacement(int fd);
  ~FdReplacement();
  FdReplacement(const FdReplacement&) = delete;
  FdReplacement& operator=(const FdReplacement&) = delete;
 private:
  int fd_;
};
// Before close or replacement: leave fd intact if moving an internal watch fails.
int fd_closed(int fd);
// The host file behind fd was replaced (dup3) while its knotes stay: registers the new one.
void fd_replaced(int fd);
trap::Sys workloop_ctl(const uint64_t* a);  // kqueue_workloop_ctl
// Synchronizes private edge-watch descriptor tracking across host fork().
void before_fork();
void after_fork(bool child);
// In a new process: no knotes, kqueues or helper threads.
void reset_after_fork();
// Discard the old image's watches under the existing event lock.
void reset_after_exec();
trap::Sys kevent(trap::Ctx& c, int which, const uint64_t* a);  // which: 363/369/374

// Workqueue side: called when a worker starts or returns with KEVENT. Applies `changes`
// (kevent_qos_s[nchanges]) to the workqueue kqueue, then collects up to 16 ready events
// into list (kevent_qos_s[16]); message data goes downwards from data_top. Returns the
// count and the remaining data bytes in *data_left.
// `manager`: collect only the knotes registered for the event manager (their qos has
// _PTHREAD_PRIORITY_EVENT_MANAGER_FLAG), else only the others.
// If requested, snapshot remaining deliverable work before releasing the lock.
// The exclusive manager must instead recheck after giving up ownership.
int workq_collect(uint64_t changes, int nchanges, uint64_t list, uint64_t data_buf,
                  uint64_t data_size, uint64_t* data_left, bool manager, bool* pending = nullptr);

// Workloops: a thread serves the workloop `id`. Applies `changes` (from
// THREAD_WORKLOOP_RETURN when `returning`), then collects its events into list (the id
// goes in the 8 bytes before it). 0 events: the workloop needs no thread now.
int workloop_collect(uint64_t id, uint64_t changes, int nchanges, uint64_t list,
                     uint64_t data_buf, uint64_t data_size, uint64_t* data_left, bool returning,
                     uint32_t thread);
// Updates a workloop's tracked servicer/owner port when the serving thread's Mach port
// name changes (for example after the guest drops its TSD send right and calls thread_self).
void workloop_rebind_thread(uint64_t id, uint32_t old_thread, uint32_t new_thread);

// Applies changes to the workqueue kqueue only.
void workq_apply(uint64_t changes, int nchanges);

// Whether the workqueue kqueue has deliverable events (a worker should be requested).
bool workq_pending(bool manager);

// Logs this process's last delivered events and recent changes (for crash reports).
void dump_recent();

}  // namespace idroid::kevent
