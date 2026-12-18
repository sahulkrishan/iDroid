// SPDX-License-Identifier: GPL-3.0-or-later

// TASK_DYLD_INFO: count validation (legacy 4-word and full 5-word ABI), task-name privilege
// rejection, readable dyld_all_image_infos header, fork inheritance, and suspended spawn success/failure.
#include <errno.h>
#include <mach-o/dyld_images.h>
#include <mach/mach.h>
#include <mach/mig_errors.h>
#include <mach/ndr.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;
extern kern_return_t mach_vm_read(vm_map_t, mach_vm_address_t, mach_vm_size_t, vm_offset_t*,
                                  mach_msg_type_number_t*);
extern kern_return_t mach_vm_deallocate(vm_map_t, mach_vm_address_t, mach_vm_size_t);

static int malformed_task_info(mach_port_t self, int payload_words, int complex) {
  union { mach_msg_header_t h; uint8_t bytes[256]; } msg = {0};
  mach_port_t reply = MACH_PORT_NULL;
  if (mach_port_allocate(self, MACH_PORT_RIGHT_RECEIVE, &reply) != KERN_SUCCESS) return 1;
  msg.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE) |
                     (complex ? MACH_MSGH_BITS_COMPLEX : 0);
  msg.h.msgh_remote_port = self;
  msg.h.msgh_local_port = reply;
  msg.h.msgh_id = 3405;  // task_info_from_user, XNU osfmk/mach/task.defs
  size_t ndr = sizeof msg.h + (complex ? sizeof(mach_msg_body_t) : 0);
  memcpy(msg.bytes + ndr, &NDR_record, sizeof NDR_record);
  uint32_t args[3] = {TASK_DYLD_INFO, TASK_DYLD_INFO_COUNT, 0};
  memcpy(msg.bytes + ndr + sizeof NDR_record, args, payload_words * sizeof(uint32_t));
  msg.h.msgh_size = (mach_msg_size_t)(ndr + sizeof NDR_record + payload_words * sizeof(uint32_t));
  kern_return_t kr = mach_msg(&msg.h, MACH_SEND_MSG | MACH_RCV_MSG | MACH_RCV_TIMEOUT,
                               msg.h.msgh_size, sizeof msg, reply, 2000, MACH_PORT_NULL);
  int32_t result = 0;
  if (kr == KERN_SUCCESS && msg.h.msgh_size >= sizeof msg.h + sizeof NDR_record + sizeof result)
    memcpy(&result, msg.bytes + sizeof msg.h + sizeof NDR_record, sizeof result);
  mach_port_destruct(self, reply, 0, 0);
  return kr != KERN_SUCCESS || result != MIG_BAD_ARGUMENTS;
}

// Pass the executable check but fail in the child's Mach-O loader. The
// caller must get the loader error and see no child to wait for.
static int suspended_load_failure(const posix_spawnattr_t* attr) {
  char path[] = "/tmp/taskdyld.XXXXXX";
  int fd = mkstemp(path);
  if (fd < 0) return 1;
  int bad = write(fd, "invalid", 7) != 7 || fchmod(fd, 0700) != 0;
  bad |= close(fd) != 0;
  if (!bad) {
    char* args[] = {path, NULL};
    pid_t pid = 0;
    int err = posix_spawn(&pid, path, NULL, attr, args, environ);
    if (err == 0 && pid > 0) {
      kill(pid, SIGKILL);
      waitpid(pid, NULL, 0);
    }
    int status;
    pid_t child = wait4(-1, &status, WNOHANG, NULL);
    int wait_err = errno;
    if (err != ENOEXEC || child != -1 || wait_err != ECHILD) {
      printf("invalid suspended image: spawn=%d wait4=%d errno=%d\n", err, child, wait_err);
      bad = 1;
    }
  }
  return unlink(path) != 0 || bad;
}

int main(int argc, char** argv) {
  if (argc > 1 && argv[1][0] == 'c') return 0;

  mach_port_t self = mach_task_self();
  int bad = 0;
  bad |= malformed_task_info(self, 1, 0);
  bad |= malformed_task_info(self, 3, 0);
  bad |= malformed_task_info(self, 2, 1);

  // Undersized buffers (< 4 words) fail with KERN_INVALID_ARGUMENT.
  task_dyld_info_data_t info = {0};
  mach_msg_type_number_t cnt = 0;
  bad |= task_info(self, TASK_DYLD_INFO, (task_info_t)&info, &cnt) != KERN_INVALID_ARGUMENT;
  cnt = 3;
  bad |= task_info(self, TASK_DYLD_INFO, (task_info_t)&info, &cnt) != KERN_INVALID_ARGUMENT;

  // task_name_for_pid returns a restricted port: MACH_TASK_BASIC_INFO succeeds, while
  // TASK_DYLD_INFO, task_get_special_port, and task_suspend are rejected.
  mach_port_t tname = MACH_PORT_NULL;
  if (task_name_for_pid(self, getpid(), &tname) != KERN_SUCCESS || tname == MACH_PORT_NULL) {
    bad = 1;
  } else {
    mach_task_basic_info_data_t binfo = {0};
    mach_msg_type_number_t bcnt = MACH_TASK_BASIC_INFO_COUNT;
    bad |= task_info(tname, MACH_TASK_BASIC_INFO, (task_info_t)&binfo, &bcnt) != KERN_SUCCESS;
    task_dyld_info_data_t dinfo = {0};
    mach_msg_type_number_t dcnt = TASK_DYLD_INFO_COUNT;
    bad |= task_info(tname, TASK_DYLD_INFO, (task_info_t)&dinfo, &dcnt) != KERN_INVALID_ARGUMENT;
    mach_port_t sp = MACH_PORT_NULL;
    bad |= task_get_special_port(tname, TASK_KERNEL_PORT, &sp) != KERN_INVALID_ARGUMENT;
    bad |= sp != MACH_PORT_NULL;
    bad |= task_suspend(tname) != KERN_INVALID_ARGUMENT;
    bad |= mach_port_deallocate(self, tname) != KERN_SUCCESS;
  }

  // Legacy 4-word caller receives address and size.
  uint32_t legacy[4] = {0};
  cnt = 4;
  bad |= task_info(self, TASK_DYLD_INFO, (task_info_t)legacy, &cnt) != KERN_SUCCESS;
  bad |= cnt != 4;

  // Full 5-word caller receives address, size, and TASK_DYLD_ALL_IMAGE_INFO_64.
  cnt = TASK_DYLD_INFO_COUNT;
  if (task_info(self, TASK_DYLD_INFO, (task_info_t)&info, &cnt) != KERN_SUCCESS ||
      cnt != TASK_DYLD_INFO_COUNT || info.all_image_info_addr == 0 ||
      info.all_image_info_size < sizeof(uint32_t) * 2 ||
      info.all_image_info_format != TASK_DYLD_ALL_IMAGE_INFO_64) {
    printf("FAILED\n");
    return 1;
  }

  uint64_t legacy_addr = 0, legacy_size = 0;
  __builtin_memcpy(&legacy_addr, legacy, 8);
  __builtin_memcpy(&legacy_size, legacy + 2, 8);
  bad |= legacy_addr != info.all_image_info_addr || legacy_size != info.all_image_info_size;

  // Oversized buffer is clamped to TASK_DYLD_INFO_COUNT (5).
  uint32_t wide[6] = {0};
  cnt = 6;
  bad |= task_info(self, TASK_DYLD_INFO, (task_info_t)wide, &cnt) != KERN_SUCCESS;
  bad |= cnt != TASK_DYLD_INFO_COUNT;

  // The reported address points at a readable dyld_all_image_infos header.
  vm_offset_t data = 0;
  mach_msg_type_number_t data_cnt = 0;
  kern_return_t kr = mach_vm_read(self, info.all_image_info_addr, sizeof(uint32_t) * 2, &data, &data_cnt);
  if (kr != KERN_SUCCESS || data_cnt < sizeof(uint32_t) * 2) {
    bad = 1;
  } else {
    const struct dyld_all_image_infos* dyld = (const struct dyld_all_image_infos*)data;
    bad |= dyld->version < 15 || dyld->infoArrayCount == 0;
    mach_vm_deallocate(self, data, data_cnt);
  }

  // Forked child inherits valid TASK_DYLD_INFO.
  pid_t child = fork();
  if (child < 0) {
    bad = 1;
  } else if (child == 0) {
    task_dyld_info_data_t cinfo = {0};
    mach_msg_type_number_t ccnt = TASK_DYLD_INFO_COUNT;
    kern_return_t ckr = task_info(mach_task_self(), TASK_DYLD_INFO, (task_info_t)&cinfo, &ccnt);
    int cbad = (ckr != KERN_SUCCESS || ccnt != TASK_DYLD_INFO_COUNT ||
                cinfo.all_image_info_addr != info.all_image_info_addr ||
                cinfo.all_image_info_size != info.all_image_info_size ||
                cinfo.all_image_info_format != TASK_DYLD_ALL_IMAGE_INFO_64);
    _exit(cbad ? 1 : 0);
  } else {
    int st = 0;
    if (waitpid(child, &st, 0) != child || !WIFEXITED(st) || WEXITSTATUS(st) != 0) bad = 1;
  }

  // START_SUSPENDED child has non-zero TASK_DYLD_INFO immediately before resume.
  if (argc > 0 && argv[0]) {
    posix_spawnattr_t attr;
    if (posix_spawnattr_init(&attr) == 0) {
      bad |= posix_spawnattr_setflags(&attr, POSIX_SPAWN_START_SUSPENDED) != 0;
      char* cargv[3] = {argv[0], (char*)"c", NULL};
      pid_t spid = 0;
      if (posix_spawn(&spid, argv[0], NULL, &attr, cargv, environ) == 0) {
        mach_port_t ctask = MACH_PORT_NULL, read_port = MACH_PORT_NULL;
        if (task_for_pid(self, spid, &ctask) == KERN_SUCCESS) {
          task_dyld_info_data_t sinfo = {0};
          mach_msg_type_number_t scnt = TASK_DYLD_INFO_COUNT;
          bad |= task_info(ctask, TASK_DYLD_INFO, (task_info_t)&sinfo, &scnt) != KERN_SUCCESS;
          bad |= scnt != TASK_DYLD_INFO_COUNT || sinfo.all_image_info_addr == 0 ||
                 sinfo.all_image_info_size == 0 ||
                 sinfo.all_image_info_format != TASK_DYLD_ALL_IMAGE_INFO_64;
          // task_read_for_pid (BSD 539) is private on iOS, as in fork.c.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
          int err = syscall(539, self, spid, &read_port);
#pragma clang diagnostic pop
          if (err != 0 || read_port == MACH_PORT_NULL) {
            bad = 1;
          } else {
            task_dyld_info_data_t rinfo = {0};
            mach_msg_type_number_t rcnt = TASK_DYLD_INFO_COUNT;
            bad |= task_info(read_port, TASK_DYLD_INFO, (task_info_t)&rinfo, &rcnt) != KERN_SUCCESS;
            bad |= rcnt != TASK_DYLD_INFO_COUNT ||
                   rinfo.all_image_info_addr != sinfo.all_image_info_addr ||
                   rinfo.all_image_info_size != sinfo.all_image_info_size ||
                   rinfo.all_image_info_format != sinfo.all_image_info_format;
          }
          bad |= task_resume(ctask) != KERN_SUCCESS;
          bad |= mach_port_deallocate(self, ctask) != KERN_SUCCESS;
        } else {
          bad = 1;
        }
        kill(spid, SIGCONT);
        int st = 0;
        if (waitpid(spid, &st, 0) != spid || !WIFEXITED(st) || WEXITSTATUS(st) != 0) bad = 1;
        if (read_port != MACH_PORT_NULL) {
          task_dyld_info_data_t stale = {0};
          mach_msg_type_number_t n = TASK_DYLD_INFO_COUNT;
          bad |= task_info(read_port, TASK_DYLD_INFO, (task_info_t)&stale, &n) == KERN_SUCCESS;
          bad |= mach_port_deallocate(self, read_port) != KERN_SUCCESS;
        }
      } else {
        bad = 1;
      }
      bad |= suspended_load_failure(&attr);
      posix_spawnattr_destroy(&attr);
    } else {
      bad = 1;
    }
  }

  printf(bad ? "FAILED\n" : "done\n");
  return bad ? 1 : 0;
}
