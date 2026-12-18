// SPDX-License-Identifier: GPL-3.0-or-later

// What a daemon does to act for a user's persona and to keep keychain items:
//  - a voucher with a persona (bank attribute), adopted through libdispatch, makes that
//    the thread's current persona, and dropping it gives the process's back;
//  - a key wrapped by the keybag (AppleKeyStore) unwraps to the same key, and only as
//    the class it was wrapped for.
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

kern_return_t mach_voucher_attr_command(mach_voucher_t, mach_voucher_attr_key_t, mach_voucher_attr_command_t,
                                        mach_voucher_attr_content_t, mach_voucher_attr_content_size_t,
                                        mach_voucher_attr_content_t, mach_voucher_attr_content_size_t*);
typedef struct voucher_s* voucher_t;
voucher_t voucher_copy_with_persona_mach_voucher(mach_voucher_t);
voucher_t voucher_adopt(voucher_t);
uid_t voucher_get_current_persona(void);
int sandbox_container_path_for_pid(pid_t, char* buffer, size_t size);
int _sandbox_in_a_container(void);
int sandbox_check(pid_t pid, const char* operation, int type, ...);
int sandbox_init_with_parameters(const char* profile, uint64_t flags, const char* const parameters[], char** errorbuf);
char* sandbox_extension_issue_file(const char* ext_class, const char* path, uint32_t flags);
int64_t sandbox_extension_consume(const char* extension_token);
int sandbox_extension_release(int64_t extension_handle);
extern int __mac_syscall(const char* policy, int call, void* arg);

static mach_voucher_t persona_voucher(uint32_t persona) {
  struct {
    mach_voucher_attr_recipe_data_t r;
    struct { uint32_t persona_id; uint64_t unique_pid; } info;
  } recipe = {{.key = MACH_VOUCHER_ATTR_KEY_BANK, .command = 611 /*BANK_MODIFY_PERSONA*/, .content_size = 16},
              {persona, 0}};
  mach_voucher_t kv = MACH_VOUCHER_NULL;
  kern_return_t kr = host_create_mach_voucher(mach_host_self(), (mach_voucher_attr_raw_recipe_array_t)&recipe,
                                              sizeof recipe, &kv);
  return kr ? MACH_VOUCHER_NULL : kv;
}

int main(int argc, char** argv) {
  if (argc >= 3 && strcmp(argv[1], "--check-container") == 0) {
    char cpath[1024] = {};
    int r = sandbox_container_path_for_pid(getpid(), cpath, sizeof cpath);
    int in_c = _sandbox_in_a_container();
    if (r != 0 || in_c != 1 || strcmp(cpath, argv[2]) != 0) return 1;
    if (argc < 6) return 0;

    // Drop to non-root mobile UID to verify cross-app container isolation and HMAC extensions.
    if (seteuid(501) != 0) return 2;
    const char* other = argv[3];
    const char* ro_tok = argv[4];
    const char* parent_tok = argv[5];

    // Forged unsigned token and wrong-PID targeted token must both fail with EINVAL.
    const char* forged =
        "0000000000000000000000000000000000000000000000000000000000000000;"
        "00;00000000;00000000;00000000;000000000000001a;com.apple.app-sandbox.read-write;01;0;/private/var/Keychains";
    errno = 0;
    if (sandbox_extension_consume(forged) != -1 || errno != EINVAL) return 3;
    errno = 0;
    if (sandbox_extension_consume(parent_tok) != -1 || errno != EINVAL) return 4;

    // Unprivileged containerized app cannot overwrite container paths (call 0x42) or issue
    // com.apple.sandbox.container tokens (call 5).
    uint64_t set_args[3] = {(uint64_t)getpid(), 0, (uint64_t)other};
    errno = 0;
    if (__mac_syscall("Sandbox", 0x42, set_args) != -1 || errno != EPERM) return 5;
    char out_tok[2048] = {};
    uint64_t issue_args[7] = {(uint64_t)"com.apple.sandbox.container", 0, (uint64_t)other, 0,
                              (uint64_t)out_tok, (uint64_t)getpid(), 0};
    errno = 0;
    if (__mac_syscall("Sandbox", 5, issue_args) != -1 || errno != EPERM) return 6;

    // Direct access to another app's container or /private/var/Keychains is denied with EPERM.
    char other_file[512];
    snprintf(other_file, sizeof other_file, "%s/secret.txt", other);
    struct stat st;
    errno = 0;
    if (open(other_file, O_RDONLY) != -1 || errno != EPERM) return 7;
    errno = 0;
    if (stat(other_file, &st) != -1 || errno != EPERM) return 8;
    errno = 0;
    if (stat("/private/var/Keychains", &st) != -1 || errno != EPERM) return 9;
    if (sandbox_check(getpid(), "file-read-data", 1 /*SANDBOX_FILTER_PATH*/, other_file) != 1) return 10;

    // Consuming a valid HMAC-signed read-only extension permits read but still denies write;
    // releasing the handle revokes read again and rejects double-release.
    int64_t h = sandbox_extension_consume(ro_tok);
    if (h <= 0) return 11;
    if (sandbox_check(getpid(), "file-read-data", 1, other_file) != 0) return 12;
    if (sandbox_check(getpid(), "file-write-data", 1, other_file) != 1) return 13;
    if (sandbox_extension_release(h) != 0) return 14;
    errno = 0;
    if (sandbox_extension_release(h) != -1 || errno != ENOENT) return 15;
    if (sandbox_check(getpid(), "file-read-data", 1, other_file) != 1) return 16;
    return 0;
  }
  int bad = 0;
  // kpersona_info v2 layout as in kernel/bsd_misc.cpp. UserManagement
  // reuses the preallocated mobile persona when looking up UID 501.
  int (*lookup)(uid_t, void*) = dlsym(RTLD_DEFAULT, "kpersona_info");
  uint32_t info[87] = {2};
  bad += !lookup || lookup(1000, info) != 0 || info[86] != 501 ||
         strcmp((const char*)info + 88, "FEEDEEEE-DDDD-CCCC-BBBB-0000000001F5") != 0;
  uid_t mine = voucher_get_current_persona();
  enum { kOther = 1001 };
  mach_voucher_t kv = persona_voucher(kOther);
  uint32_t id = 0;
  mach_voucher_attr_content_size_t size = sizeof id;
  kern_return_t kr = kv ? mach_voucher_attr_command(kv, MACH_VOUCHER_ATTR_KEY_BANK, 3 /*BANK_PERSONA_ID*/, NULL, 0,
                                                    (mach_voucher_attr_content_t)&id, &size) : KERN_FAILURE;
  printf("persona voucher: %s, its persona %u (kr %d)\n", kv ? "made" : "null", id, kr);
  bad += !kv || kr || id != kOther;

  // As UserManagement does it: the task's own voucher first (mach_voucher_persona_self),
  // then one for the other persona made from it.
  mach_voucher_attr_recipe_data_t self_recipe[2] = {
      {.key = MACH_VOUCHER_ATTR_KEY_BANK, .command = 610 /*BANK_CREATE*/},
      {.key = MACH_VOUCHER_ATTR_KEY_BANK, .command = MACH_VOUCHER_ATTR_SEND_PREPROCESS}};
  mach_voucher_t self_kv = MACH_VOUCHER_NULL;
  host_create_mach_voucher(mach_host_self(), (mach_voucher_attr_raw_recipe_array_t)self_recipe, sizeof self_recipe,
                           &self_kv);
  printf("the task's own voucher: %s\n", self_kv ? "made" : "null");
  bad += !self_kv;

  voucher_t v = voucher_copy_with_persona_mach_voucher(kv);
  voucher_t before = voucher_adopt(v);
  uid_t during = voucher_get_current_persona();
  voucher_adopt(before);
  uid_t after = voucher_get_current_persona();
  printf("current persona: %u, with the voucher adopted %u, afterwards %u\n", mine, during, after);
  bad += during != kOther || after != mine;

  io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleKeyStore"));
  io_connect_t conn = 0;
  IOServiceOpen(svc, mach_task_self(), 0, &conn);
  uint8_t key[32], wrapped[128], back[32];
  for (int i = 0; i < 32; ++i) key[i] = (uint8_t)(i * 7 + 1);
  uint64_t in[2] = {0 /*handle*/, 7 /*class*/}, cls = 0;
  uint32_t ncls = 1;
  size_t wlen = sizeof wrapped, blen = sizeof back;
  kr = IOConnectCallMethod(conn, 10, in, 2, key, sizeof key, &cls, &ncls, wrapped, &wlen);
  kern_return_t kr2 = IOConnectCallMethod(conn, 11, in, 2, wrapped, wlen, NULL, NULL, back, &blen);
  printf("key wrap: kr %#x, %zu bytes, class %llu; unwrap: kr %#x, %zu bytes, %s\n", kr, wlen, cls, kr2, blen,
         blen == 32 && !memcmp(key, back, 32) ? "same key" : "DIFFERENT");
  bad += kr || kr2 || wlen != 40 || blen != 32 || memcmp(key, back, 32);
  in[1] = 6;  // another class
  blen = sizeof back;
  kr2 = IOConnectCallMethod(conn, 11, in, 2, wrapped, wlen, NULL, NULL, back, &blen);
  printf("unwrap as another class: %s\n", kr2 ? "refused" : "accepted");
  bad += kr2 == 0;

  // Settings queries this MobileKeyBag API to see whether a passcode is set.
  void* mkb = dlopen("/System/Library/PrivateFrameworks/MobileKeyBag.framework/MobileKeyBag", RTLD_LAZY);
  int (*get_device_lock_state)(CFDictionaryRef) = mkb ? dlsym(mkb, "MKBGetDeviceLockState") : NULL;
  int lock_state = get_device_lock_state ? get_device_lock_state(NULL) : -1;
  printf("device lock state: %d\n", lock_state);
  bad += lock_state != 3;  // passcode disabled
  if (mkb) dlclose(mkb);

  // Uncontainerized process: sandbox_container_path_for_pid fails with ENOTSUP (matching
  // XNU) and _sandbox_in_a_container() is 0; a containerized child reports its container path.
  char path[1024];
  memset(path, 0xEE, sizeof path);
  errno = 0;
  int sr = sandbox_container_path_for_pid(getpid(), path, sizeof path);
  int se = errno;
  int in_c = _sandbox_in_a_container();
  printf("sandbox container path: ret %d errno %d in_container %d\n", sr, se, in_c);
  bad += sr != -1 || se != ENOTSUP || in_c != 0;
  {
    const char* want = "/private/var/mobile/Containers/Data/Application/00000000-0000-0000-0000-000000000001";
    const char* other = "/private/var/mobile/Containers/Data/Application/00000000-0000-0000-0000-000000000002";
    char* ro_tok = sandbox_extension_issue_file("com.apple.app-sandbox.read", other, 0);
    char parent_tok[2048] = {};
    uint64_t issue_parent[7] = {(uint64_t)"com.apple.app-sandbox.read", 0, (uint64_t)other, 0,
                                (uint64_t)parent_tok, (uint64_t)getpid(), 0};
    int issued_parent = __mac_syscall("Sandbox", 5, issue_parent) == 0 && parent_tok[0] != '\0';
    char env_home[256];
    snprintf(env_home, sizeof env_home, "CFFIXED_USER_HOME=%s", want);
    char* cargv[] = {"/usr/local/bin/persona", "--check-container", (char*)want, (char*)other,
                     ro_tok ? ro_tok : (char*)"", parent_tok, NULL};
    char* cenvp[] = {env_home, NULL};
    pid_t cpid = 0;
    int sp = (ro_tok && issued_parent) ? posix_spawn(&cpid, cargv[0], NULL, NULL, cargv, cenvp) : -1;
    int wst = 0;
    int cok = (sp == 0 && waitpid(cpid, &wst, 0) == cpid && WIFEXITED(wst) && WEXITSTATUS(wst) == 0);
    free(ro_tok);
    printf("containerized child: %s (exit %d)\n", cok ? "ok" : "FAIL", WIFEXITED(wst) ? WEXITSTATUS(wst) : -1);
    bad += !cok;

    // Canonical subject stability across issue and consume: a symlink retargeted after
    // issuance must keep the token bound to the original canonical path, not the new target.
    char alias_dir[] = "/tmp/sb_alias_XXXXXX";
    if (mkdtemp(alias_dir) != NULL) {
      char target_a[256], target_b[256], link_p[256];
      snprintf(target_a, sizeof target_a, "%s/a", alias_dir);
      snprintf(target_b, sizeof target_b, "%s/b", alias_dir);
      snprintf(link_p, sizeof link_p, "%s/link", alias_dir);
      mkdir(target_a, 0755);
      mkdir(target_b, 0755);
      int sym_ok = symlink(target_a, link_p) == 0;
      char* alias_tok = sym_ok ? sandbox_extension_issue_file("com.apple.app-sandbox.read", link_p, 0) : NULL;
      unlink(link_p);
      int retarget_ok = symlink(target_b, link_p) == 0;
      int has_a = alias_tok != NULL && strstr(alias_tok, target_a) != NULL &&
                  strstr(alias_tok, target_b) == NULL;
      int64_t ah = alias_tok ? sandbox_extension_consume(alias_tok) : -1;
      int rel_ok = ah > 0 && sandbox_extension_release(ah) == 0;
      free(alias_tok);
      unlink(link_p);
      rmdir(target_a);
      rmdir(target_b);
      rmdir(alias_dir);
      printf("alias-stable token: sym %d retarget %d has_canon_a %d consume_release %d\n",
             sym_ok, retarget_ok, has_a, rel_ok);
      bad += !sym_ok || !retarget_ok || !has_a || !rel_ok;
    } else {
      bad += 1;
    }
  }

  // sandbox_check with no operation asks whether a process is sandboxed. This program has
  // no profile and launchd has none; nothing is denied (profiles are not evaluated). Once
  // it applies a profile to itself it is sandboxed, and still nothing is denied.
  int self_boxed = sandbox_check(getpid(), NULL, 0);
  int init_boxed = sandbox_check(1, NULL, 0);
  int denied = sandbox_check(getpid(), "mach-lookup", 2 /*SANDBOX_FILTER_GLOBAL_NAME*/, "com.apple.cfprefsd.daemon");
  char* err = NULL;
  int applied = sandbox_init_with_parameters("temporary-sandbox", 2 /*SANDBOX_NAMED_BUILTIN*/, NULL, &err);
  int now_boxed = sandbox_check(getpid(), NULL, 0);
  int now_denied = sandbox_check(getpid(), "mach-lookup", 2, "com.apple.cfprefsd.daemon");
  printf("sandbox_check: sandboxed %d, launchd %d, denied %d; profile applied %d (%s): sandboxed %d, denied %d\n",
         self_boxed, init_boxed, denied, applied, err ? err : "", now_boxed, now_denied);
  bad += self_boxed != 0 || init_boxed != 0 || denied != 0 || applied != 0 || now_boxed != 1 || now_denied != 0;

  printf(bad ? "FAILED\n" : "done\n");
  return 0;
}
