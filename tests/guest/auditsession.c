// SPDX-License-Identifier: GPL-3.0-or-later
#include <assert.h>
#include <bsm/audit.h>
#include <errno.h>
#include <mach/mach.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

// Private libbsm interfaces from bsm/audit.h.
extern mach_port_name_t audit_session_self(void);
extern au_asid_t audit_session_join(mach_port_name_t);

static void retained(const auditinfo_addr_t* want) {
  auditinfo_addr_t got = {.ai_asid = want->ai_asid};
  assert(auditon(A_GETSINFO_ADDR, &got, sizeof got) == 0);
  assert(got.ai_asid == want->ai_asid && got.ai_auid == want->ai_auid);
  assert(got.ai_mask.am_success == want->ai_mask.am_success);
  assert(got.ai_mask.am_failure == want->ai_mask.am_failure);
  assert(memcmp(&got.ai_termid, &want->ai_termid, sizeof got.ai_termid) == 0);
  assert(got.ai_flags == want->ai_flags);
}

static void churn(auditinfo_addr_t* current) {
  // More assignments than the shared table has slots. Intermediate sessions
  // have neither a process member nor a session port retaining them.
  for (int i = 0; i < 256; ++i) {
    auditinfo_addr_t next = *current;
    next.ai_asid = AU_DEFAUDITSID;
    assert(setaudit_addr(&next, sizeof next) == 0);
    assert(next.ai_asid != current->ai_asid && next.ai_asid != AU_DEFAUDITSID);
    assert(getaudit_addr(current, sizeof *current) == 0 && current->ai_asid == next.ai_asid);
  }
}

static int reading, stop_reading;

static void* read_identity(void* unused) {
  (void)unused;
  do {
    auditpinfo_addr_t info = {.ap_pid = getpid()};
    assert(auditon(A_GETPINFO_ADDR, &info, sizeof info) == 0);
    assert(info.ap_auid == (au_id_t)info.ap_asid);
    au_id_t auid;
    assert(getauid(&auid) == 0 && auid >= 200000 && auid <= 200512);
    audit_token_t token;
    mach_msg_type_number_t count = TASK_AUDIT_TOKEN_COUNT;
    assert(task_info(mach_task_self(), TASK_AUDIT_TOKEN, (task_info_t)&token, &count) == KERN_SUCCESS);
    assert(count == TASK_AUDIT_TOKEN_COUNT && token.val[0] == token.val[6]);
    __atomic_store_n(&reading, 1, __ATOMIC_RELEASE);
  } while (!__atomic_load_n(&stop_reading, __ATOMIC_ACQUIRE));
  return NULL;
}

static void concurrent_readers(auditinfo_addr_t* current) {
  // Encode the session's identity in its metadata so a mixed lookup is visible.
  current->ai_asid = 200000;
  current->ai_auid = current->ai_asid;
  assert(setaudit_addr(current, sizeof *current) == 0);
  pthread_t reader;
  assert(pthread_create(&reader, NULL, read_identity, NULL) == 0);
  while (!__atomic_load_n(&reading, __ATOMIC_ACQUIRE)) sched_yield();
  for (int i = 1; i <= 512; ++i) {
    current->ai_asid = 200000 + i;
    current->ai_auid = current->ai_asid;
    assert(setaudit_addr(current, sizeof *current) == 0);
  }
  __atomic_store_n(&stop_reading, 1, __ATOMIC_RELEASE);
  assert(pthread_join(reader, NULL) == 0);
}

int main(void) {
  auditinfo_addr_t initial, current;
  assert(getaudit_addr(&initial, sizeof initial) == 0);
  auditinfo_addr_t first = {.ai_auid = 501, .ai_asid = AU_ASSIGN_ASID,
                            .ai_termid = {.at_type = AU_IPv4}};
  assert(setaudit_addr(&first, sizeof first) == 0);
  assert(first.ai_mask.am_success == 0 && first.ai_mask.am_failure == 0);
  assert(first.ai_asid != AU_ASSIGN_ASID && first.ai_asid != AU_DEFAUDITSID);
  assert(first.ai_asid != initial.ai_asid);
  assert(getaudit_addr(&current, sizeof current) == 0);
  assert(current.ai_asid == first.ai_asid && current.ai_auid == 501);

  auditinfo_addr_t second = first;
  second.ai_asid = AU_DEFAUDITSID;
  second.ai_mask = (au_mask_t){.am_success = 0x100u, .am_failure = 0x200u};
  assert(setaudit_addr(&second, sizeof second) == 0);
  assert(second.ai_mask.am_success == 0x100u && second.ai_mask.am_failure == 0x200u);
  assert(second.ai_asid != AU_DEFAUDITSID && second.ai_asid != AU_ASSIGN_ASID);
  assert(second.ai_asid != first.ai_asid && second.ai_asid != initial.ai_asid);
  assert(getaudit_addr(&current, sizeof current) == 0 && current.ai_asid == second.ai_asid);

  size_t page = getpagesize();
  auditinfo_addr_t* ro = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  assert(ro != MAP_FAILED);
  *ro = first;
  assert(mprotect(ro, page, PROT_READ) == 0);
  assert(setaudit_addr(ro, sizeof *ro) == 0);  // An explicit ASID needs no copyout.
  assert(getaudit_addr(&current, sizeof current) == 0 && current.ai_asid == first.ai_asid);

  assert(mprotect(ro, page, PROT_READ | PROT_WRITE) == 0);
  ro->ai_asid = AU_ASSIGN_ASID;
  assert(mprotect(ro, page, PROT_READ) == 0);
  assert(setaudit_addr(ro, sizeof *ro) == -1 && errno == EFAULT);
  // As on XNU, allocation and adoption precede the failed writeback.
  assert(getaudit_addr(&current, sizeof current) == 0);
  assert(current.ai_asid != first.ai_asid && current.ai_asid != second.ai_asid);
  assert(current.ai_auid == 501 && ro->ai_asid == AU_ASSIGN_ASID);

  assert(mprotect(ro, page, PROT_NONE) == 0);
  assert(setaudit_addr(ro, sizeof *ro) == -1 && errno == EFAULT);
  auditinfo_addr_t after;
  assert(getaudit_addr(&after, sizeof after) == 0 && after.ai_asid == current.ai_asid);
  assert(munmap(ro, page) == 0);
  // Make the child's session the first reclaimable slot. Otherwise earlier
  // unreferenced slots can alternate forever without testing the child's pin.
  assert(setaudit_addr(&first, sizeof first) == 0);
  int ready[2];
  assert(pipe(ready) == 0);
  auditinfo_addr_t member = first;
  pid_t child = fork();
  assert(child >= 0);
  if (child == 0) {
    close(ready[1]);
    char c;
    assert(read(ready[0], &c, 1) == 1);
    auditinfo_addr_t got;
    assert(getaudit_addr(&got, sizeof got) == 0 && got.ai_asid == member.ai_asid);
    retained(&member);
    _exit(0);
  }
  close(ready[0]);
  churn(&current);
  retained(&initial);
  retained(&member);  // The blocked child is its only process member.
  assert(write(ready[1], "x", 1) == 1);
  close(ready[1]);
  int status;
  assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);

  auditinfo_addr_t pinned = current;
  mach_port_t pin = audit_session_self();
  assert(MACH_PORT_VALID(pin));
  churn(&current);
  retained(&pinned);
  assert(audit_session_join(pin) == pinned.ai_asid);
  assert(mach_port_deallocate(mach_task_self(), pin) == KERN_SUCCESS);

  // Move the only session right into a message, leaving no task-space name.
  pin = audit_session_self();
  mach_port_t bridge;
  assert(mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &bridge) == KERN_SUCCESS);
  mach_msg_header_t msg = {
      .msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, MACH_MSG_TYPE_MOVE_SEND),
      .msgh_size = sizeof msg, .msgh_remote_port = bridge, .msgh_local_port = pin};
  assert(mach_msg(&msg, MACH_SEND_MSG, sizeof msg, 0, MACH_PORT_NULL,
                  MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL) == MACH_MSG_SUCCESS);
  churn(&current);
  retained(&pinned);
  struct { mach_msg_header_t header; mach_msg_max_trailer_t trailer; } reply;
  assert(mach_msg(&reply.header, MACH_RCV_MSG, 0, sizeof reply, bridge,
                  MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL) == MACH_MSG_SUCCESS);
  pin = reply.header.msgh_remote_port;
  assert(MACH_PORT_VALID(pin) && audit_session_join(pin) == pinned.ai_asid);
  assert(mach_port_deallocate(mach_task_self(), pin) == KERN_SUCCESS);
  assert(mach_port_destroy(mach_task_self(), bridge) == KERN_SUCCESS);
  churn(&current);  // Last-right release must leave allocation usable.
  retained(&initial);
  concurrent_readers(&current);
  puts("done");
}
