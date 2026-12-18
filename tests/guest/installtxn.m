// SPDX-License-Identifier: GPL-3.0-or-later
// xcrun --sdk macosx clang -fobjc-arc -framework Foundation tests/guest/installtxn.m -o /tmp/txn && /tmp/txn
#import "../../guest/installer/install_transaction.h"
#import "../../guest/installer/install_registration.h"
static BOOL failBackup;
static BOOL testMove(NSString *src, NSString *dst) {
  if (failBackup && [dst.stringByDeletingLastPathComponent.lastPathComponent isEqualToString:@".jb-backup"]) {
    failBackup = NO;
    return NO;
  }
  return moveAside(src, dst);
}
#define moveAside testMove
#import "../../guest/installer/jb_sync.h"
#undef moveAside
#include <assert.h>

static void makeDir(NSString *s) {
  assert([NSFileManager.defaultManager createDirectoryAtPath:s withIntermediateDirectories:YES attributes:nil error:nil]);
}
static NSString *at(NSString *path, NSString *leaf) { return [path stringByAppendingPathComponent:leaf]; }
static void exercise(int mode, BOOL renamed) {
  NSString *root = at(NSTemporaryDirectory(),NSUUID.UUID.UUIDString);
  NSString *entry = at(root,@"inbox/job"), *dir = at(root,@"application/UUID");
  NSString *old = at(dir,@"Original.app"), *data = at(root,@"Documents/data");
  NSString *next = renamed ? @"New.app" : @"Original.app";
  NSString *src = at(at(entry,@"input/Payload"),next), *dest = at(dir,next), *backup = at(entry,@".previous");
  makeDir(at(src,@"v2")); makeDir(data); makeDir(dir);
  if (mode != 5) {
    makeDir(at(old,@"v1"));
    NSDictionary *previous = @{@"CFBundleIdentifier":@"local.example", @"CFBundleVersion":@"1"};
    NSData *oldXML = [NSPropertyListSerialization dataWithPropertyList:previous format:NSPropertyListXMLFormat_v1_0
                                                              options:0 error:nil];
    assert([oldXML writeToFile:at(old,@"Info.plist") atomically:YES]);
  }
  NSDictionary *info = @{@"CFBundleIdentifier":@"local.example", @"CFBundleVersion":@"2"};
  NSData *xml = [NSPropertyListSerialization dataWithPropertyList:info format:NSPropertyListXMLFormat_v1_0 options:0 error:nil];
  assert([xml writeToFile:at(src,@"Info.plist") atomically:YES]);
  NSDictionary *parsed = installDictionary(at(src,@"Info.plist"));
  assert([parsed isEqual:info]);
  __block NSString *stage;
  __block BOOL rollback = NO;
  NSString *why = nil;
  @try {
    why = replaceInstall(entry,dir,@"local.example",next,mode != 5 && mode != 9,parsed,
                         ^BOOL(NSString *ident, NSString *path, BOOL required, NSDictionary *metadata){
      if ([stage isEqual:@"registering"]) {
        assert([metadata isEqual:info]);
        assert(required && [path isEqual:dest] && realDirectory(at(dest,@"v2")));
        if (mode == 4) @throw @"stop";
        if (mode == 8) return matchesInstallRecord(dest, @"2", old, renamed ? @"2" : @"1");
        return mode == 0 && matchesInstallRecord(dest, metadata[@"CFBundleVersion"], dest, @"2");
      }
      assert(required == (mode != 5 && mode != 9));
      assert(mode == 5 ? path == nil : [path isEqual:old]);
      assert(mode == 5 ? !metadata : [metadata[@"CFBundleVersion"] isEqual:@"1"]);
      rollback = YES;
      return mode != 6;
    },^(NSString *state, NSString *error){
      stage = state;
      if ([state isEqual:@"moving"]) {
        if (mode == 1) assert(moveAside(src,at(entry,@"lost")));
        if (mode == 2) @throw @"stop";
        if (mode == 3) { assert(moveAside(old,backup)); @throw @"stop"; }
      }
    });
  } @catch (NSString *interruption) {
    assert(mode >= 2 && mode <= 4);
  }
  NSDictionary *j = installDictionary(at(entry,@".install.plist"));
  assert(j && realDirectory(data));
  if (mode == 0) {
    assert(!why && regularMarker(at(entry,@".committed")) && realDirectory(at(dest,@"v2")));
    assert(realDirectory(at(backup,@"v1")) && !rollback);
    assert(!restoreInstall(entry,j,dir,^BOOL(NSString *ident, NSString *path, BOOL required, NSDictionary *metadata){
        assert(required == (mode != 5 && mode != 9));
        return YES;
      }));
    assert(realDirectory(at(dest,@"v2")));
  } else {
    assert(!regularMarker(at(entry,@".committed")));
    if (mode == 1 || mode >= 5) {
      assert(why && rollback);
      assert(regularMarker(at(entry,@".rolled-back")) == (mode != 6));
      assert([stage isEqual:(mode == 5 ? @"failed" : mode == 6 ? @"recovery" : @"restored")]);
    }
    for (int i=0; i<2; i++) {
      assert(restoreInstall(entry,j,dir,^BOOL(NSString *ident, NSString *path, BOOL required, NSDictionary *metadata){
        assert(required == (mode != 5 && mode != 9));
        assert(mode == 5 ? !metadata : [metadata[@"CFBundleVersion"] isEqual:@"1"]);
        return YES;
      }));
      if (mode == 5) assert(absent(dest));
      else assert(realDirectory(at(old,@"v1")));
      assert(absent(backup) && realDirectory(data));
    }
  }
  assert([NSFileManager.defaultManager removeItemAtPath:root error:nil]);
}


static void writeBundle(NSString *appDir, NSString *bid, NSString *exe, NSString *ver, NSString *payload) {
  makeDir(appDir);
  NSDictionary *info = @{
    @"CFBundleIdentifier" : bid,
    @"CFBundleExecutable" : exe,
    @"CFBundleVersion" : ver,
  };
  NSData *xml = [NSPropertyListSerialization dataWithPropertyList:info
                                                           format:NSPropertyListXMLFormat_v1_0
                                                          options:0
                                                            error:nil];
  assert([xml writeToFile:at(appDir, @"Info.plist") atomically:YES]);
  assert([[payload dataUsingEncoding:NSUTF8StringEncoding] writeToFile:at(appDir, exe) atomically:YES]);
  chmod(at(appDir, exe).fileSystemRepresentation, 0755);
}

static void exerciseJBSync(void) {
  NSFileManager *fm = NSFileManager.defaultManager;
  NSString *root = at(NSTemporaryDirectory(), NSUUID.UUID.UUIDString);
  NSString *jbApps = at(root, @"jb/Applications");
  NSString *containers = at(root, @"containers");
  NSString *tracking = at(root, @"idroid/jb-apps.plist");
  NSString *pkgClient = at(root, @"libexec/idroid-pkgclient");
  makeDir(jbApps);
  makeDir(containers);
  makeDir(pkgClient.stringByDeletingLastPathComponent);
  assert([[@"pkgclient-v1" dataUsingEncoding:NSUTF8StringEncoding] writeToFile:pkgClient atomically:YES]);

  JBContainerLookup lookup = ^NSURL *(NSString *bid, NSError **err) {
    (void)err;
    NSString *dir = at(containers, bid);
    makeDir(dir);
    return [NSURL fileURLWithPath:dir];
  };

  // 1. Initial Sileo install: staged parent directory must end in ".app" for main-app entitlements,
  //    and giveMeRoot must match pkgClient.
  writeBundle(at(jbApps, @"Sileo.app"), @"org.coolstar.SileoStore", @"Sileo", @"1", @"sileo-bin-v1");
  // A failed ownership write must never leave an unmanaged bundle behind.
  NSString *sileoInstalled = at(at(containers, @"org.coolstar.SileoStore"), @"Sileo.app");
  NSString *blockedTracking = at(root, @"blocked.plist");
  assert(absent(blockedTracking));
  __block BOOL stagedBeforeWrite = NO;
  syncJailbreakApps(jbApps, blockedTracking, pkgClient,
      ^NSURL *(NSString *bid, NSError **err) {
        // The ownership read has succeeded. Make the atomic write fail even as root.
        makeDir(blockedTracking);
        return lookup(bid, err);
      },
      ^enum AdhocSignResult(NSString *path, NSMutableDictionary<NSString *, id> *cache) {
        if ([path.lastPathComponent isEqual:@"Sileo"]) stagedBeforeWrite = YES;
        return ADHOC_SIGN_SIGNED;
      }, nil, nil);
  assert(stagedBeforeWrite && realDirectory(blockedTracking) && absent(sileoInstalled));
  __block NSData *duringRegistration = nil;
  __block BOOL sawAppExtensionOnStage = NO;
  __block NSMutableSet<NSString *> *registered = [NSMutableSet set];
  syncJailbreakApps(
      jbApps, tracking, pkgClient, lookup,
      ^enum AdhocSignResult(NSString *binPath, NSMutableDictionary<NSString *, id> *cache) {
        (void)cache;
        if ([binPath.lastPathComponent isEqualToString:@"Sileo"]) {
          assert([binPath.stringByDeletingLastPathComponent.pathExtension isEqualToString:@"app"]);
          sawAppExtensionOnStage = YES;
        }
        return ADHOC_SIGN_SIGNED;
      },
      ^BOOL(NSString *bid, NSString *expected, BOOL required, NSDictionary *info) {
        (void)info;
        duringRegistration = [NSData dataWithContentsOfFile:tracking];
        assert(installDictionary(tracking)[bid]);
        if (required && expected) [registered addObject:bid];
        else [registered removeObject:bid];
        return YES;
      },
      ^BOOL(NSString *bid, NSString *expected, NSDictionary *info) {
        (void)expected;
        (void)info;
        return [registered containsObject:bid];
      });
  assert(sawAppExtensionOnStage);
  assert(realDirectory(sileoInstalled));
  // Replay the on-disk state from inside the first registration callback.
  assert([duringRegistration writeToFile:tracking atomically:YES]);
  [registered removeAllObjects];
  syncJailbreakApps(jbApps, tracking, pkgClient, lookup, nil,
      ^BOOL(NSString *bid, NSString *path, BOOL required, NSDictionary *info) {
        assert(required && [path isEqual:sileoInstalled]);
        [registered addObject:bid];
        return YES;
      }, ^BOOL(NSString *bid, NSString *path, NSDictionary *info) {
        return [registered containsObject:bid];
      });
  assert([registered containsObject:@"org.coolstar.SileoStore"]);
  // A newer IPA must not receive a success receipt and then be replaced by
  // the next package scan. Retry the same input after uninstalling the package.
  NSString *ipaJob = at(root, @"ipa-job");
  NSString *ipaBundle = at(ipaJob, @"input/Payload/New.app");
  NSString *ident = @"org.coolstar.SileoStore";
  writeBundle(ipaBundle, ident, @"New", @"42", @"new-ipa");
  NSString *(^tryIPA)(BOOL) = ^NSString *(BOOL installed) {
    return replaceIPA(tracking, ipaJob, sileoInstalled.stringByDeletingLastPathComponent,
                      ident, @"New.app", installed, installDictionary(at(ipaBundle, @"Info.plist")),
                      ^BOOL(NSString *bid, NSString *path, BOOL required, NSDictionary *info) {
                        return required && realDirectory(path);
                      }, ^(NSString *stage, NSString *detail) {});
  };
  assert([tryIPA(YES) containsString:@"Remove it in Sileo"]);
  assert(realDirectory(ipaBundle) && absent(at(ipaJob, @".install.plist")));
  assert([installDictionary(at(sileoInstalled, @"Info.plist"))[@"CFBundleVersion"] isEqual:@"1"]);
  assert([[NSString stringWithContentsOfFile:at(sileoInstalled, @"giveMeRoot")
                                    encoding:NSUTF8StringEncoding
                                       error:nil] isEqualToString:@"pkgclient-v1"]);

  // Resource-only package update, followed by a scan of a signed destination.
  NSString *resource = at(at(jbApps, @"Sileo.app"), @"resource");
  assert([@"new" writeToFile:resource atomically:YES encoding:NSUTF8StringEncoding error:nil]);
  JBIsInstalled present = ^BOOL(NSString *bid, NSString *expected, NSDictionary *info) {
    (void)bid; (void)info;
    return realDirectory(expected);
  };
  __block int registrations = 0;
  RegisterBundle restore = ^BOOL(NSString *bid, NSString *expected, BOOL required, NSDictionary *info) {
    (void)bid; (void)info;
    registrations++;
    return required && realDirectory(expected);
  };
  syncJailbreakApps(jbApps, tracking, pkgClient, lookup, nil, restore, present);
  assert(registrations == 1 && [fm fileExistsAtPath:at(sileoInstalled, @"resource")]);
  NSFileHandle *signedFile = [NSFileHandle fileHandleForWritingAtPath:at(sileoInstalled, @"Sileo")];
  [signedFile seekToEndOfFile];
  [signedFile writeData:[@"-signature" dataUsingEncoding:NSUTF8StringEncoding]];
  [signedFile closeFile];
  syncJailbreakApps(jbApps, tracking, pkgClient, lookup, nil, restore, present);
  assert(registrations == 1);

  // Restart after backup and again after a published replacement was registered.
  NSString *saved = at(sileoInstalled.stringByDeletingLastPathComponent, @".jb-backup");
  makeDir(saved);
  assert(moveAside(sileoInstalled, at(saved, @"Sileo.app")));
  syncJailbreakApps(jbApps, tracking, pkgClient, lookup, nil, restore, present);
  assert(registrations == 2 && realDirectory(sileoInstalled) && absent(saved));
  makeDir(saved);
  assert([fm copyItemAtPath:sileoInstalled toPath:at(saved, @"Sileo.app") error:nil]);
  syncJailbreakApps(jbApps, tracking, pkgClient, lookup, nil, restore, present);
  assert(absent(saved) && realDirectory(sileoInstalled));
  assert([@"sileo-bin-v1" writeToFile:at(sileoInstalled, @"Sileo") atomically:YES
                               encoding:NSUTF8StringEncoding error:nil]);

  // Same identifier, renamed directory. Recover on either side of registration.
  NSString *renamed = at(sileoInstalled.stringByDeletingLastPathComponent, @"New.app");
  makeDir(saved);
  assert(moveAside(sileoInstalled, at(saved, @"Sileo.app")));
  assert([fm copyItemAtPath:at(saved, @"Sileo.app") toPath:renamed error:nil]);
  assert(recoverJBBackup(saved, @"org.coolstar.SileoStore", restore, present));
  assert(absent(saved) && absent(sileoInstalled) && realDirectory(renamed));
  makeDir(saved);
  assert([fm copyItemAtPath:renamed toPath:at(saved, @"Sileo.app") error:nil]);
  assert(recoverJBBackup(saved, @"org.coolstar.SileoStore", restore, nil));
  assert(absent(saved) && realDirectory(sileoInstalled) && absent(renamed));

  // 2. ADHOC_SIGN_ERROR during an upgrade aborts staging and preserves the working v1 bundle.
  writeBundle(at(jbApps, @"Sileo.app"), @"org.coolstar.SileoStore", @"Sileo", @"2", @"sileo-bin-v2-longer");
  syncJailbreakApps(
      jbApps, tracking, pkgClient, lookup,
      ^enum AdhocSignResult(NSString *binPath, NSMutableDictionary<NSString *, id> *cache) {
        (void)binPath;
        (void)cache;
        return ADHOC_SIGN_ERROR;
      },
      ^BOOL(NSString *bid, NSString *expected, BOOL required, NSDictionary *info) {
        (void)bid; (void)expected; (void)required; (void)info;
        return YES;
      },
      ^BOOL(NSString *bid, NSString *expected, NSDictionary *info) {
        (void)bid; (void)expected; (void)info;
        return YES;
      });
  assert([[NSString stringWithContentsOfFile:at(sileoInstalled, @"Sileo")
                                    encoding:NSUTF8StringEncoding
                                       error:nil] isEqualToString:@"sileo-bin-v1"]);

  // 3. Missing giveMeRoot source during Sileo upgrade aborts staging and preserves v1.
  syncJailbreakApps(
      jbApps, tracking, at(root, @"libexec/missing-client"), lookup,
      ^enum AdhocSignResult(NSString *binPath, NSMutableDictionary<NSString *, id> *cache) {
        (void)binPath; (void)cache;
        return ADHOC_SIGN_SIGNED;
      },
      ^BOOL(NSString *bid, NSString *expected, BOOL required, NSDictionary *info) {
        (void)bid; (void)expected; (void)required; (void)info;
        return YES;
      },
      ^BOOL(NSString *bid, NSString *expected, NSDictionary *info) {
        (void)bid; (void)expected; (void)info;
        return YES;
      });
  assert([[NSString stringWithContentsOfFile:at(sileoInstalled, @"Sileo")
                                    encoding:NSUTF8StringEncoding
                                       error:nil] isEqualToString:@"sileo-bin-v1"]);

  // A failed first rename leaves the working application at the destination.
  failBackup = YES;
  syncJailbreakApps(jbApps, tracking, pkgClient, lookup,
      ^enum AdhocSignResult(NSString *path, NSMutableDictionary<NSString *, id> *cache) {
        (void)path; (void)cache;
        return ADHOC_SIGN_SIGNED;
      }, nil, nil);
  assert(!failBackup);
  assert([[NSString stringWithContentsOfFile:at(sileoInstalled, @"Sileo")
                                    encoding:NSUTF8StringEncoding error:nil] isEqualToString:@"sileo-bin-v1"]);

  // 4. Registration failure rolls back to .jb-backup and re-registers v1.
  __block BOOL restoredV1 = NO;
  syncJailbreakApps(
      jbApps, tracking, pkgClient, lookup,
      ^enum AdhocSignResult(NSString *binPath, NSMutableDictionary<NSString *, id> *cache) {
        (void)binPath; (void)cache;
        return ADHOC_SIGN_SIGNED;
      },
      ^BOOL(NSString *bid, NSString *expected, BOOL required, NSDictionary *info) {
        (void)bid;
        if (required && [info[@"CFBundleVersion"] isEqualToString:@"2"]) return NO;
        if (required && [expected isEqualToString:sileoInstalled] &&
            [info[@"CFBundleVersion"] isEqualToString:@"1"]) {
          restoredV1 = YES;
          return YES;
        }
        return NO;
      },
      ^BOOL(NSString *bid, NSString *expected, NSDictionary *info) {
        (void)bid; (void)expected; (void)info;
        return YES;
      });
  assert(restoredV1);
  assert([[NSString stringWithContentsOfFile:at(sileoInstalled, @"Sileo")
                                    encoding:NSUTF8StringEncoding
                                       error:nil] isEqualToString:@"sileo-bin-v1"]);

  // 5. Failed directory enumeration (chmod 0000 on jbApps when non-root) or corrupted Info.plist
  //    must NOT uninstall an existing app whose source directory is still present (not ENOENT).
  assert([@"corrupt-not-plist" writeToFile:at(at(jbApps, @"Sileo.app"), @"Info.plist")
                                atomically:YES
                                  encoding:NSUTF8StringEncoding
                                     error:nil]);
  syncJailbreakApps(
      jbApps, tracking, pkgClient, lookup,
      ^enum AdhocSignResult(NSString *binPath, NSMutableDictionary<NSString *, id> *cache) {
        (void)binPath; (void)cache;
        return ADHOC_SIGN_SIGNED;
      },
      ^BOOL(NSString *bid, NSString *expected, BOOL required, NSDictionary *info) {
        (void)bid; (void)expected; (void)required; (void)info;
        return YES;
      },
      ^BOOL(NSString *bid, NSString *expected, NSDictionary *info) {
        (void)bid; (void)expected; (void)info;
        return YES;
      });
  assert(realDirectory(sileoInstalled));
  if (geteuid() != 0) {
    chmod(jbApps.fileSystemRepresentation, 0000);
    syncJailbreakApps(jbApps, tracking, pkgClient, lookup, nil, nil, nil);
    chmod(jbApps.fileSystemRepresentation, 0755);
    assert(realDirectory(sileoInstalled));
  }

  // 6. Genuine ENOENT removal unregisters and deletes the container bundle copy.
  assert([fm removeItemAtPath:at(jbApps, @"Sileo.app") error:nil]);
  syncJailbreakApps(
      jbApps, tracking, pkgClient, lookup, nil,
      ^BOOL(NSString *bid, NSString *expected, BOOL required, NSDictionary *info) {
        (void)info;
        assert([bid isEqualToString:@"org.coolstar.SileoStore"] && !expected && !required);
        [registered removeObject:bid];
        return YES;
      },
      nil);
  assert(absent(sileoInstalled));
  assert(![registered containsObject:@"org.coolstar.SileoStore"]);
  assert(!tryIPA(NO));
  NSString *published = at(sileoInstalled.stringByDeletingLastPathComponent, @"New.app");
  writeBundle(at(jbApps, @"Sileo.app"), ident, @"Sileo", @"1", @"old-package");
  syncJailbreakApps(jbApps, tracking, pkgClient, lookup, nil, restore, present);
  assert(absent(sileoInstalled) && !installDictionary(tracking)[ident]);
  assert([installDictionary(at(published, @"Info.plist"))[@"CFBundleVersion"] isEqual:@"42"]);
  assert([fm removeItemAtPath:root error:nil]);
}

int main(void) {
  @autoreleasepool {
    NSString *root = at(NSTemporaryDirectory(),NSUUID.UUID.UUIDString);
    NSString *drop = at(root,@"drop"), *claim = at(root,@"claim");
    makeDir(at(drop,@"Payload"));
    assert(markInstall(drop,@".install.plist") && markInstall(drop,@".committed"));
    assert(claimInstall(drop,claim) && absent(drop) && realDirectory(at(claim,@"input/Payload")));
    assert(absent(at(claim,@".install.plist")) && absent(at(claim,@".committed")));
    makeDir(drop);
    assert(!claimInstall(drop,claim) && realDirectory(drop));
    assert([NSFileManager.defaultManager removeItemAtPath:root error:nil]);
    for (int i=0;i<=9;i++) { exercise(i,NO); exercise(i,YES); }
    assert(!appName(@"../escape.app") && !appName(@"/foo.app") && !appName(@".app"));
    exerciseJBSync();
    puts("20 install cases, JB app sync rollback/scan checks, plus isolated inbox state passed");
    puts("done");
  }
  return 0;
}
