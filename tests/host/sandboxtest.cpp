// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of kernel/sandbox.h: RFC 4231 HMAC-SHA256, sandbox extension token signing
// and verification, path canonicalization, ExtensionTable lifecycle, cross-app Data
// container isolation, Keychains/keybags protection, and container-manager authorization.
//   scripts/test-host.sh
#include <cstdio>
#include <cstring>
#include <string>

#include "../../kernel/sandbox.h"

namespace sb = idroid::sandbox;

static int failures;

static void check(const char* what, bool ok) {
  if (ok) {
    printf("ok   %s\n", what);
  } else {
    printf("FAIL %s\n", what);
    ++failures;
  }
}

static std::string to_hex(const uint8_t* p, size_t n) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out(n * 2, '\0');
  for (size_t i = 0; i < n; ++i) {
    out[i * 2] = kHex[p[i] >> 4];
    out[i * 2 + 1] = kHex[p[i] & 0xf];
  }
  return out;
}

static void test_hmac_rfc4231() {
  uint8_t mac[32];

  // RFC 4231 Test Case 1
  uint8_t key1[20];
  memset(key1, 0x0b, sizeof key1);
  const char* msg1 = "Hi There";
  sb::hmac_sha256(key1, sizeof key1, reinterpret_cast<const uint8_t*>(msg1), strlen(msg1), mac);
  check("RFC 4231 TC1",
        to_hex(mac, 32) == "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7");

  // RFC 4231 Test Case 2
  const char* key2 = "Jefe";
  const char* msg2 = "what do ya want for nothing?";
  sb::hmac_sha256(reinterpret_cast<const uint8_t*>(key2), strlen(key2),
                  reinterpret_cast<const uint8_t*>(msg2), strlen(msg2), mac);
  check("RFC 4231 TC2",
        to_hex(mac, 32) == "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");

  // RFC 4231 Test Case 6 (key longer than 64-byte block)
  uint8_t key6[131];
  memset(key6, 0xaa, sizeof key6);
  const char* msg6 = "Test Using Larger Than Block-Size Key - Hash Key First";
  sb::hmac_sha256(key6, sizeof key6, reinterpret_cast<const uint8_t*>(msg6), strlen(msg6), mac);
  check("RFC 4231 TC6",
        to_hex(mac, 32) == "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54");
}

static void test_tokens() {
  uint8_t key_a[sb::kKeyLen], key_b[sb::kKeyLen];
  for (size_t i = 0; i < sb::kKeyLen; ++i) {
    key_a[i] = static_cast<uint8_t>(0x10 + i);
    key_b[i] = static_cast<uint8_t>(0x80 + i);
  }

  sb::TokenFields f{};
  f.target_pid = 0;
  f.type = 0;
  f.flags = 0x1a;
  snprintf(f.ext_class, sizeof f.ext_class, "com.apple.app-sandbox.read");
  snprintf(f.subject, sizeof f.subject, "/private/var/mobile/Containers/Data/Application/UUID-B/doc;1.txt");

  char tok[sb::kMaxTokenLen];
  check("issue generic token", sb::issue_token(key_a, f, tok, sizeof tok));

  sb::TokenFields out{};
  check("verify generic token with NUL len",
        sb::verify_token(key_a, tok, strlen(tok) + 1, 99, &out) &&
            out.target_pid == 0 && out.type == 0 && out.flags == 0x1a &&
            strcmp(out.ext_class, f.ext_class) == 0 && strcmp(out.subject, f.subject) == 0);
  check("verify generic token without NUL len",
        sb::verify_token(key_a, tok, strlen(tok), 123, &out));
  check("reject generic token under wrong boot key",
        !sb::verify_token(key_b, tok, strlen(tok) + 1, 99, &out));

  // Single-character tampering across every part of the token must fail.
  bool any_tamper_accepted = false;
  const size_t tlen = strlen(tok);
  for (size_t i = 0; i < tlen; ++i) {
    char bad[sb::kMaxTokenLen];
    memcpy(bad, tok, tlen + 1);
    bad[i] = (bad[i] == 'a') ? 'b' : 'a';
    if (sb::verify_token(key_a, bad, tlen + 1, 99, &out)) {
      any_tamper_accepted = true;
      break;
    }
  }
  check("reject single-char tamper at every offset", !any_tamper_accepted);

  // Legacy unsigned all-zero MAC token must be rejected.
  const char* legacy =
      "0000000000000000000000000000000000000000000000000000000000000000;"
      "00;00000000;00000000;00000000;000000000000001a;com.apple.app-sandbox.read-write;01;0;/private/var/Keychains";
  check("reject unsigned legacy zero-MAC token",
        !sb::verify_token(key_a, legacy, strlen(legacy) + 1, 99, &out));

  // Targeted PID token: only consumer_pid == target_pid may consume it.
  sb::TokenFields targeted = f;
  targeted.target_pid = 42;
  snprintf(targeted.ext_class, sizeof targeted.ext_class, "com.apple.sandbox.container");
  snprintf(targeted.subject, sizeof targeted.subject, "/Users/mobile/Library/Containers/com.demo.app/Data");
  check("issue PID-targeted token", sb::issue_token(key_a, targeted, tok, sizeof tok));
  check("accept PID-targeted token for matching PID",
        sb::verify_token(key_a, tok, strlen(tok) + 1, 42, &out) && out.target_pid == 42);
  check("reject PID-targeted token for wrong PID",
        !sb::verify_token(key_a, tok, strlen(tok) + 1, 43, &out));

  // Negative target_pid (-1) is generic/untargeted.
  sb::TokenFields neg = f;
  neg.target_pid = -1;
  check("issue -1 untargeted token", sb::issue_token(key_a, neg, tok, sizeof tok));
  check("accept -1 untargeted token for any PID",
        sb::verify_token(key_a, tok, strlen(tok) + 1, 777, &out) && out.target_pid == -1);

  // Interior NUL smuggling must be rejected.
  char nul_tok[sb::kMaxTokenLen];
  memcpy(nul_tok, tok, strlen(tok) + 1);
  size_t full_len = strlen(tok) + 1;
  nul_tok[full_len] = 'x';
  check("reject interior NUL smuggling",
        !sb::verify_token(key_a, nul_tok, full_len + 1, 777, &out));

  // Semicolon in ext_class must be rejected at issue time.
  sb::TokenFields bad_cls = f;
  snprintf(bad_cls.ext_class, sizeof bad_cls.ext_class, "com.apple.bad;01;0;/");
  check("reject semicolon in ext_class", !sb::issue_token(key_a, bad_cls, tok, sizeof tok));
}

static void test_paths_and_containers() {
  char out[sb::kMaxPathLen];

  check("normalize /var -> /private/var",
        sb::normalize_guest_path("/var/mobile//Containers/../Containers/Data/Application/A/", out, sizeof out) &&
            strcmp(out, "/private/var/mobile/Containers/Data/Application/A") == 0);
  check("normalize /tmp -> /private/tmp",
        sb::normalize_guest_path("/tmp/foo/./bar", out, sizeof out) &&
            strcmp(out, "/private/tmp/foo/bar") == 0);
  check("normalize root /.. clamps at /",
        sb::normalize_guest_path("/../../etc/hosts", out, sizeof out) &&
            strcmp(out, "/private/etc/hosts") == 0);
  check("normalize rejects relative path", !sb::normalize_guest_path("relative/path", out, sizeof out));

  check("path_within exact", sb::path_within("/a/b", "/a/b"));
  check("path_within child", sb::path_within("/a/b/c", "/a/b"));
  check("path_within rejects sibling prefix collision", !sb::path_within("/a/b2", "/a/b"));
  check("path_within trailing slash", sb::path_within("/a/b/c/", "/a/b/"));

  check("extract iOS app container",
        sb::extract_app_container_root("/var/mobile/Containers/Data/Application/UUID-1/Documents/f", out, sizeof out) &&
            strcmp(out, "/private/var/mobile/Containers/Data/Application/UUID-1") == 0);
  check("extract macOS app container",
        sb::extract_app_container_root("/Users/mobile/Library/Containers/com.apple.TextEdit/Data/Documents/a",
                                       out, sizeof out) &&
            strcmp(out, "/Users/mobile/Library/Containers/com.apple.TextEdit") == 0);
  check("parent Application dir is not an app container",
        !sb::extract_app_container_root("/private/var/mobile/Containers/Data/Application", out, sizeof out));
  check("parent macOS Containers dir is not an app container",
        !sb::extract_app_container_root("/Users/mobile/Library/Containers/", out, sizeof out));
  check("AppGroup is not an app Data container",
        !sb::extract_app_container_root("/private/var/mobile/Containers/Shared/AppGroup/G1/file", out, sizeof out));
  check("PluginKitPlugin is not an app Data container",
        !sb::extract_app_container_root("/private/var/mobile/Containers/Data/PluginKitPlugin/P1/x", out, sizeof out));

  check("classify read-only extension",
        sb::classify_extension("com.apple.app-sandbox.read", 0, "/a") == sb::Access::kReadOnly);
  check("classify read-write extension",
        sb::classify_extension("com.apple.app-sandbox.read-write", 0, "/a") == sb::Access::kReadWrite);
  check("classify user-selected read-only",
        sb::classify_extension("com.apple.security.files.user-selected.read-only", 0, "/a") == sb::Access::kReadOnly);
  check("classify container extension",
        sb::classify_extension("com.apple.sandbox.container", 0, "/a") == sb::Access::kReadWrite);
  check("classify mach extension as non-file",
        sb::classify_extension("com.apple.app-sandbox.mach", 2, "/fake/path") == sb::Access::kNone);
  check("classify non-path subject as non-file",
        sb::classify_extension("com.apple.app-sandbox.read-write", 0, "not-a-path") == sb::Access::kNone);
}

static void test_extension_table_and_policy() {
  sb::ExtensionTable exts;
  const char* app_a = "/private/var/mobile/Containers/Data/Application/UUID-A";
  const char* app_b = "/private/var/mobile/Containers/Data/Application/UUID-B";
  const char* app_a2 = "/private/var/mobile/Containers/Data/Application/UUID-A2";

  sb::PolicyContext ctx{};
  ctx.euid = 501;
  ctx.bypass_entitlement = false;
  ctx.self_container = app_a;
  ctx.extensions = &exts;

  // Own container, parent dir, AppGroups, and system paths are allowed.
  check("own container read allowed", !sb::should_deny_path(ctx, "/private/var/mobile/Containers/Data/Application/UUID-A/Documents/a", false));
  check("own container via /var allowed", !sb::should_deny_path(ctx, "/var/mobile/Containers/Data/Application/UUID-A/tmp/x", true));
  check("parent Application dir stat allowed", !sb::should_deny_path(ctx, "/private/var/mobile/Containers/Data/Application", false));
  check("AppGroup allowed", !sb::should_deny_path(ctx, "/private/var/mobile/Containers/Shared/AppGroup/GRP/db", true));
  check("System path allowed", !sb::should_deny_path(ctx, "/System/Library/Frameworks/Foundation.framework", false));

  // Cross-app containers and Keychains/keybags are denied without extensions.
  check("other app container read denied", sb::should_deny_path(ctx, "/private/var/mobile/Containers/Data/Application/UUID-B/Documents/secret", false));
  check("other app container write denied", sb::should_deny_path(ctx, "/private/var/mobile/Containers/Data/Application/UUID-B/Documents/secret", true));
  check("other app container root denied", sb::should_deny_path(ctx, app_b, false));
  check("sibling prefix collision UUID-A2 denied", sb::should_deny_path(ctx, app_a2, false));
  check("dot-dot traversal into UUID-B denied",
        sb::should_deny_path(ctx, "/private/var/mobile/Containers/Data/Application/UUID-A/../UUID-B/secret", false));
  check("Keychains dir denied", sb::should_deny_path(ctx, "/private/var/Keychains/keychain-2.db", false));
  check("Keychains via /var denied", sb::should_deny_path(ctx, "/var/Keychains", false));
  check("keybags denied", sb::should_deny_path(ctx, "/private/var/keybags/systembag.kb", false));

  // Root, uncontainerized processes, and bypass-entitled processes are never denied.
  sb::PolicyContext root_ctx = ctx;
  root_ctx.euid = 0;
  check("root allowed other container", !sb::should_deny_path(root_ctx, app_b, true));
  check("root allowed Keychains", !sb::should_deny_path(root_ctx, "/private/var/Keychains/keychain-2.db", true));

  sb::PolicyContext daemon_ctx = ctx;
  daemon_ctx.self_container = nullptr;
  check("uncontainerized daemon allowed other container", !sb::should_deny_path(daemon_ctx, app_b, true));

  sb::PolicyContext entitled_ctx = ctx;
  entitled_ctx.bypass_entitlement = true;
  check("bypass-entitled app allowed other container", !sb::should_deny_path(entitled_ctx, app_b, true));

  // Consumed read-only extension grants read (and only read) inside its subtree.
  int64_t h_ro = exts.add(sb::Access::kReadOnly, "/var/mobile/Containers/Data/Application/UUID-B/Shared");
  check("consume read-only extension", h_ro > 0 && exts.count() == 1);
  check("RO extension allows read inside subtree",
        !sb::should_deny_path(ctx, "/private/var/mobile/Containers/Data/Application/UUID-B/Shared/file.txt", false));
  check("RO extension still denies write inside subtree",
        sb::should_deny_path(ctx, "/private/var/mobile/Containers/Data/Application/UUID-B/Shared/file.txt", true));
  check("RO extension does not leak to sibling prefix Shared2",
        sb::should_deny_path(ctx, "/private/var/mobile/Containers/Data/Application/UUID-B/Shared2/file.txt", false));
  check("RO extension does not leak to rest of UUID-B",
        sb::should_deny_path(ctx, "/private/var/mobile/Containers/Data/Application/UUID-B/Private/key", false));

  // Release revokes access and double-release fails cleanly.
  check("release RO extension", exts.release(h_ro) && exts.count() == 0);
  check("double-release returns false", !exts.release(h_ro));
  check("release invalid handle 0 returns false", !exts.release(0));
  check("after release read is denied again",
        sb::should_deny_path(ctx, "/private/var/mobile/Containers/Data/Application/UUID-B/Shared/file.txt", false));

  // Consumed read-write extension grants both read and write.
  int64_t h_rw = exts.add(sb::Access::kReadWrite, app_b);
  check("RW extension allows read", !sb::should_deny_path(ctx, "/private/var/mobile/Containers/Data/Application/UUID-B/a", false));
  check("RW extension allows write", !sb::should_deny_path(ctx, "/private/var/mobile/Containers/Data/Application/UUID-B/a", true));
  check("release RW extension", exts.release(h_rw));

  // macOS container isolation: own metadata + Data allowed, sibling container denied,
  // macOS ~/Library/Keychains allowed for legacy Security.framework compatibility.
  sb::PolicyContext mac_ctx{};
  mac_ctx.euid = 501;
  mac_ctx.self_container = "/Users/mobile/Library/Containers/com.apple.TextEdit/Data";
  mac_ctx.extensions = &exts;
  check("macOS own container metadata allowed",
        !sb::should_deny_path(mac_ctx, "/Users/mobile/Library/Containers/com.apple.TextEdit/.com.apple.containermanagerd.metadata.plist", false));
  check("macOS own container Data allowed",
        !sb::should_deny_path(mac_ctx, "/Users/mobile/Library/Containers/com.apple.TextEdit/Data/Documents/a.txt", true));
  check("macOS other container denied",
        sb::should_deny_path(mac_ctx, "/Users/mobile/Library/Containers/com.apple.Notes/Data/Library/notes.db", false));
  check("macOS sibling prefix collision denied",
        sb::should_deny_path(mac_ctx, "/Users/mobile/Library/Containers/com.apple.TextEdit2/Data/a", false));
  check("macOS user Library/Keychains allowed",
        !sb::should_deny_path(mac_ctx, "/Users/mobile/Library/Keychains/login.keychain-db", false));

  // Table exhaustion and slot reuse.
  int64_t handles[sb::kMaxExtensions];
  bool all_added = true;
  for (int i = 0; i < sb::kMaxExtensions; ++i) {
    handles[i] = exts.add(sb::Access::kNone, nullptr);
    if (handles[i] <= 0) all_added = false;
  }
  check("fill ExtensionTable to capacity", all_added && exts.count() == sb::kMaxExtensions);
  check("overflow ExtensionTable returns -1", exts.add(sb::Access::kNone, nullptr) == -1);
  check("release frees slot for reuse", exts.release(handles[0]) && exts.add(sb::Access::kNone, nullptr) > 0);
  exts.clear();
  check("clear empties ExtensionTable", exts.count() == 0);
  // Clearing an already-empty table is a fast no-op and subsequent add/clear still works.
  exts.clear();
  check("clear on empty ExtensionTable remains empty", exts.count() == 0);
  int64_t h_one = exts.add(sb::Access::kReadOnly, app_b);
  check("re-add after clear succeeds", h_one > 0 && exts.count() == 1);
  exts.clear();
  check("selective clear revokes active entry",
        exts.count() == 0 && !exts.allows(app_b, false) && !exts.release(h_one));
}

static void test_container_manager_auth() {
  const char* app_a = "/private/var/mobile/Containers/Data/Application/UUID-A";
  check("root may manage containers", sb::may_manage_containers(0, false, false, app_a, "/usr/local/bin/x"));
  check("container-manager entitlement may manage containers",
        sb::may_manage_containers(501, true, false, nullptr, "/usr/libexec/custom"));
  check("uncontainerized secinitd may manage containers",
        sb::may_manage_containers(501, false, false, nullptr, "/usr/libexec/secinitd"));
  check("uncontainerized containermanagerd may manage containers",
        sb::may_manage_containers(501, false, false, "", "/usr/libexec/containermanagerd"));
  check("uncontainerized containermanagerd_system may manage containers",
        sb::may_manage_containers(501, false, false, "", "/usr/libexec/containermanagerd_system"));
  check("arbitrary uncontainerized non-root denied",
        !sb::may_manage_containers(501, false, false, nullptr, "/usr/local/bin/unpriv"));
  check("containerized non-root app denied",
        !sb::may_manage_containers(501, false, false, app_a, "/var/containers/Bundle/Application/X/App"));
  check("containerized app claiming secinitd path still denied",
        !sb::may_manage_containers(501, false, false, app_a, "/usr/libexec/secinitd"));
}

int main() {
  test_hmac_rfc4231();
  test_tokens();
  test_paths_and_containers();
  test_extension_table_and_policy();
  test_container_manager_auth();
  printf(failures ? "FAILED\n" : "done\n");
  return failures != 0;
}
