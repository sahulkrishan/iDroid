// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.File;
import java.io.FileNotFoundException;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.nio.file.StandardOpenOption;
import java.nio.file.attribute.FileTime;
import java.nio.file.attribute.PosixFilePermission;
import java.util.ArrayList;
import java.util.Comparator;
import java.util.EnumSet;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.Callable;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.Future;
import java.util.stream.Stream;

public final class IosFileTreeTest {
    private static final String LOCAL_STORAGE = "group.com.apple.FileProvider.LocalStorage";
    private static final String OTHER_SAME_LEN_STORAGE = "group.com.apple.FileProvider.OtherStorage";
    private static final String METADATA = ".com.apple.mobile_container_manager.metadata.plist";

    private static void check(boolean ok, String msg) {
        if (!ok) throw new AssertionError(msg);
    }

    private static void writeText(Path path, String text) throws IOException {
        Files.createDirectories(path.getParent());
        Files.write(path, text.getBytes(StandardCharsets.UTF_8));
    }

    private static String readText(Path path) throws IOException {
        return new String(Files.readAllBytes(path), StandardCharsets.UTF_8);
    }

    private static Set<String> names(List<File> files) {
        Set<String> out = new HashSet<>();
        for (File f : files) out.add(f.getName());
        return out;
    }

    private static void copyViaListing(File srcBase, String rel, String docId, File dstDir) throws IOException {
        check(dstDir.isDirectory() || dstDir.mkdirs(), "create dst " + dstDir);
        for (File child : IosFileTree.listChildren(srcBase, rel, docId)) {
            String childRel = rel.isEmpty() ? child.getName() : rel + "/" + child.getName();
            String childId = docId.endsWith(":") ? docId + child.getName() : docId + "/" + child.getName();
            File dstChild = new File(dstDir, child.getName());
            if (child.isDirectory()) {
                copyViaListing(srcBase, childRel, childId, dstChild);
            } else {
                Files.copy(child.toPath(), dstChild.toPath());
            }
        }
    }

    private static void deleteTree(Path root) throws IOException {
        if (!Files.exists(root, LinkOption.NOFOLLOW_LINKS)) return;
        try (Stream<Path> paths = Files.walk(root)) {
            for (Path p : paths.sorted(Comparator.reverseOrder()).toArray(Path[]::new)) {
                Files.deleteIfExists(p);
            }
        }
    }

    private static Path makeGroup(Path mobileDir, String uuid, String groupId) throws IOException {
        Path group = mobileDir.resolve("Containers/Shared/AppGroup").resolve(uuid);
        Path storage = group.resolve("File Provider Storage");
        Files.createDirectories(storage);
        if (groupId != null) {
            Files.write(group.resolve(METADATA), ("bplist00" + groupId).getBytes(StandardCharsets.ISO_8859_1));
        }
        return storage;
    }

    private static Map<String, Object> readUnixAttrs(Path p) {
        try {
            return Files.readAttributes(p, "unix:dev,ino,size,lastModifiedTime,ctime", LinkOption.NOFOLLOW_LINKS);
        } catch (IOException | UnsupportedOperationException e) {
            return null;
        }
    }

    private static void waitForCtimeTick(Path dir, Path target) throws IOException, InterruptedException {
        Map<String, Object> before = readUnixAttrs(target);
        if (before == null) return;
        FileTime beforeCtime = (FileTime) before.get("ctime");
        Path probe = dir.resolve(".ctime-probe");
        long deadline = System.nanoTime() + 1_500_000_000L;
        try {
            while (System.nanoTime() < deadline) {
                Files.write(probe, new byte[] {1});
                Map<String, Object> now = readUnixAttrs(probe);
                if (now != null && !beforeCtime.equals(now.get("ctime"))) return;
                Thread.sleep(5);
            }
        } finally {
            Files.deleteIfExists(probe);
        }
    }

    private static void testLocalStorageMetadataReplacement(Path tmp) throws Exception {
        Path mobile = tmp.resolve("homeReplace/root/private/var/mobile");
        Path storageA = makeGroup(mobile, "REPL-A", LOCAL_STORAGE);
        Path metaA = storageA.getParent().resolve(METADATA);
        check(storageA.toFile().equals(IosFileTree.localStorage(mobile.toFile())), "should find REPL-A");

        // Replacing metadata with a directory invalidates cache cleanly.
        Files.delete(metaA);
        Files.createDirectory(metaA);
        check(IosFileTree.localStorage(mobile.toFile()) == null,
                "metadata replaced by directory must invalidate cache");

        if (readUnixAttrs(storageA) == null) return;  // dev/ino/ctime checks apply on Unix filesystems

        check(LOCAL_STORAGE.length() == OTHER_SAME_LEN_STORAGE.length(),
                "replacement group identifier must match byte length");
        Path mobileUnix = tmp.resolve("homeReplaceUnix/root/private/var/mobile");
        byte[] otherPlist = ("bplist00" + OTHER_SAME_LEN_STORAGE).getBytes(StandardCharsets.ISO_8859_1);
        long fixedMtime = ((System.currentTimeMillis() / 1000L) - 60L) * 1000L;

        // Atomic replacement with same length and preserved mtime invalidates via dev/ino.
        Path uStorageA = makeGroup(mobileUnix, "REPL-A", LOCAL_STORAGE);
        Path uMetaA = uStorageA.getParent().resolve(METADATA);
        check(uMetaA.toFile().setLastModified(fixedMtime), "set initial mtime on REPL-A");
        Map<String, Object> beforeA = readUnixAttrs(uMetaA);
        check(uStorageA.toFile().equals(IosFileTree.localStorage(mobileUnix.toFile())), "should find Unix REPL-A");

        Path uStorageB = makeGroup(mobileUnix, "REPL-B", LOCAL_STORAGE);
        Path uMetaB = uStorageB.getParent().resolve(METADATA);
        check(uMetaB.toFile().setLastModified(fixedMtime), "set initial mtime on REPL-B");

        Path tmpMeta = uStorageA.getParent().resolve(METADATA + ".tmp");
        Files.write(tmpMeta, otherPlist);
        check(tmpMeta.toFile().setLastModified(fixedMtime), "preserve mtime on replacement plist");
        Files.move(tmpMeta, uMetaA, StandardCopyOption.REPLACE_EXISTING);

        Map<String, Object> afterA = readUnixAttrs(uMetaA);
        check(beforeA.get("size").equals(afterA.get("size")), "atomic replacement keeps byte length");
        check(beforeA.get("lastModifiedTime").equals(afterA.get("lastModifiedTime")),
                "atomic replacement preserves mtime");
        check(!beforeA.get("ino").equals(afterA.get("ino")), "atomic replacement changes inode");
        check(uStorageB.toFile().equals(IosFileTree.localStorage(mobileUnix.toFile())),
                "atomic same-length preserved-mtime replacement must invalidate cache and switch to REPL-B");

        // In-place overwrite keeping inode, length and mtime invalidates via ctime.
        Map<String, Object> beforeB = readUnixAttrs(uMetaB);
        waitForCtimeTick(uStorageB.getParent(), uMetaB);
        Files.write(uMetaB, otherPlist, StandardOpenOption.WRITE, StandardOpenOption.TRUNCATE_EXISTING);
        check(uMetaB.toFile().setLastModified(fixedMtime), "preserve mtime after in-place overwrite");

        Map<String, Object> afterB = readUnixAttrs(uMetaB);
        check(beforeB.get("size").equals(afterB.get("size")), "in-place overwrite keeps byte length");
        check(beforeB.get("lastModifiedTime").equals(afterB.get("lastModifiedTime")),
                "in-place overwrite preserves mtime");
        check(beforeB.get("ino").equals(afterB.get("ino")), "in-place overwrite keeps inode");
        check(!beforeB.get("ctime").equals(afterB.get("ctime")), "in-place overwrite advances ctime");
        check(IosFileTree.localStorage(mobileUnix.toFile()) == null,
                "in-place same-length preserved-mtime overwrite must invalidate cache");
    }

    private static void testMovedComponentSymlinkInvalidates(
            Path tmp, Path outside, String label, int depthFromMobile) throws Exception {
        Path mobile = tmp.resolve("swap-" + label + "/root/private/var/mobile");
        Path storage = makeGroup(mobile, "GOOD-1", LOCAL_STORAGE);
        check(storage.toFile().equals(IosFileTree.localStorage(mobile.toFile())),
                label + ": initial lookup cached");

        // Walk down from mobileDir: 0=Containers, 1=Shared, 2=AppGroup, 3=GOOD-1, 4=File Provider Storage, 5=metadata.
        Path[] chain = {
                mobile.resolve("Containers"),
                mobile.resolve("Containers/Shared"),
                mobile.resolve("Containers/Shared/AppGroup"),
                mobile.resolve("Containers/Shared/AppGroup/GOOD-1"),
                storage,
                storage.getParent().resolve(METADATA)
        };
        Path target = chain[depthFromMobile];
        Path moved = outside.resolve("moved-" + label);
        Files.move(target, moved);
        Files.createSymbolicLink(target, moved);
        check(IosFileTree.localStorage(mobile.toFile()) == null,
                label + ": moving cached component outside and symlinking back must be rejected");
    }

    private static void testMacDownloads(Path tmp) throws Exception {
        Path home = tmp.resolve("mac");
        Path root = home.resolve("root");
        Path downloads = root.resolve("Users/darwin/Downloads");
        check(IosFileTree.macDownloads(tmp.toFile(), home.toFile()) == null, "missing Downloads");
        Files.createDirectories(downloads);
        check(downloads.toFile().equals(IosFileTree.macDownloads(tmp.toFile(), home.toFile())), "Mac Downloads");
        Files.delete(downloads);
        check(IosFileTree.macDownloads(tmp.toFile(), home.toFile()) == null, "removed Downloads");
        Files.createSymbolicLink(downloads, root);
        check(IosFileTree.macDownloads(tmp.toFile(), home.toFile()) == null, "redirected Downloads");
        Files.delete(downloads);
        Files.delete(downloads.getParent());
        Files.createDirectories(root.resolve("private/Downloads"));
        Files.createSymbolicLink(downloads.getParent(), root.resolve("private"));
        check(IosFileTree.macDownloads(tmp.toFile(), home.toFile()) == null, "redirected home");
    }

    private static void testLocalStorage() throws Exception {
        Path tmp = Files.createTempDirectory("ios-local-storage-test");
        try {
            Path phoneMobileA = tmp.resolve("homeA/root/private/var/mobile");
            Path padMobileA = tmp.resolve("homeA/pad/root/private/var/mobile");
            Path phoneMobileB = tmp.resolve("homeB/root/private/var/mobile");
            Path outside = tmp.resolve("outside");
            Files.createDirectories(outside);

            // 1. Missing AppGroup or unrelated group returns null without caching the miss.
            check(IosFileTree.localStorage(null) == null, "null mobileDir");
            check(IosFileTree.localStorage(phoneMobileA.toFile()) == null, "absent storage should be null");
            makeGroup(phoneMobileA, "OTHER-1", "group.com.apple.other");
            check(IosFileTree.localStorage(phoneMobileA.toFile()) == null, "unrelated group ignored");

            // 2. Discovery caches UUID-1; cache hit does not list AppGroup.
            Path storage1 = makeGroup(phoneMobileA, "UUID-1", LOCAL_STORAGE);
            check(storage1.toFile().equals(IosFileTree.localStorage(phoneMobileA.toFile())), "find UUID-1");
            check(storage1.toFile().equals(IosFileTree.localStorage(phoneMobileA.toFile())), "cache hit UUID-1");

            Path appGroupsA = phoneMobileA.resolve("Containers/Shared/AppGroup");
            if (Files.getFileStore(appGroupsA).supportsFileAttributeView("posix")) {
                Set<PosixFilePermission> originalPerms = Files.getPosixFilePermissions(appGroupsA);
                try {
                    // Traverse-only (+x, no +r): listFiles() fails, while lstat of cached paths succeeds.
                    Files.setPosixFilePermissions(appGroupsA, EnumSet.of(PosixFilePermission.OWNER_EXECUTE));
                    if (appGroupsA.toFile().listFiles() == null) {
                        check(storage1.toFile().equals(IosFileTree.localStorage(phoneMobileA.toFile())),
                                "cache hit must not rescan AppGroup");
                        Files.delete(storage1.getParent().resolve(METADATA));
                        check(IosFileTree.localStorage(phoneMobileA.toFile()) == null,
                                "invalidated cache must fall back to scanning AppGroup");
                    }
                } finally {
                    Files.setPosixFilePermissions(appGroupsA, originalPerms);
                }
            }

            // 3. Metadata deletion invalidates cache and rediscovers UUID-2.
            Path storage2 = makeGroup(phoneMobileA, "UUID-2", LOCAL_STORAGE);
            Files.deleteIfExists(storage1.getParent().resolve(METADATA));
            check(storage2.toFile().equals(IosFileTree.localStorage(phoneMobileA.toFile())),
                    "deleting metadata invalidates cache and finds UUID-2");

            // 4. Metadata replacement (directory, atomic same-length/mtime, in-place ctime).
            testLocalStorageMetadataReplacement(tmp);

            // 5. Deleting cached storage directory invalidates cache and rediscovers UUID-2B.
            Path storage2b = makeGroup(phoneMobileA, "UUID-2B", LOCAL_STORAGE);
            deleteTree(storage2);
            check(storage2b.toFile().equals(IosFileTree.localStorage(phoneMobileA.toFile())),
                    "deleted cached dir triggers rescan to UUID-2B");
            deleteTree(storage2b);
            check(IosFileTree.localStorage(phoneMobileA.toFile()) == null, "removed storage returns null");
            Path storage3 = makeGroup(phoneMobileA, "UUID-3", LOCAL_STORAGE);
            check(storage3.toFile().equals(IosFileTree.localStorage(phoneMobileA.toFile())), "new storage UUID-3");

            // 6. Independent cache entries per mobileDir.
            Path padStorageA = makeGroup(padMobileA, "PAD-1", LOCAL_STORAGE);
            Path phoneStorageB = makeGroup(phoneMobileB, "PHONE-B-1", LOCAL_STORAGE);
            check(padStorageA.toFile().equals(IosFileTree.localStorage(padMobileA.toFile())), "PAD under homeA");
            check(phoneStorageB.toFile().equals(IosFileTree.localStorage(phoneMobileB.toFile())), "PHONE under homeB");
            check(storage3.toFile().equals(IosFileTree.localStorage(phoneMobileA.toFile())), "PHONE under homeA");

            // 7. Cold-scan escaping symlinks (storage, metadata, AppGroup) are rejected.
            Path outsideStorage = outside.resolve("escaped-storage");
            Files.createDirectories(outsideStorage);
            Path symMobile = tmp.resolve("homeSym/root/private/var/mobile");
            Path escapeGroup = symMobile.resolve("Containers/Shared/AppGroup/ESCAPE-1");
            Files.createDirectories(escapeGroup);
            Files.write(escapeGroup.resolve(METADATA),
                    ("bplist00" + LOCAL_STORAGE).getBytes(StandardCharsets.ISO_8859_1));
            Files.createSymbolicLink(escapeGroup.resolve("File Provider Storage"), outsideStorage);
            check(IosFileTree.localStorage(symMobile.toFile()) == null, "escaping storage symlink rejected");

            Path outsideMeta = outside.resolve("outside-meta.plist");
            Files.write(outsideMeta, ("bplist00" + LOCAL_STORAGE).getBytes(StandardCharsets.ISO_8859_1));
            Path metaGroup = symMobile.resolve("Containers/Shared/AppGroup/ESCAPE-META");
            Files.createDirectories(metaGroup.resolve("File Provider Storage"));
            Files.createSymbolicLink(metaGroup.resolve(METADATA), outsideMeta);
            check(IosFileTree.localStorage(symMobile.toFile()) == null, "escaping metadata symlink rejected");

            Path outsideAppGroup = outside.resolve("outside-appgroup");
            Path outsideUuid = outsideAppGroup.resolve("OUT-1");
            Files.createDirectories(outsideUuid.resolve("File Provider Storage"));
            Files.write(outsideUuid.resolve(METADATA),
                    ("bplist00" + LOCAL_STORAGE).getBytes(StandardCharsets.ISO_8859_1));
            Path symMobile2 = tmp.resolve("homeSym2/root/private/var/mobile");
            Path sharedDir2 = symMobile2.resolve("Containers/Shared");
            Files.createDirectories(sharedDir2);
            Files.createSymbolicLink(sharedDir2.resolve("AppGroup"), outsideAppGroup);
            check(IosFileTree.localStorage(symMobile2.toFile()) == null, "escaping AppGroup symlink rejected");

            // 8. Post-cache symlink swaps at every component below mobileDir (even preserving inode).
            testMovedComponentSymlinkInvalidates(tmp, outside, "containers", 0);
            testMovedComponentSymlinkInvalidates(tmp, outside, "shared", 1);
            testMovedComponentSymlinkInvalidates(tmp, outside, "appgroup", 2);
            testMovedComponentSymlinkInvalidates(tmp, outside, "group", 3);
            testMovedComponentSymlinkInvalidates(tmp, outside, "storage", 4);
            testMovedComponentSymlinkInvalidates(tmp, outside, "metadata", 5);

            // In-root symlink is allowed on scan but never pinned if later repointed outside.
            Path inRootMobile = tmp.resolve("homeInRoot/root/private/var/mobile");
            Path inRootTarget = inRootMobile.resolve("Containers/Shared/AppGroup/REAL-TARGET");
            Files.createDirectories(inRootTarget);
            Path inRootGroup = inRootMobile.resolve("Containers/Shared/AppGroup/LINK-GROUP");
            Files.createDirectories(inRootGroup);
            Files.write(inRootGroup.resolve(METADATA),
                    ("bplist00" + LOCAL_STORAGE).getBytes(StandardCharsets.ISO_8859_1));
            Path inRootLink = inRootGroup.resolve("File Provider Storage");
            Files.createSymbolicLink(inRootLink, inRootTarget);
            check(inRootLink.toFile().equals(IosFileTree.localStorage(inRootMobile.toFile())),
                    "in-root storage symlink allowed");
            Files.delete(inRootLink);
            Files.createSymbolicLink(inRootLink, outsideStorage);
            check(IosFileTree.localStorage(inRootMobile.toFile()) == null,
                    "repointed in-root storage symlink must be rejected");

            // 9. Concurrent lookups across mobile dirs do not throw or return wrong entries.
            ExecutorService pool = Executors.newFixedThreadPool(4);
            try {
                List<Callable<File>> tasks = new ArrayList<>();
                for (int i = 0; i < 32; i++) {
                    final int idx = i;
                    tasks.add(() -> IosFileTree.localStorage(
                            (idx & 1) == 0 ? phoneMobileA.toFile() : padMobileA.toFile()));
                }
                List<Future<File>> futures = pool.invokeAll(tasks);
                for (int i = 0; i < futures.size(); i++) {
                    File expected = (i & 1) == 0 ? storage3.toFile() : padStorageA.toFile();
                    check(expected.equals(futures.get(i).get()), "concurrent lookup mismatch at " + i);
                }
            } finally {
                pool.shutdownNow();
            }
        } finally {
            deleteTree(tmp);
        }
    }

    public static void main(String[] args) throws Exception {
        Path tmp = Files.createTempDirectory("ios-file-tree-test");
        try {
            Path root = tmp.resolve("storage");
            Path outside = tmp.resolve("outside");
            Files.createDirectories(root);
            Files.createDirectories(outside);

            Path outsideSecret = outside.resolve("secret.txt");
            writeText(outsideSecret, "do-not-delete");

            // 1. Root-level iOS bookkeeping entries are hidden, while user dotfiles at root are exposed.
            Files.createDirectories(root.resolve(".Trash"));
            Files.createDirectories(root.resolve(".Trashes"));
            Files.createDirectories(root.resolve(".TemporaryItems"));
            Files.createDirectories(root.resolve(".fseventsd"));
            Files.createDirectories(root.resolve(".Spotlight-V100"));
            Files.createDirectories(root.resolve(".DocumentRevisions-V100"));
            writeText(root.resolve(".env"), "ROOT_ENV=1");
            writeText(root.resolve("notes.txt"), "hello");
            Files.createSymbolicLink(root.resolve("escape-root"), outsideSecret);
            Files.createSymbolicLink(root.resolve("inside-link"), root.resolve("notes.txt"));

            for (String alias : new String[]{".", "/", "notes/..", "sub/../.", "dir//name"}) {
                try {
                    IosFileTree.inside(root.toFile(), alias, "mac.downloads:" + alias);
                    throw new AssertionError("accepted alias " + alias);
                } catch (FileNotFoundException expected) { }
            }

            Set<String> rootNames = names(IosFileTree.listChildren(root.toFile(), "", "phone.files:"));
            check(!rootNames.contains(".Trash"), ".Trash hidden at root");
            check(!rootNames.contains(".Trashes"), ".Trashes hidden at root");
            check(!rootNames.contains(".TemporaryItems"), ".TemporaryItems hidden at root");
            check(!rootNames.contains(".fseventsd"), ".fseventsd hidden at root");
            check(!rootNames.contains(".Spotlight-V100"), ".Spotlight-V100 hidden at root");
            check(!rootNames.contains(".DocumentRevisions-V100"), ".DocumentRevisions-V100 hidden at root");
            check(!rootNames.contains("escape-root"), "escaping symlink hidden at root");
            check(rootNames.contains(".env"), "root user dotfile exposed");
            check(rootNames.contains("notes.txt"), "regular root file exposed");
            check(rootNames.contains("inside-link"), "in-root symlink exposed");

            // 2. Root confinement rejects traversal and escaping links.
            boolean rejectedTraversal = false;
            try {
                IosFileTree.inside(root.toFile(), "../outside/secret.txt", "phone.files:../outside/secret.txt");
            } catch (FileNotFoundException expected) {
                rejectedTraversal = true;
            }
            check(rejectedTraversal, "path traversal must be rejected");

            boolean rejectedLink = false;
            try {
                IosFileTree.inside(root.toFile(), "escape-root", "phone.files:escape-root");
            } catch (FileNotFoundException expected) {
                rejectedLink = true;
            }
            check(rejectedLink, "escaping symlink must be rejected");

            // 3. Cross-provider folder move (recursive listChildren copy + delete) preserves all nested dotfiles.
            Path project = root.resolve("vault");
            writeText(project.resolve("README.md"), "# Vault");
            writeText(project.resolve(".env"), "TOKEN=abc");
            writeText(project.resolve(".git/HEAD"), "ref: refs/heads/main\n");
            writeText(project.resolve(".git/config"), "[core]\n\tbare = false\n");
            writeText(project.resolve(".obsidian/app.json"), "{\"theme\":\"moonstone\"}");
            writeText(project.resolve(".obsidian/plugins/demo/.hidden"), "plugin-state");
            writeText(project.resolve(".Trash/keep.txt"), "nested-user-folder");
            Files.createSymbolicLink(project.resolve("escape-sub"), outsideSecret);

            Set<String> projectNames = names(IosFileTree.listChildren(root.toFile(), "vault", "phone.files:vault"));
            check(projectNames.contains("README.md"), "README.md listed");
            check(projectNames.contains(".env"), "nested .env listed");
            check(projectNames.contains(".git"), "nested .git listed");
            check(projectNames.contains(".obsidian"), "nested .obsidian listed");
            check(projectNames.contains(".Trash"), "nested .Trash inside user dir listed");
            check(!projectNames.contains("escape-sub"), "escaping symlink inside subdir omitted");

            Path movedDst = tmp.resolve("moved-vault");
            copyViaListing(root.toFile(), "vault", "phone.files:vault", movedDst.toFile());
            check(IosFileTree.delete(project.toFile()), "source project deleted");
            check(!Files.exists(project), "source project gone");

            check("# Vault".equals(readText(movedDst.resolve("README.md"))), "README.md preserved");
            check("TOKEN=abc".equals(readText(movedDst.resolve(".env"))), ".env preserved");
            check("ref: refs/heads/main\n".equals(readText(movedDst.resolve(".git/HEAD"))), ".git/HEAD preserved");
            check("[core]\n\tbare = false\n".equals(readText(movedDst.resolve(".git/config"))), ".git/config preserved");
            check("{\"theme\":\"moonstone\"}".equals(readText(movedDst.resolve(".obsidian/app.json"))),
                    ".obsidian/app.json preserved");
            check("plugin-state".equals(readText(movedDst.resolve(".obsidian/plugins/demo/.hidden"))),
                    "deep nested dotfile preserved");
            check("nested-user-folder".equals(readText(movedDst.resolve(".Trash/keep.txt"))),
                    "nested .Trash preserved");
            check(!Files.exists(movedDst.resolve("escape-sub")), "escaping symlink not copied");
            check("do-not-delete".equals(readText(outsideSecret)), "outside symlink target untouched");

            testLocalStorage();
            testMacDownloads(tmp);

            System.out.println("IosFileTreeTest passed: root bookkeeping, user dotfiles, confinement, folder move, localStorage");
        } finally {
            deleteTree(tmp);
        }
    }
}
