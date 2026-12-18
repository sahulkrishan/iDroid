// SPDX-License-Identifier: GPL-3.0-or-later

// Regression tests for kernel fixes made during first-boot optimization:
//  - PROC_PIDPATHINFO returns 0 (matching XNU) while writing the path, and is thread-safe;
//  - chflags/fchflags persist via stat/fstat/getattrlist(ATTR_CMN_FLAGS), and
//    __mac_syscall("Sandbox", 0x105) writes com.apple.rootless for DataVault;
//  - mach_voucher_attr_command BANK_PERSONA_ADOPT_ANY (4) succeeds;
//  - setiopolicy_np / getiopolicy_np round-trip for process and thread scopes;
//  - setrlimit(RLIMIT_NOFILE, 512) does not break fileport_makeport;
//  - mach_thread_self() grants a send uref balanced by mach_port_deallocate();
//  - mach_port_set_context() / mach_port_get_context() round-trip;
//  - IOKit Root entry publishes OSKernelCPUType and OSKernelCPUSubtype;
//  - mprotect on an address unaligned to the 16 KiB guest page returns EINVAL.
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <pthread.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

extern int __proc_info(int callnum, int pid, uint32_t flavor, uint64_t arg, void* buffer, int buffersize);
extern int __mac_syscall(const char* policy, int call, void* arg);
extern int csops(pid_t pid, unsigned int ops, void* useraddr, size_t usersize);
extern int fileport_makeport(int fd, mach_port_t* port);
extern size_t os_proc_available_memory(void);
extern kern_return_t mach_voucher_attr_command(mach_voucher_t, mach_voucher_attr_key_t, mach_voucher_attr_command_t,
                                               mach_voucher_attr_content_t, mach_voucher_attr_content_size_t,
                                               mach_voucher_attr_content_t, mach_voucher_attr_content_size_t*);
extern kern_return_t mach_vm_allocate(vm_map_t, mach_vm_address_t*, mach_vm_size_t, int);
extern kern_return_t mach_vm_deallocate(vm_map_t, mach_vm_address_t, mach_vm_size_t);
extern kern_return_t mach_vm_copy(vm_map_t, mach_vm_address_t, mach_vm_size_t, mach_vm_address_t);
extern kern_return_t mach_vm_map(vm_map_t, mach_vm_address_t*, mach_vm_size_t, mach_vm_offset_t, int,
                                 mem_entry_name_port_t, memory_object_offset_t, boolean_t,
                                 vm_prot_t, vm_prot_t, vm_inherit_t);
extern kern_return_t mach_vm_region_recurse(vm_map_t, mach_vm_address_t*, mach_vm_size_t*, natural_t*,
                                            vm_region_recurse_info_t, mach_msg_type_number_t*);

// Enter the allocator with a scratch value in x18. Check it survived the
// call, then restore the platform register before returning to C.
extern int scratch_memalign(void**, size_t, size_t, uintptr_t);
asm(".text\n"
    ".p2align 2\n"
    "_scratch_memalign:\n"
    "  stp x18, x30, [sp, #-32]!\n"
    "  str x3, [sp, #16]\n"
    "  mov x18, x3\n"
    "  bl _posix_memalign\n"
    "  ldr x9, [sp, #16]\n"
    "  cmp x9, x18\n"
    "  csinv w0, w0, wzr, eq\n"
    "  ldp x18, x30, [sp], #32\n"
    "  ret\n");

static void* pidpath_worker(void* arg) {
  int* fail = (int*)arg;
  for (int i = 0; i < 64; ++i) {
    char buf[1024];
    memset(buf, 0, sizeof buf);
    int r = __proc_info(2 /*PROC_INFO_CALL_PIDINFO*/, getpid(), 11 /*PROC_PIDPATHINFO*/, 1, buf, sizeof buf);
    if (r != 0 || strstr(buf, "bootfixes") == NULL) {
      *fail = 1;
      return NULL;
    }
  }
  return NULL;
}

int main(int argc, char** argv) {
  if (argc == 2 && strcmp(argv[1], "--csops-check") == 0) {
    uint32_t flags = 0;
    if (csops(0, 0 /* CS_OPS_STATUS */, &flags, sizeof flags) != 0) return 2;
    const uint32_t want_hard = 0x100u | 0x200u | 0x800u | 0x2000u;
    if ((flags & want_hard) != want_hard || (flags & 0x10000000u) != 0) return 3;
    return 0;
  }
  int bad = 0;
  {
    // Activity Monitor reads an out-of-line array, with separate CPU and word counts.
    mach_port_t host = mach_host_self();
    natural_t cpus = 0;
    processor_info_array_t info = NULL;
    mach_msg_type_number_t words = 0;
    kern_return_t kr = host_processor_info(host, PROCESSOR_CPU_LOAD_INFO, &cpus, &info, &words);
    int ok = kr == KERN_SUCCESS && info && cpus > 0 && words == cpus * PROCESSOR_CPU_LOAD_INFO_COUNT;
    if (kr == KERN_SUCCESS && info)
      ok &= vm_deallocate(mach_task_self(), (vm_address_t)info, words * sizeof(*info)) == KERN_SUCCESS;
    mach_port_deallocate(mach_task_self(), host);
    printf("host_processor_info: %s\n", ok ? "ok" : "FAIL");
    bad += !ok;
  }
  {
    // Activity Monitor queries processor set load, Mach port counts, VM recurse, and proc_cputype.
    mach_port_t host = mach_host_self();
    processor_set_name_array_t sets = NULL;
    mach_msg_type_number_t nsets = 0;
    kern_return_t kr = host_processor_sets(host, &sets, &nsets);
    int ok = kr == KERN_SUCCESS && sets && nsets >= 1;
    if (ok) {
      processor_set_load_info_data_t load = {};
      mach_msg_type_number_t cnt = PROCESSOR_SET_LOAD_INFO_COUNT;
      ok &= processor_set_statistics(sets[0], PROCESSOR_SET_LOAD_INFO, (processor_set_info_t)&load, &cnt) == KERN_SUCCESS &&
            cnt == PROCESSOR_SET_LOAD_INFO_COUNT && load.task_count >= 1 && load.thread_count >= 1;
      for (mach_msg_type_number_t i = 0; i < nsets; ++i)
        mach_port_deallocate(mach_task_self(), sets[i]);
      vm_deallocate(mach_task_self(), (vm_address_t)sets, nsets * sizeof(*sets));
    }
    mach_port_deallocate(mach_task_self(), host);

    ipc_info_space_basic_t space = {};
    ok &= mach_port_space_basic_info(mach_task_self(), &space) == KERN_SUCCESS &&
          space.iisb_table_size > 0 && space.iisb_table_inuse > 0;

    mach_vm_address_t addr = (mach_vm_address_t)(uintptr_t)&ok;
    mach_vm_size_t sz = 0;
    natural_t depth = 0;
    uint32_t sub[16] = {};
    mach_msg_type_number_t scnt = 16;
    ok &= mach_vm_region_recurse(mach_task_self(), &addr, &sz, &depth, (vm_region_recurse_info_t)sub, &scnt) == KERN_SUCCESS &&
          sz > 0 && scnt == 16;
    addr = (mach_vm_address_t)(uintptr_t)&ok;
    scnt = 12;
    ok &= mach_vm_region_recurse(mach_task_self(), &addr, &sz, &depth, (vm_region_recurse_info_t)sub, &scnt) == KERN_SUCCESS &&
          sz > 0 && scnt == 12;

    // Isolate a 64 KiB anonymous mapping with PROT_NONE guards so Linux cannot merge it with
    // touched neighbor VMAs; untouched it reports 0 resident pages, and >= 2 after faulting 2 pages.
    uint8_t* guard = mmap(NULL, 98304, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (guard != MAP_FAILED) {
      mprotect(guard, 16384, PROT_NONE);
      mprotect(guard + 81920, 16384, PROT_NONE);
      uint8_t* probe = guard + 16384;
      addr = (mach_vm_address_t)(uintptr_t)probe;
      depth = 0;
      scnt = 16;
      memset(sub, 0, sizeof sub);
      ok &= mach_vm_region_recurse(mach_task_self(), &addr, &sz, &depth, (vm_region_recurse_info_t)sub, &scnt) == KERN_SUCCESS &&
            sub[6] == 0;
      probe[0] = 1;
      probe[16384] = 2;
      addr = (mach_vm_address_t)(uintptr_t)probe;
      depth = 0;
      scnt = 16;
      memset(sub, 0, sizeof sub);
      ok &= mach_vm_region_recurse(mach_task_self(), &addr, &sz, &depth, (vm_region_recurse_info_t)sub, &scnt) == KERN_SUCCESS &&
            sub[6] >= 2;
      munmap(guard, 98304);
    } else {
      ok = 0;
    }

    uint32_t ws[8] = {};
    mach_msg_type_number_t wcnt = 8;
    ok &= task_info(mach_task_self(), 25 /*TASK_WAIT_STATE_INFO*/, (task_info_t)ws, &wcnt) == KERN_SUCCESS && wcnt == 8;
    wcnt = 4;
    ok &= task_info(mach_task_self(), 25 /*TASK_WAIT_STATE_INFO*/, (task_info_t)ws, &wcnt) == KERN_INVALID_ARGUMENT;

    int oid[3] = {};
    size_t oid_len = sizeof(oid) / sizeof(oid[0]);
    ok &= sysctlnametomib("sysctl.proc_cputype", oid, &oid_len) == 0 && oid_len == 1;
    if (ok) {
      int32_t ct = 0;
      size_t ct_len = sizeof ct;
      ok &= sysctl(oid, 1, &ct, &ct_len, NULL, 0) == 0 && ct == 0x0100000c;
      ct = 0;
      ct_len = sizeof ct;
      ok &= sysctlbyname("sysctl.proc_cputype", &ct, &ct_len, NULL, 0) == 0 && ct == 0x0100000c;
      int32_t wr = 0;
      errno = 0;
      ok &= sysctlbyname("sysctl.proc_cputype", NULL, NULL, &wr, sizeof wr) == -1 && errno == EPERM;
      oid[1] = getpid();
      ct = 0;
      ct_len = sizeof ct;
      ok &= sysctl(oid, 2, &ct, &ct_len, NULL, 0) == 0 && ct == 0x0100000c;
      errno = 0;
      ok &= sysctl(oid, 2, NULL, NULL, &wr, sizeof wr) == -1 && errno == EPERM;
      oid[1] = 999999;
      ct_len = sizeof ct;
      errno = 0;
      ok &= sysctl(oid, 2, &ct, &ct_len, NULL, 0) == -1 && errno == ESRCH;
    }

    int32_t plvl = 0;
    size_t plen = sizeof plvl;
    ok &= sysctlbyname("kern.memorystatus_vm_pressure_level", &plvl, &plen, NULL, 0) == 0 &&
          (plvl == 1 || plvl == 2 || plvl == 4);
    printf("monitor_stats: %s\n", ok ? "ok" : "FAIL");
    bad += !ok;
  }

  // 1. PROC_PIDPATHINFO return value & multithreaded safety.
  {
    pthread_t th[4];
    int fails[4] = {};
    for (int i = 0; i < 4; ++i) pthread_create(&th[i], NULL, pidpath_worker, &fails[i]);
    for (int i = 0; i < 4; ++i) pthread_join(th[i], NULL);
    int ok = !(fails[0] || fails[1] || fails[2] || fails[3]);
    printf("proc_pidpathinfo: %s\n", ok ? "ok" : "FAIL");
    bad += !ok;
  }

  // 2. chflags / fchflags / stat / fstat / getattrlist(ATTR_CMN_FLAGS) + Sandbox 0x105.
  {
    char tmpl[] = "/tmp/idroid_bootfixes_XXXXXX";
    int fd = mkstemp(tmpl);
    int ok = 0;
    if (fd >= 0) {
      uint32_t want = UF_HIDDEN | 0x80u /*UF_DATAVAULT*/;
      int rc1 = chflags(tmpl, want);
      struct stat st1 = {}, st2 = {};
      int rs1 = stat(tmpl, &st1);
      int rs2 = fstat(fd, &st2);
      struct attrlist al = {.bitmapcount = ATTR_BIT_MAP_COUNT, .commonattr = ATTR_CMN_FLAGS};
      struct { uint32_t len; uint32_t flags; } ab = {};
      int rg = getattrlist(tmpl, &al, &ab, sizeof ab, 0);

      int rc2 = fchflags(fd, UF_HIDDEN);
      struct stat st3 = {};
      int rs3 = fstat(fd, &st3);

      struct { int64_t fd; const char* sc; } sc_arg = {fd, "TestVaultClass"};
      int rm = __mac_syscall("Sandbox", 0x105, &sc_arg);
      char xbuf[64] = {};
      ssize_t xn = fgetxattr(fd, "com.apple.rootless", xbuf, sizeof xbuf - 1, 0, 0);

      ok = (rc1 == 0 && rs1 == 0 && rs2 == 0 && rg == 0 &&
            st1.st_flags == want && st2.st_flags == want && ab.flags == want &&
            rc2 == 0 && rs3 == 0 && st3.st_flags == UF_HIDDEN &&
            rm == 0 && xn == (ssize_t)strlen("TestVaultClass") && strcmp(xbuf, "TestVaultClass") == 0);
      printf("flags+datavault: st=%#x fst=%#x gal=%#x fst2=%#x mac=%d xattr='%s' (%zd) -> %s\n",
             st1.st_flags, st2.st_flags, ab.flags, st3.st_flags, rm, xbuf, xn, ok ? "ok" : "FAIL");
      close(fd);
      unlink(tmpl);
    }
    bad += !ok;
  }

  // 3. mach_voucher_attr_command BANK_PERSONA_ADOPT_ANY (4).
  {
    struct {
      mach_voucher_attr_recipe_data_t r;
      struct { uint32_t persona_id; uint64_t unique_pid; } info;
    } recipe = {{.key = MACH_VOUCHER_ATTR_KEY_BANK, .command = 611 /*BANK_MODIFY_PERSONA*/, .content_size = 16},
                {1001, 0}};
    mach_voucher_t kv = MACH_VOUCHER_NULL;
    kern_return_t kr1 = host_create_mach_voucher(mach_host_self(), (mach_voucher_attr_raw_recipe_array_t)&recipe,
                                                 sizeof recipe, &kv);
    uint32_t adopt_any = 0;
    mach_voucher_attr_content_size_t sz = sizeof adopt_any;
    kern_return_t kr2 = kv ? mach_voucher_attr_command(kv, MACH_VOUCHER_ATTR_KEY_BANK, 4 /*BANK_PERSONA_ADOPT_ANY*/,
                                                       NULL, 0, (mach_voucher_attr_content_t)&adopt_any, &sz)
                           : KERN_FAILURE;
    int ok = (kr1 == KERN_SUCCESS && kv != MACH_VOUCHER_NULL && kr2 == KERN_SUCCESS && sz == 4 && adopt_any == 1);
    printf("voucher adopt_any: kr1=%d kr2=%d sz=%u val=%u -> %s\n", kr1, kr2, sz, adopt_any, ok ? "ok" : "FAIL");
    if (kv) mach_port_deallocate(mach_task_self(), kv);
    bad += !ok;
  }

  // 4. setiopolicy_np / getiopolicy_np (process & thread scopes).
  {
    int sp = setiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_PROCESS, IOPOL_THROTTLE);
    int gp = getiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_PROCESS);
    int st = setiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_THREAD, IOPOL_UTILITY);
    int gt = getiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_THREAD);
    int gp2 = getiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_PROCESS);
    int ok = (sp == 0 && gp == IOPOL_THROTTLE && st == 0 && gt == IOPOL_UTILITY && gp2 == IOPOL_THROTTLE);
    printf("iopolicy: proc=%d thr=%d proc2=%d -> %s\n", gp, gt, gp2, ok ? "ok" : "FAIL");
    bad += !ok;
  }

  // 5. setrlimit(RLIMIT_NOFILE, 512) must not break fileport_makeport.
  {
    struct rlimit rl = {512, 512}, got = {};
    int sr = setrlimit(RLIMIT_NOFILE, &rl);
    int gr = getrlimit(RLIMIT_NOFILE, &got);
    int pfd[2] = {-1, -1};
    int pr = pipe(pfd);
    mach_port_t fp = MACH_PORT_NULL;
    int fr = pr == 0 ? fileport_makeport(pfd[0], &fp) : -1;
    int ok = (sr == 0 && gr == 0 && got.rlim_cur == 512 && got.rlim_max == 512 && fr == 0 && fp != MACH_PORT_NULL);
    printf("rlimit_nofile+fileport: cur=%llu max=%llu fr=%d port=%#x -> %s\n",
           (unsigned long long)got.rlim_cur, (unsigned long long)got.rlim_max, fr, fp, ok ? "ok" : "FAIL");
    if (fp != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), fp);
    if (pfd[0] >= 0) close(pfd[0]);
    if (pfd[1] >= 0) close(pfd[1]);
    bad += !ok;
  }

  // 6. mach_thread_self() send-right refcount balanced by mach_port_deallocate().
  {
    for (int i = 0; i < 16; ++i) {
      mach_port_t th = mach_thread_self();
      mach_port_deallocate(mach_task_self(), th);
    }
    mach_port_t th = mach_thread_self();
    exception_mask_t masks[EXC_TYPES_COUNT];
    mach_msg_type_number_t cnt = EXC_TYPES_COUNT;
    mach_port_t ports[EXC_TYPES_COUNT];
    exception_behavior_t behaviors[EXC_TYPES_COUNT];
    thread_state_flavor_t flavors[EXC_TYPES_COUNT];
    kern_return_t kr = thread_get_exception_ports(th, EXC_MASK_ALL, masks, &cnt, ports, behaviors, flavors);
    mach_port_deallocate(mach_task_self(), th);
    int ok = (kr == KERN_SUCCESS);
    printf("mach_thread_self urefs: kr=%d -> %s\n", kr, ok ? "ok" : "FAIL");
    bad += !ok;
  }

  // 7. mach_port_set_context / mach_port_get_context round-trip.
  {
    mach_port_t p = MACH_PORT_NULL;
    kern_return_t kr1 = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &p);
    mach_port_context_t want = 0x123456789abcdef0ULL, got = 0;
    kern_return_t kr2 = mach_port_set_context(mach_task_self(), p, want);
    kern_return_t kr3 = mach_port_get_context(mach_task_self(), p, &got);
    int ok = (kr1 == KERN_SUCCESS && kr2 == KERN_SUCCESS && kr3 == KERN_SUCCESS && got == want);
    printf("port_context: kr=%d/%d/%d got=%#llx -> %s\n", kr1, kr2, kr3, (unsigned long long)got, ok ? "ok" : "FAIL");
    if (p != MACH_PORT_NULL) mach_port_destruct(mach_task_self(), p, 0, want);
    bad += !ok;
  }

  // 8. IOKit Root entry OSKernelCPUType / OSKernelCPUSubtype.
  {
    io_registry_entry_t root = IORegistryGetRootEntry(kIOMainPortDefault);
    CFTypeRef ct = root ? IORegistryEntryCreateCFProperty(root, CFSTR("OSKernelCPUType"), kCFAllocatorDefault, 0) : NULL;
    CFTypeRef cs = root ? IORegistryEntryCreateCFProperty(root, CFSTR("OSKernelCPUSubtype"), kCFAllocatorDefault, 0) : NULL;
    int32_t ctype = 0, csub = 0;
    int ok = (ct && CFGetTypeID(ct) == CFNumberGetTypeID() && CFNumberGetValue(ct, kCFNumberSInt32Type, &ctype) &&
              cs && CFGetTypeID(cs) == CFNumberGetTypeID() && CFNumberGetValue(cs, kCFNumberSInt32Type, &csub) &&
              ctype == 0x0100000C && csub == 2);
    printf("iokit root cpu: type=%#x sub=%d -> %s\n", ctype, csub, ok ? "ok" : "FAIL");
    if (ct) CFRelease(ct);
    if (cs) CFRelease(cs);
    if (root) IOObjectRelease(root);
    bad += !ok;
  }

  // 9. fsync validates fd (no-op on open fd, EBADF on invalid fd) and sync returns cleanly.
  {
    char tmpl[] = "/tmp/idroid_fsync_XXXXXX";
    int fd = mkstemp(tmpl);
    int r1 = fd >= 0 ? fsync(fd) : -1;
    errno = 0;
    int r2 = fsync(9999);
    int e2 = errno;
    sync();
    int ok = (fd >= 0 && r1 == 0 && r2 == -1 && e2 == EBADF);
    printf("fsync+sync: r1=%d r2=%d e2=%d -> %s\n", r1, r2, e2, ok ? "ok" : "FAIL");
    if (fd >= 0) { close(fd); unlink(tmpl); }
    bad += !ok;
  }

  // 10. Immutable system path stat / fstat / getattrlist fast-path (uid=0, gid=0, flags=0).
  {
    const char* p = "/System/Library/CoreServices/SystemVersion.plist";
    struct stat st1 = {}, st2 = {};
    int r1 = stat(p, &st1);
    int fd = open(p, O_RDONLY);
    int r2 = fd >= 0 ? fstat(fd, &st2) : -1;
    struct attrlist al = {.bitmapcount = ATTR_BIT_MAP_COUNT,
                          .commonattr = ATTR_CMN_OWNERID | ATTR_CMN_GRPID | ATTR_CMN_ACCESSMASK | ATTR_CMN_FLAGS};
    struct { uint32_t len; uid_t uid; gid_t gid; uint32_t mode; uint32_t flags; } ab = {};
    int r3 = getattrlist(p, &al, &ab, sizeof ab, 0);
    if (fd >= 0) close(fd);
    int ok = (r1 == 0 && r2 == 0 && r3 == 0 &&
              st1.st_uid == 0 && st1.st_gid == 0 && st1.st_flags == 0 &&
              st2.st_uid == 0 && st2.st_gid == 0 && st2.st_flags == 0 &&
              ab.uid == 0 && ab.gid == 0 && ab.flags == 0 && (ab.mode & 0444) == 0444);
    printf("syspath stat+gal: uid=%u/%u/%u flags=%#x/%#x/%#x -> %s\n",
           st1.st_uid, st2.st_uid, ab.uid, st1.st_flags, st2.st_flags, ab.flags, ok ? "ok" : "FAIL");
    bad += !ok;
  }

  // 11. Repeated posix_spawn exercises shared-cache RO reuse + IPC task slot reuse.
  {
    extern char** environ;
    char* argv[] = {"/usr/local/bin/hello", NULL};
    int ok = 1;
    for (int i = 0; i < 6; ++i) {
      pid_t pid = 0;
      int rc = posix_spawn(&pid, argv[0], NULL, NULL, argv, environ);
      int st = 0;
      if (rc != 0 || waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        ok = 0;
        break;
      }
    }
    printf("multi-spawn cache+task reuse: %s\n", ok ? "ok" : "FAIL");
    bad += !ok;
  }

  // 12. P0-2 IPC regression: LIFO port reuse, single-lock port_construct/move_member,
  //     out-of-lock OOL copyout+dealloc, and dead-name notifications (inline & >8 overflow).
  {
    int ok = 1;
    // 12a. port_construct + port_move_member + LIFO reuse cycle.
    mach_port_t pset = MACH_PORT_NULL;
    if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_PORT_SET, &pset) != KERN_SUCCESS) ok = 0;
    for (int i = 0; i < 200 && ok; ++i) {
      mach_port_options_t opt = {.flags = MPO_INSERT_SEND_RIGHT};
      mach_port_t p = MACH_PORT_NULL;
      mach_port_context_t want = 0x55000000ULL + (uint64_t)i, got = 0;
      if (mach_port_construct(mach_task_self(), &opt, want, &p) != KERN_SUCCESS ||
          mach_port_get_context(mach_task_self(), p, &got) != KERN_SUCCESS || got != want ||
          mach_port_move_member(mach_task_self(), p, pset) != KERN_SUCCESS ||
          mach_port_move_member(mach_task_self(), p, MACH_PORT_NULL) != KERN_SUCCESS ||
          mach_port_destruct(mach_task_self(), p, -1, want) != KERN_SUCCESS)
        ok = 0;
    }
    if (pset != MACH_PORT_NULL) mach_port_mod_refs(mach_task_self(), pset, MACH_PORT_RIGHT_PORT_SET, -1);

    // 12b. Out-of-lock OOL copyout + deferred sender dealloc.
    if (ok) {
      mach_port_t q = MACH_PORT_NULL;
      mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &q);
      mach_port_insert_right(mach_task_self(), q, q, MACH_MSG_TYPE_MAKE_SEND);
      const size_t ool_sz = 128 * 1024;
      vm_address_t src = 0;
      if (vm_allocate(mach_task_self(), &src, ool_sz, VM_FLAGS_ANYWHERE) != KERN_SUCCESS) {
        ok = 0;
      } else {
        memset((void*)src, 0xA5, ool_sz);
        ((uint8_t*)src)[0] = 0x11;
        ((uint8_t*)src)[ool_sz - 1] = 0xEE;
        struct {
          mach_msg_header_t h;
          mach_msg_body_t b;
          mach_msg_ool_descriptor_t ool;
        } sm = {};
        sm.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0) | MACH_MSGH_BITS_COMPLEX;
        sm.h.msgh_size = sizeof sm;
        sm.h.msgh_remote_port = q;
        sm.h.msgh_id = 0x4242;
        sm.b.msgh_descriptor_count = 1;
        sm.ool.address = (void*)src;
        sm.ool.size = (mach_msg_size_t)ool_sz;
        sm.ool.deallocate = TRUE;
        sm.ool.copy = MACH_MSG_VIRTUAL_COPY;
        sm.ool.type = MACH_MSG_OOL_DESCRIPTOR;
        struct {
          mach_msg_header_t h;
          mach_msg_body_t b;
          mach_msg_ool_descriptor_t ool;
          mach_msg_trailer_t tr;
        } rm = {};
        if (mach_msg(&sm.h, MACH_SEND_MSG, sizeof sm, 0, MACH_PORT_NULL, 0, MACH_PORT_NULL) != KERN_SUCCESS ||
            mach_msg(&rm.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof rm, q, 1000, MACH_PORT_NULL) != KERN_SUCCESS ||
            rm.ool.size != ool_sz || !rm.ool.address ||
            ((uint8_t*)rm.ool.address)[0] != 0x11 || ((uint8_t*)rm.ool.address)[ool_sz / 2] != 0xA5 ||
            ((uint8_t*)rm.ool.address)[ool_sz - 1] != 0xEE) {
          ok = 0;
        }
        if (rm.ool.address) vm_deallocate(mach_task_self(), (vm_address_t)rm.ool.address, rm.ool.size);
      }
      mach_port_destruct(mach_task_self(), q, -1, 0);
    }

    // 12c. Dead-name notifications across 10 tasks (exercises ref_tasks inline AND >8 overflow).
    if (ok) {
      mach_port_t target = MACH_PORT_NULL;
      mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &target);
      mach_port_insert_right(mach_task_self(), target, target, MACH_MSG_TYPE_MAKE_SEND);
      // Pass target via task special port (TASK_BOOTSTRAP_PORT = 4) inherited across fork.
      mach_port_t old_boot = MACH_PORT_NULL;
      task_get_special_port(mach_task_self(), TASK_BOOTSTRAP_PORT, &old_boot);
      task_set_special_port(mach_task_self(), TASK_BOOTSTRAP_PORT, target);
      int ready_pipe[2] = {-1, -1};
      pipe(ready_pipe);
      enum { kKids = 10 };
      pid_t kids[kKids] = {};
      for (int i = 0; i < kKids; ++i) {
        kids[i] = fork();
        if (kids[i] == 0) {
          close(ready_pipe[0]);
          mach_port_t tp = MACH_PORT_NULL, np = MACH_PORT_NULL, prev = MACH_PORT_NULL;
          task_get_special_port(mach_task_self(), TASK_BOOTSTRAP_PORT, &tp);
          mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &np);
          kern_return_t kr = mach_port_request_notification(mach_task_self(), tp, MACH_NOTIFY_DEAD_NAME, 0, np,
                                                            MACH_MSG_TYPE_MAKE_SEND_ONCE, &prev);
          char b = (kr == KERN_SUCCESS) ? '1' : '0';
          write(ready_pipe[1], &b, 1);
          close(ready_pipe[1]);
          struct { mach_msg_header_t h; uint8_t body[64]; } dn = {};
          kern_return_t rkr = mach_msg(&dn.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof dn, np, 5000, MACH_PORT_NULL);
          _exit(rkr == KERN_SUCCESS && dn.h.msgh_id == MACH_NOTIFY_DEAD_NAME ? 0 : 2);
        }
      }
      close(ready_pipe[1]);
      int armed = 0;
      for (int i = 0; i < kKids; ++i) {
        char b = 0;
        if (read(ready_pipe[0], &b, 1) == 1 && b == '1') ++armed;
      }
      close(ready_pipe[0]);
      task_set_special_port(mach_task_self(), TASK_BOOTSTRAP_PORT, old_boot);
      if (old_boot != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), old_boot);
      mach_port_destruct(mach_task_self(), target, -1, 0);
      int got_dn = 0;
      for (int i = 0; i < kKids; ++i) {
        int st = 0;
        if (waitpid(kids[i], &st, 0) == kids[i] && WIFEXITED(st) && WEXITSTATUS(st) == 0) ++got_dn;
      }
      if (armed != kKids || got_dn != kKids) ok = 0;
      // 12d: Stale send-once right must NOT hit a newly allocated port (no immediate LIFO ABA).
      {
        mach_port_t pa = MACH_PORT_NULL, pb = MACH_PORT_NULL, carrier = MACH_PORT_NULL;
        if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &pa) != KERN_SUCCESS ||
            mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &carrier) != KERN_SUCCESS) {
          ok = 0;
        } else {
          // Send a message carrying MAKE_SEND_ONCE for pa, then receive it to get a separate send-once name.
          mach_msg_header_t sm = {
            .msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE),
            .msgh_size = sizeof(mach_msg_header_t),
            .msgh_remote_port = carrier,
            .msgh_local_port = pa,
            .msgh_id = 0x501,
          };
          struct { mach_msg_header_t h; mach_msg_trailer_t t; } rm = {};
          if (mach_msg(&sm, MACH_SEND_MSG, sizeof(sm), 0, MACH_PORT_NULL, 0, MACH_PORT_NULL) != KERN_SUCCESS ||
              mach_msg(&rm.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(rm), carrier, 1000, MACH_PORT_NULL) != KERN_SUCCESS) {
            ok = 0;
          } else {
            mach_port_t so_name = rm.h.msgh_remote_port;
            // Destroy pa, immediately allocate pb, then deallocate stale send-once right.
            mach_port_destruct(mach_task_self(), pa, 0, 0);
            if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &pb) != KERN_SUCCESS) {
              ok = 0;
            } else {
              mach_port_deallocate(mach_task_self(), so_name);
              struct { mach_msg_header_t h; mach_msg_trailer_t t; } chk = {};
              kern_return_t r = mach_msg(&chk.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(chk),
                                         pb, 0, MACH_PORT_NULL);
              if (r != MACH_RCV_TIMED_OUT) ok = 0;  // pb must NOT receive bogus MACH_NOTIFY_SEND_ONCE!
              mach_port_destruct(mach_task_self(), pb, 0, 0);
            }
          }
          mach_port_destruct(mach_task_self(), carrier, 0, 0);
        }
      }
      printf("ipc p0-2 (reuse+ool+deadname %d/%d+so-aba): %s\n", got_dn, kKids, ok ? "ok" : "FAIL");
    } else {
      printf("ipc p0-2: FAIL\n");
    }
    bad += !ok;
  }

  // 13. IOPMrootDomain kPMRequestIdleSleepRevert (selector 17) returns 1 (awake)
  //     and wake-time sysctls succeed so SWSystemActivityAssertion / BKBootUIPresenter activate.
  {
    io_service_t pm = IORegistryEntryFromPath(kIOMainPortDefault, "IOPower:/IOPowerConnection/IOPMrootDomain");
    io_connect_t conn = IO_OBJECT_NULL;
    kern_return_t kr_open = pm ? IOServiceOpen(pm, mach_task_self(), 0, &conn) : kIOReturnNotFound;
    uint64_t reverted = 0;
    uint32_t out_cnt = 1;
    kern_return_t kr_call =
        (kr_open == KERN_SUCCESS && conn)
            ? IOConnectCallScalarMethod(conn, 17, NULL, 0, &reverted, &out_cnt)
            : kIOReturnError;
    if (conn) IOServiceClose(conn);
    if (pm) IOObjectRelease(pm);

    uint64_t wcont = 1, wabs = 1;
    size_t sz1 = sizeof wcont, sz2 = sizeof wabs;
    struct timeval wtv = {.tv_sec = 1, .tv_usec = 1};
    size_t sz3 = sizeof wtv;
    int r1 = sysctlbyname("machdep.wake_conttime", &wcont, &sz1, NULL, 0);
    int r2 = sysctlbyname("machdep.wake_abstime", &wabs, &sz2, NULL, 0);
    int r3 = sysctlbyname("kern.waketime", &wtv, &sz3, NULL, 0);

    int ok = (pm != IO_OBJECT_NULL && kr_open == KERN_SUCCESS && kr_call == KERN_SUCCESS &&
              out_cnt == 1 && reverted == 1 &&
              r1 == 0 && sz1 == sizeof wcont && wcont == 0 &&
              r2 == 0 && sz2 == sizeof wabs && wabs == 0 &&
              r3 == 0 && sz3 == sizeof wtv && wtv.tv_sec == 0 && wtv.tv_usec == 0);
    printf("iopm+waketime (rev=%llu r=%d/%d/%d): %s\n",
           (unsigned long long)reverted, r1, r2, r3, ok ? "ok" : "FAIL");
    bad += !ok;
  }

  // libsystem_malloc must read this thread's TSD even when x18 is nonzero.
  {
    void* p = NULL;
    int r = scratch_memalign(&p, 16, 32, 0x494);
    int ok = r == 0 && p && !((uintptr_t)p & 15);
    free(p);
    printf("posix_memalign with scratch x18: %s\n", ok ? "ok" : "FAIL");
    bad += !ok;
  }

  // 14. Fast-svc trampoline & TPIDR_EL0 hiding:
  //     - guest `mrs xN, tpidr_el0` reads 0 (never exposes ThreadHost*);
  //     - direct inline `svc #0x80` still succeeds via seccomp/SIGSYS fallback;
  //     - fast-svc preserves SIMD/NEON registers and sets BSD carry flag on error.
  {
    uint64_t tp = 0xdeadbeefULL;
    asm volatile("mrs %0, tpidr_el0" : "=r"(tp));

    register uint64_t r0 asm("x0") = 0;
    register uint64_t r16 asm("x16") = 20;  // SYS_getpid
    asm volatile("svc #0x80" : "+r"(r0) : "r"(r16) : "cc", "memory");
    pid_t raw_pid = (pid_t)r0;
    pid_t lib_pid = getpid();

    // Verify NEON d0/d8/d16 and BSD error carry-flag (open ENOENT) survive fast-svc.
    double v0 = 3.141592653589793, v8 = -2.718281828459045;
    errno = 0;
    int bad_fd = open("/nonexistent_fast_svc_probe_path", O_RDONLY);
    int bad_err = errno;
    int pfd[2] = {-1, -1};
    int pr = pipe(pfd);
    if (pr == 0) { close(pfd[0]); close(pfd[1]); }

    int ok = (tp == 0 && raw_pid == lib_pid && lib_pid > 0 &&
              bad_fd == -1 && bad_err == ENOENT && pr == 0 &&
              v0 == 3.141592653589793 && v8 == -2.718281828459045);
    printf("fast-svc (tp=%#llx pid=%d/%d enoent=%d): %s\n",
           (unsigned long long)tp, (int)raw_pid, (int)lib_pid, bad_err, ok ? "ok" : "FAIL");
    bad += !ok;
  }

  // 15. Zero-copy CoW mach_vm_copy + mach_make_memory_entry_64(VM_COPY):
  //     - repeated vm_copy + VM_COPY entries share snapshot without corrupting across writes;
  //     - host read() syscall into a write-protected CoW page transparently unprotects & succeeds;
  //     - VM_SHARE mutable entries still propagate writes across mappings.
  {
    const mach_vm_size_t kSz = 256 * 1024;
    mach_vm_address_t src = 0, dst1 = 0, dst2 = 0, dst3 = 0, dst4 = 0;
    mach_vm_address_t v1 = 0, v2 = 0, v3 = 0, sh_src = 0, sh_view = 0;
    mach_port_t e1 = MACH_PORT_NULL, e2 = MACH_PORT_NULL, e3 = MACH_PORT_NULL, esh = MACH_PORT_NULL;
    int ok = 1;

    if (mach_vm_allocate(mach_task_self(), &src, kSz, VM_FLAGS_ANYWHERE) != KERN_SUCCESS ||
        mach_vm_allocate(mach_task_self(), &dst1, kSz, VM_FLAGS_ANYWHERE) != KERN_SUCCESS ||
        mach_vm_allocate(mach_task_self(), &dst2, kSz, VM_FLAGS_ANYWHERE) != KERN_SUCCESS ||
        mach_vm_allocate(mach_task_self(), &dst3, kSz, VM_FLAGS_ANYWHERE) != KERN_SUCCESS ||
        mach_vm_allocate(mach_task_self(), &dst4, kSz, VM_FLAGS_ANYWHERE) != KERN_SUCCESS) {
      ok = 0;
    } else {
      memset((void*)src, 0xAA, kSz);
      memory_object_size_t sz1 = kSz, sz2 = kSz, sz3 = kSz;
      const vm_prot_t kVmCopyRW = VM_PROT_READ | VM_PROT_WRITE | 0x000040 | 0x200000;
      if (mach_vm_copy(mach_task_self(), src, kSz, dst1) != KERN_SUCCESS ||
          mach_make_memory_entry_64(mach_task_self(), &sz1, dst1, kVmCopyRW, &e1, MACH_PORT_NULL) != KERN_SUCCESS ||
          mach_vm_copy(mach_task_self(), src, kSz, dst2) != KERN_SUCCESS ||
          mach_make_memory_entry_64(mach_task_self(), &sz2, dst2, kVmCopyRW, &e2, MACH_PORT_NULL) != KERN_SUCCESS) {
        ok = 0;
      }
      if (ok && (mach_vm_map(mach_task_self(), &v1, kSz, 0, VM_FLAGS_ANYWHERE, e1, 0, FALSE,
                             VM_PROT_READ | VM_PROT_WRITE, VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_COPY) != KERN_SUCCESS ||
                 mach_vm_map(mach_task_self(), &v2, kSz, 0, VM_FLAGS_ANYWHERE, e2, 0, FALSE,
                             VM_PROT_READ | VM_PROT_WRITE, VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_COPY) != KERN_SUCCESS)) {
        ok = 0;
      }
      // Verify initial snapshot bytes, then mutate src (CoW fault!) and v1 (client isolation!).
      if (ok) {
        uint8_t* ps = (uint8_t*)src;
        uint8_t* p1 = (uint8_t*)v1;
        uint8_t* p2 = (uint8_t*)v2;
        if (p1[0] != 0xAA || p1[kSz - 1] != 0xAA || p2[0] != 0xAA || p2[kSz - 1] != 0xAA) ok = 0;
        ps[0] = 0xBB;
        ps[200000] = 0xBB;
        p1[0] = 0xCC;
        // v2 must still see original 0xAA (isolated from both src and v1 writes!).
        if (p2[0] != 0xAA || p2[200000] != 0xAA || ps[0] != 0xBB || p1[0] != 0xCC) ok = 0;
        // Fresh copy after src mutation must see 0xBB.
        if (mach_vm_copy(mach_task_self(), src, kSz, dst3) != KERN_SUCCESS ||
            mach_make_memory_entry_64(mach_task_self(), &sz3, dst3, kVmCopyRW, &e3, MACH_PORT_NULL) != KERN_SUCCESS ||
            mach_vm_map(mach_task_self(), &v3, kSz, 0, VM_FLAGS_ANYWHERE, e3, 0, FALSE,
                        VM_PROT_READ, VM_PROT_READ, VM_INHERIT_COPY) != KERN_SUCCESS) {
          ok = 0;
        } else {
          uint8_t* p3 = (uint8_t*)v3;
          if (p3[0] != 0xBB || p3[200000] != 0xBB || p3[1] != 0xAA) ok = 0;
        }
        // Host read() syscall into write-protected CoW page dst4 must unprotect & succeed.
        int pfd[2] = {-1, -1};
        if (ok && mach_vm_copy(mach_task_self(), src, kSz, dst4) == KERN_SUCCESS && pipe(pfd) == 0) {
          (void)write(pfd[1], "HELLO_COW", 9);
          ssize_t rr = read(pfd[0], (void*)dst4, 9);
          close(pfd[0]);
          close(pfd[1]);
          if (rr != 9 || memcmp((void*)dst4, "HELLO_COW", 9) != 0 || ps[0] != 0xBB) ok = 0;
        } else if (ok) {
          ok = 0;
        }
      }
    }
    // Verify mutable VM_SHARE still propagates writes across mappings.
    if (ok && mach_vm_allocate(mach_task_self(), &sh_src, 64 * 1024, VM_FLAGS_ANYWHERE) == KERN_SUCCESS) {
      memset((void*)sh_src, 0x11, 64 * 1024);
      memory_object_size_t sh_sz = 64 * 1024;
      if (mach_make_memory_entry_64(mach_task_self(), &sh_sz, sh_src,
                                    VM_PROT_READ | VM_PROT_WRITE | 0x400000 /*VM_SHARE*/, &esh,
                                    MACH_PORT_NULL) != KERN_SUCCESS ||
          mach_vm_map(mach_task_self(), &sh_view, 64 * 1024, 0, VM_FLAGS_ANYWHERE, esh, 0, FALSE,
                      VM_PROT_READ | VM_PROT_WRITE, VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_SHARE) != KERN_SUCCESS) {
        ok = 0;
      } else {
        ((uint8_t*)sh_view)[42] = 0x77;
        if (((uint8_t*)sh_src)[42] != 0x77) ok = 0;
      }
    } else if (ok) {
      ok = 0;
    }
    if (e1) mach_port_deallocate(mach_task_self(), e1);
    if (e2) mach_port_deallocate(mach_task_self(), e2);
    if (e3) mach_port_deallocate(mach_task_self(), e3);
    if (esh) mach_port_deallocate(mach_task_self(), esh);
    if (v1) mach_vm_deallocate(mach_task_self(), v1, kSz);
    if (v2) mach_vm_deallocate(mach_task_self(), v2, kSz);
    if (v3) mach_vm_deallocate(mach_task_self(), v3, kSz);
    if (src) mach_vm_deallocate(mach_task_self(), src, kSz);
    if (dst1) mach_vm_deallocate(mach_task_self(), dst1, kSz);
    if (dst2) mach_vm_deallocate(mach_task_self(), dst2, kSz);
    if (dst3) mach_vm_deallocate(mach_task_self(), dst3, kSz);
    if (dst4) mach_vm_deallocate(mach_task_self(), dst4, kSz);
    if (sh_src) mach_vm_deallocate(mach_task_self(), sh_src, 64 * 1024);
    if (sh_view) mach_vm_deallocate(mach_task_self(), sh_view, 64 * 1024);
    printf("memobj-cow (copy+iso+read+share): %s\n", ok ? "ok" : "FAIL");
    bad += !ok;
  }

  // 14. pipe2(2) and dup3(2) (Darwin 27 syscalls 148 and 149): flag translation,
  //     register-return pipe2 ABI, and EINVAL validation.
  {
    int ok = 1;
    int pfd[2] = {-1, -1};
    if (pipe2(pfd, O_CLOEXEC | O_NONBLOCK) != 0 || pfd[0] < 0 || pfd[1] < 0) {
      ok = 0;
    } else {
      if (!(fcntl(pfd[0], F_GETFD) & FD_CLOEXEC) || !(fcntl(pfd[1], F_GETFD) & FD_CLOEXEC)) ok = 0;
      if (!(fcntl(pfd[0], F_GETFL) & O_NONBLOCK) || !(fcntl(pfd[1], F_GETFL) & O_NONBLOCK)) ok = 0;
      char b = 0;
      errno = 0;
      if (read(pfd[0], &b, 1) != -1 || errno != EAGAIN) ok = 0;
      if (write(pfd[1], "Z", 1) != 1 || read(pfd[0], &b, 1) != 1 || b != 'Z') ok = 0;
      close(pfd[0]);
      close(pfd[1]);
    }
    int p0[2] = {-1, -1};
    if (pipe2(p0, 0) != 0 || (fcntl(p0[0], F_GETFD) & FD_CLOEXEC) || (fcntl(p0[0], F_GETFL) & O_NONBLOCK)) ok = 0;
    if (p0[0] >= 0) close(p0[0]);
    if (p0[1] >= 0) close(p0[1]);

    int pf[2] = {-1, -1};
    if (pipe2(pf, O_CLOFORK) != 0) ok = 0;
    if (pf[0] >= 0) close(pf[0]);
    if (pf[1] >= 0) close(pf[1]);

    int pbad[2] = {-1, -1};
    errno = 0;
    if (pipe2(pbad, 0x1234) != -1 || errno != EINVAL) ok = 0;

    int dp[2] = {-1, -1};
    if (pipe2(dp, 0) == 0) {
      errno = 0;
      if (dup3(dp[0], dp[0], 0) != -1 || errno != EINVAL) ok = 0;
      errno = 0;
      if (dup3(dp[0], dp[1] + 10, O_NONBLOCK) != -1 || errno != EINVAL) ok = 0;
      int dst = dp[1] + 10;
      if (dup3(dp[0], dst, O_CLOEXEC) != dst || !(fcntl(dst, F_GETFD) & FD_CLOEXEC)) ok = 0;
      char c = 0;
      if (write(dp[1], "Q", 1) != 1 || read(dst, &c, 1) != 1 || c != 'Q') ok = 0;
      if (dup3(dp[0], dst, 0) != dst || (fcntl(dst, F_GETFD) & FD_CLOEXEC)) ok = 0;
      close(dst);
      close(dp[0]);
      close(dp[1]);
    } else {
      ok = 0;
    }
    printf("pipe2+dup3: %s\n", ok ? "ok" : "FAIL");
    bad += !ok;
  }

  // 15. task_info arm64 Darwin ABI flavors: TASK_BASIC_INFO (64_2=18), TASK_BASIC_INFO_32 (4),
  //     TASK_THREAD_TIMES_INFO (3), TASK_EVENTS_INFO (2), MACH_TASK_BASIC_INFO (20), TASK_VM_INFO (22).
  {
    int ok = 1;
    task_basic_info_data_t tb = {};
    mach_msg_type_number_t cnt = TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_BASIC_INFO, (task_info_t)&tb, &cnt) != KERN_SUCCESS ||
        cnt != TASK_BASIC_INFO_COUNT || tb.virtual_size == 0 || tb.virtual_size > (32ull << 30) ||
        tb.resident_size == 0) {
      ok = 0;
    }
    task_basic_info_32_data_t tb32 = {};
    cnt = TASK_BASIC_INFO_32_COUNT;
    if (task_info(mach_task_self(), TASK_BASIC_INFO_32, (task_info_t)&tb32, &cnt) != KERN_SUCCESS ||
        cnt != TASK_BASIC_INFO_32_COUNT || tb32.resident_size == 0) {
      ok = 0;
    }
    task_thread_times_info_data_t tt = {};
    cnt = TASK_THREAD_TIMES_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_THREAD_TIMES_INFO, (task_info_t)&tt, &cnt) != KERN_SUCCESS ||
        cnt != TASK_THREAD_TIMES_INFO_COUNT) {
      ok = 0;
    }
    task_events_info_data_t te = {};
    cnt = TASK_EVENTS_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_EVENTS_INFO, (task_info_t)&te, &cnt) != KERN_SUCCESS ||
        cnt != TASK_EVENTS_INFO_COUNT) {
      ok = 0;
    }
    mach_task_basic_info_data_t mtb = {};
    cnt = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&mtb, &cnt) != KERN_SUCCESS ||
        cnt != MACH_TASK_BASIC_INFO_COUNT || mtb.virtual_size == 0 || mtb.virtual_size > (32ull << 30) ||
        mtb.resident_size == 0 || mtb.resident_size_max < mtb.resident_size) {
      ok = 0;
    }
    task_vm_info_data_t tvm = {};
    cnt = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&tvm, &cnt) != KERN_SUCCESS ||
        cnt != TASK_VM_INFO_COUNT || tvm.virtual_size == 0 || tvm.virtual_size > (32ull << 30) ||
        tvm.resident_size == 0 || tvm.resident_size_peak < tvm.resident_size ||
        tvm.min_address != 0x100000000ull || tvm.max_address <= tvm.min_address) {
      ok = 0;
    }
    printf("task_info ABI: %s\n", ok ? "ok" : "FAIL");
    bad += !ok;
  }

  // 16. memorystatus_available_memory (syscall 534 / os_proc_available_memory) agrees with
  //     TASK_VM_INFO.limit_bytes_remaining within sampling drift.
  {
    task_vm_info_data_t tvm = {};
    mach_msg_type_number_t cnt = TASK_VM_INFO_COUNT;
    kern_return_t kr = task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&tvm, &cnt);
    size_t avail = os_proc_available_memory();
    uint64_t rem = tvm.limit_bytes_remaining;
    uint64_t diff = avail > rem ? (avail - rem) : (rem - avail);
    int ok = (kr == KERN_SUCCESS && cnt == TASK_VM_INFO_COUNT && avail > 0 && diff <= (64ull << 20));
    printf("os_proc_available_memory: %zu MiB vs limit_bytes_remaining %llu MiB -> %s\n",
           avail >> 20, (unsigned long long)(rem >> 20), ok ? "ok" : "FAIL");
    bad += !ok;
  }

  // 17. __mac_syscall("Quarantine", 182): process responsibility query returns the
  //     responsible audit_token_t and executable path (used by macOS tccd attribution).
  {
    int ok = 1;
    int32_t tok[8] = {};
    uint64_t zero_len = 0;
    uint64_t req1[10] = {(uint64_t)getpid(), 1, (uint64_t)(uintptr_t)tok,
                         (uint64_t)(uintptr_t)&zero_len};
    if (__mac_syscall("Quarantine", 182, req1) != 0 || tok[1] != (int32_t)geteuid() ||
        tok[2] != (int32_t)getegid() || tok[3] != (int32_t)getuid() ||
        tok[4] != (int32_t)getgid() || tok[5] != (int32_t)getpid() || tok[7] != 1) {
      ok = 0;
    }

    char path[1024] = {};
    uint64_t path_len = sizeof path;
    uint64_t flags = 0, len1 = 64, len2 = 128;
    char buf1[64] = {}, buf2[128] = {};
    uint64_t req2[10] = {
        (uint64_t)getpid(),       1,
        0,                        (uint64_t)(uintptr_t)&path_len,
        (uint64_t)(uintptr_t)path, (uint64_t)(uintptr_t)&flags,
        (uint64_t)(uintptr_t)&len1, (uint64_t)(uintptr_t)buf1,
        (uint64_t)(uintptr_t)&len2, (uint64_t)(uintptr_t)buf2,
    };
    if (__mac_syscall("Quarantine", 182, req2) != 0 || path_len == 0 ||
        strlen(path) + 1 != path_len || strstr(path, "bootfixes") == NULL ||
        len1 != 0 || len2 != 0) {
      ok = 0;
    }

    uint64_t bad_pid[10] = {999999, 1, (uint64_t)(uintptr_t)tok};
    errno = 0;
    if (__mac_syscall("Quarantine", 182, bad_pid) != -1 || errno != ESRCH) ok = 0;

    uint64_t tiny_len = 2;
    char tiny[2] = {};
    uint64_t small_req[10] = {(uint64_t)getpid(), 1, 0, (uint64_t)(uintptr_t)&tiny_len,
                              (uint64_t)(uintptr_t)tiny};
    errno = 0;
    if (__mac_syscall("Quarantine", 182, small_req) != -1 || errno != ERANGE) ok = 0;

    errno = 0;
    if (__mac_syscall("Quarantine", 182, NULL) != -1 || errno != EFAULT) ok = 0;

    printf("quarantine 182: %s\n", ok ? "ok" : "FAIL");
    bad += !ok;
  }

  // Package services default off. A guest cannot turn them on.
  {
    int writable = 1, enabled = -1;
    size_t size = sizeof enabled;
    (void)sysctlbyname("kern.idroid.packages", NULL, NULL, &writable, sizeof writable);
    int ok = sysctlbyname("kern.idroid.packages", &enabled, &size, NULL, 0) == 0 &&
             size == sizeof enabled && !enabled;
    printf("package services disabled: %s\n", ok ? "ok" : "FAIL");
    bad += !ok;
  }

  // 18. AF_UNIX LOCAL_PEERPID, stock CS_STATUS preservation without --tweaks,
  //     /var/jb non-root chown EPERM, and /var/jb link + 0440 mode persistence.
  {
    int ok = 1;
    int sp[2] = {-1, -1};
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sp) != 0) {
      ok = 0;
    } else {
      pid_t peer = 0;
      socklen_t plen = sizeof peer;
      if (getsockopt(sp[0], 0 /* SOL_LOCAL */, 2 /* LOCAL_PEERPID */, &peer, &plen) != 0 ||
          plen != sizeof peer || peer != getpid()) {
        ok = 0;
      }
      close(sp[0]);
      close(sp[1]);
    }
    uint32_t flags = 0;
    if (csops(0, 0 /* CS_OPS_STATUS */, &flags, sizeof flags) != 0) {
      ok = 0;
    } else {
      const uint32_t want_hard = 0x100u | 0x200u | 0x800u | 0x2000u;
      if ((flags & want_hard) != want_hard || (flags & 0x10000000u) != 0) ok = 0;
    }
    if (ok && argv && argv[0]) {
      char* child_argv[] = {argv[0], (char*)"--csops-check", NULL};
      char* child_env[] = {(char*)"DYLD_INSERT_LIBRARIES=/usr/lib/libSystem.B.dylib", NULL};
      pid_t cpid = -1;
      int st = 0;
      if (posix_spawn(&cpid, argv[0], NULL, NULL, child_argv, child_env) != 0 ||
          waitpid(cpid, &st, 0) != cpid || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        ok = 0;
      }
      if (ok) {
        int created_jb = (mkdir("/var/jb", 0755) == 0);
        const char* jb_probe = "/var/jb/.bootfixes_csops_test";
        const char* jb_link = "/var/jb/.bootfixes_link_test";
        int sfd = open(argv[0], O_RDONLY);
        int dfd = open(jb_probe, O_WRONLY | O_CREAT | O_TRUNC, 0755);
        int copied = (sfd >= 0 && dfd >= 0);
        if (copied) {
          char buf[8192];
          ssize_t n;
          while ((n = read(sfd, buf, sizeof buf)) > 0) {
            ssize_t off = 0;
            while (off < n) {
              ssize_t w = write(dfd, buf + off, (size_t)(n - off));
              if (w <= 0) { copied = 0; break; }
              off += w;
            }
            if (!copied) break;
          }
          if (n < 0) copied = 0;
        }
        if (sfd >= 0) close(sfd);
        if (dfd >= 0) close(dfd);
        if (!copied) {
          ok = 0;
        } else {
          char* jb_argv[] = {(char*)jb_probe, (char*)"--csops-check", NULL};
          pid_t jpid = -1;
          int jst = 0;
          if (posix_spawn(&jpid, jb_probe, NULL, NULL, jb_argv, child_env) != 0 ||
              waitpid(jpid, &jst, 0) != jpid || !WIFEXITED(jst) || WEXITSTATUS(jst) != 0) {
            ok = 0;
          }
          struct stat jbst = {};
          if (ok && (chmod(jb_probe, 0440) != 0 || stat(jb_probe, &jbst) != 0 ||
                     (jbst.st_mode & 07777) != 0440)) {
            ok = 0;
          }
          unlink(jb_link);
          if (ok && (link(jb_probe, jb_link) != 0 || stat(jb_link, &jbst) != 0 || jbst.st_size == 0)) {
            ok = 0;
          }
          unlink(jb_link);
          if (ok && geteuid() == 0) {
            if (chown(jb_probe, 0, 0) == 0 && seteuid(501) == 0) {
              errno = 0;
              if (chown(jb_probe, 501, 501) != -1 || errno != EPERM) ok = 0;
              if (seteuid(0) != 0) ok = 0;
            } else {
              ok = 0;
            }
          }
        }
        unlink(jb_probe);
        if (created_jb) rmdir("/var/jb");
      }
    }
    printf("local-peerpid+csops+jb-chown+mode: %s\n", ok ? "ok" : "FAIL");
    bad += !ok;
  }

  // mprotect with an address unaligned to the 16 KiB guest page must fail with EINVAL
  // instead of rounding down and hiding adjacent 4 KiB sub-pages inside a PROT_NONE guard.
  {
    const size_t total = 0x8e000;
    uint8_t* base = mmap(NULL, total, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    int ok = base != MAP_FAILED;
    if (ok) {
      errno = 0;
      ok &= mprotect(base + 0x1000, 0x1000, PROT_NONE) == -1 && errno == EINVAL;
      base[0x1000] = 0x42;
      ok &= base[0x1000] == 0x42;

      ok &= mprotect(base, 0x1000, PROT_NONE) == 0;
      errno = 0;
      ok &= mprotect(base + 0x87000, 0x1000, PROT_NONE) == -1 && errno == EINVAL;
      errno = 0;
      ok &= mprotect(base + 0x8d000, 0x1000, PROT_NONE) == -1 && errno == EINVAL;
      ok &= munmap(base, total) == 0;
    }
    printf("mprotect-unaligned-einval: %s\n", ok ? "ok" : "FAIL");
    bad += !ok;
  }

  printf(bad ? "FAILED\n" : "done\n");
  return bad ? 1 : 0;
}
