// SPDX-License-Identifier: GPL-3.0-or-later

// Check an installed Mac app from the logged-in user's session. No launch or registration.
// xcrun --sdk macosx clang -arch arm64 -fobjc-arc -framework AppKit mac-app-probe.m -o mac-app-probe
#import <AppKit/AppKit.h>
#include <stdio.h>
#include <unistd.h>

static const char *path(NSURL *url) {
  return url.fileSystemRepresentation ?: "(unavailable)";
}

static BOOL sameFile(NSURL *a, NSURL *b) {
  return [a.URLByResolvingSymlinksInPath.path isEqualToString:b.URLByResolvingSymlinksInPath.path];
}

int main(int argc, const char **argv) {
  @autoreleasepool {
    if (argc > 3) {
      fprintf(stderr, "Usage: %s [app-path [previous-executable-reference]]\n", argv[0]);
      return 2;
    }
    // Resolve the old reference before looking up the bundle warms the inode cache.
    NSURL *priorPath = nil;
    if (argc > 2) {
      NSString *saved = [NSString stringWithUTF8String:argv[2]];
      NSURL *previous = saved ? [NSURL URLWithString:saved] : nil;
      if (previous.isFileReferenceURL) priorPath = previous.filePathURL;
    }
    NSString *app = argc > 1 ? [NSString stringWithUTF8String:argv[1]] : @"/Applications/Safari.app";
    NSBundle *bundle = app ? [NSBundle bundleWithPath:app] : nil;
    NSURL *executable = bundle.executableURL.URLByResolvingSymlinksInPath;
    if (!bundle.bundleIdentifier || !executable) {
      fprintf(stderr, "Missing bundle identifier or executable in %s\n", app.UTF8String ?: "(invalid path)");
      return 1;
    }
    NSWorkspace *workspace = NSWorkspace.sharedWorkspace;
    NSURL *installed = [workspace URLForApplicationWithBundleIdentifier:bundle.bundleIdentifier];
    printf("bundle=%s registered=%s\n", bundle.bundleIdentifier.UTF8String, path(installed));
    // A user may have chosen another default browser. Report the handler but don't require Safari.
    if ([bundle.bundleIdentifier isEqualToString:@"com.apple.Safari"]) {
      NSURL *web = [NSURL URLWithString:@"https://example.invalid/"];
      printf("https=%s\n", path([workspace URLForApplicationToOpenURL:web]));
    }

    // A direct lookup can succeed even when Finder can't enumerate the same directory.
    BOOL accessible = access(path(executable), X_OK) == 0;
    NSError *error = nil;
    NSArray *files = [NSFileManager.defaultManager
        contentsOfDirectoryAtURL:executable.URLByDeletingLastPathComponent
      includingPropertiesForKeys:@[NSURLFileResourceIdentifierKey, NSURLIsExecutableKey]
                         options:NSDirectoryEnumerationSkipsHiddenFiles
                           error:&error];
    BOOL listed = NO;
    for (NSURL *file in files) {
      if (sameFile(file, executable)) listed = YES;
    }
    if (error) fprintf(stderr, "enumeration: %s\n", error.description.UTF8String);
    NSURL *reference = executable.fileReferenceURL;
    BOOL resolved = sameFile(reference.filePathURL, executable);
    printf("executable=%s accessible=%d listed=%d resolved=%d\n", path(executable), accessible, listed, resolved);
    printf("reference=%s\n", reference.absoluteString.UTF8String ?: "(unavailable)");
    BOOL ok = sameFile(installed, bundle.bundleURL) && accessible && listed && resolved && !error;
    if (argc > 2) {
      BOOL match = sameFile(priorPath, executable);
      printf("previous=%d\n", match);
      ok = ok && match;
    }
    return ok ? 0 : 1;
  }
}
