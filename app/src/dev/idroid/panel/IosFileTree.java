// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileNotFoundException;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.Path;
import java.nio.file.attribute.BasicFileAttributes;
import java.nio.file.attribute.FileTime;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;

/**
 * Path confinement, local-storage discovery, child enumeration and symlink-safe deletion for
 * {@link IosFiles}.
 *
 * Kept free of Android framework imports so host JVM tests can verify root confinement,
 * local-storage caching and cross-provider directory moves directly.
 */
final class IosFileTree {
    private static final String LOCAL_STORAGE = "group.com.apple.FileProvider.LocalStorage";
    private static final String METADATA = ".com.apple.mobile_container_manager.metadata.plist";
    private static final String UNIX_META_ATTRS = "unix:dev,ino,size,lastModifiedTime,ctime,isRegularFile";

    private static final class MetaStamp {
        final long dev;
        final long ino;
        final long size;
        final FileTime mtime;
        final FileTime ctime;

        MetaStamp(long dev, long ino, long size, FileTime mtime, FileTime ctime) {
            this.dev = dev;
            this.ino = ino;
            this.size = size;
            this.mtime = mtime;
            this.ctime = ctime;
        }

        boolean matches(MetaStamp other) {
            return other != null
                    && dev == other.dev
                    && ino == other.ino
                    && size == other.size
                    && Objects.equals(mtime, other.mtime)
                    && Objects.equals(ctime, other.ctime);
        }
    }

    private static final class CachedStorage {
        final File storage;
        final Path storagePath;
        final Object storageKey;
        final Path metaPath;
        final MetaStamp metaStamp;
        final Path[] realDirs;  // Containers, Shared, AppGroup, <group>

        CachedStorage(File storage, Path storagePath, Object storageKey,
                Path metaPath, MetaStamp metaStamp, Path[] realDirs) {
            this.storage = storage;
            this.storagePath = storagePath;
            this.storageKey = storageKey;
            this.metaPath = metaPath;
            this.metaStamp = metaStamp;
            this.realDirs = realDirs;
        }

        boolean valid() {
            // Confirm each component below mobileDir is still a real (non-symlink) entry via
            // lstat so cache hits skip realpath without allowing a swapped symlink to escape.
            if (!allRealDirs(realDirs)) return false;
            try {
                BasicFileAttributes st = Files.readAttributes(
                        storagePath, BasicFileAttributes.class, LinkOption.NOFOLLOW_LINKS);
                if (!st.isDirectory()) return false;
                if (storageKey != null && !storageKey.equals(st.fileKey())) return false;
            } catch (IOException e) {
                return false;
            }
            return metaStamp.matches(readMetaStamp(metaPath));
        }
    }

    // Cached per mobileDir so SendToAndroid's 3 s poll does not rescan AppGroup or re-read
    // metadata plists while the container directory chain and metadata stay intact.
    private static final ConcurrentHashMap<String, CachedStorage> LOCAL_STORAGE_CACHE = new ConcurrentHashMap<>();
    // Only iOS root-level bookkeeping entries are hidden (a root cannot be moved or deleted).
    // Every entry inside a user directory, including dotfiles such as .git or .obsidian, is
    // enumerated so a cross-provider move (copy listed children, then deleteDocument) never
    // silently discards hidden user data.
    private static final Set<String> ROOT_BOOKKEEPING = Collections.unmodifiableSet(new HashSet<>(Arrays.asList(
            ".Trash",
            ".Trashes",
            ".TemporaryItems",
            ".fseventsd",
            ".Spotlight-V100",
            ".DocumentRevisions-V100"
    )));

    private IosFileTree() { }

    static boolean isHiddenBookkeeping(String name, boolean atRoot) {
        return atRoot && ROOT_BOOKKEEPING.contains(name);
    }

    // fwprep creates Downloads on install and repair. A link anywhere in its
    // ancestry must not expose another part of the guest as a provider root.
    static File macDownloads(File files, File home) {
        File dir = new File(home, "root/Users/darwin/Downloads");
        for (File path = dir; !files.equals(path); path = path.getParentFile())
            if (path == null || !Files.isDirectory(path.toPath(), LinkOption.NOFOLLOW_LINKS)) return null;
        return dir;
    }

    /** The Files app's File Provider Storage folder inside mobileDir, or null until created. */
    static File localStorage(File mobileDir) {
        if (mobileDir == null) return null;
        String key = mobileDir.getPath();
        CachedStorage cached = LOCAL_STORAGE_CACHE.get(key);
        if (cached != null) {
            if (cached.valid()) return cached.storage;
            LOCAL_STORAGE_CACHE.remove(key, cached);
        }
        return scanLocalStorage(key, mobileDir);
    }

    private static MetaStamp readMetaStamp(Path meta) {
        try {
            Map<String, Object> attrs = Files.readAttributes(meta, UNIX_META_ATTRS, LinkOption.NOFOLLOW_LINKS);
            if (!Boolean.TRUE.equals(attrs.get("isRegularFile"))) return null;
            Object dev = attrs.get("dev");
            Object ino = attrs.get("ino");
            Object size = attrs.get("size");
            if (!(dev instanceof Number) || !(ino instanceof Number) || !(size instanceof Number)) return null;
            return new MetaStamp(
                    ((Number) dev).longValue(),
                    ((Number) ino).longValue(),
                    ((Number) size).longValue(),
                    (FileTime) attrs.get("lastModifiedTime"),
                    (FileTime) attrs.get("ctime"));
        } catch (UnsupportedOperationException | IllegalArgumentException e) {
            // Non-Unix filesystems (e.g. local Windows test runs) have no unix attribute view.
            try {
                BasicFileAttributes attrs = Files.readAttributes(
                        meta, BasicFileAttributes.class, LinkOption.NOFOLLOW_LINKS);
                if (!attrs.isRegularFile()) return null;
                return new MetaStamp(0L, 0L, attrs.size(), attrs.lastModifiedTime(), attrs.creationTime());
            } catch (IOException io) {
                return null;
            }
        } catch (IOException e) {
            return null;
        }
    }

    private static boolean allRealDirs(Path[] dirs) {
        for (Path dir : dirs) {
            if (!Files.isDirectory(dir, LinkOption.NOFOLLOW_LINKS)) return false;
        }
        return true;
    }

    private static CachedStorage buildCached(File storage, Path metaPath, MetaStamp metaStamp, Path[] realDirs) {
        if (!allRealDirs(realDirs)) return null;
        Path storagePath = storage.toPath();
        try {
            BasicFileAttributes st = Files.readAttributes(
                    storagePath, BasicFileAttributes.class, LinkOption.NOFOLLOW_LINKS);
            if (!st.isDirectory()) return null;
            return new CachedStorage(storage, storagePath, st.fileKey(), metaPath, metaStamp, realDirs);
        } catch (IOException e) {
            return null;
        }
    }

    private static String canonicalPrefix(File dir) {
        try {
            String p = dir.getCanonicalPath();
            return p.endsWith(File.separator) ? p : p + File.separator;
        } catch (IOException e) {
            return null;
        }
    }

    private static String validAppGroupsPrefix(File mobileDir, File appGroups) {
        String mobilePrefix = canonicalPrefix(mobileDir);
        if (mobilePrefix == null) return null;
        try {
            String groupsCanon = appGroups.getCanonicalPath();
            if (!groupsCanon.startsWith(mobilePrefix)) return null;
            return groupsCanon.endsWith(File.separator) ? groupsCanon : groupsCanon + File.separator;
        } catch (IOException e) {
            return null;
        }
    }

    private static boolean staysInside(String basePrefix, File target) {
        try {
            return target.getCanonicalPath().startsWith(basePrefix);
        } catch (IOException e) {
            return false;
        }
    }

    private static File scanLocalStorage(String key, File mobileDir) {
        File containers = new File(mobileDir, "Containers");
        File shared = new File(containers, "Shared");
        File appGroups = new File(shared, "AppGroup");
        if (!appGroups.isDirectory()) return null;
        String basePrefix = validAppGroupsPrefix(mobileDir, appGroups);
        if (basePrefix == null) return null;
        File[] groups = appGroups.listFiles();
        if (groups == null) return null;
        for (File g : groups) {
            File storage = new File(g, "File Provider Storage");
            if (!storage.isDirectory() || !staysInside(basePrefix, storage)) continue;
            // The container manager's metadata names the group; a binary plist keeps the string whole.
            File meta = new File(g, METADATA);
            if (!meta.isFile() || !staysInside(basePrefix, meta)) continue;
            Path metaPath = meta.toPath();
            MetaStamp metaStamp = readMetaStamp(metaPath);
            long size;
            if (metaStamp != null) {
                size = metaStamp.size;
            } else {
                // Allow a legitimate in-root symlink (already verified by staysInside), without caching it.
                try {
                    BasicFileAttributes attrs = Files.readAttributes(metaPath, BasicFileAttributes.class);
                    if (!attrs.isRegularFile()) continue;
                    size = attrs.size();
                } catch (IOException e) {
                    continue;
                }
            }
            if (size <= 0 || size > 65536) continue;
            byte[] bytes = new byte[(int) size];
            int n = 0;
            try (FileInputStream in = new FileInputStream(meta)) {
                for (int r; n < bytes.length && (r = in.read(bytes, n, bytes.length - n)) > 0; ) n += r;
            } catch (IOException e) {
                continue;
            }
            if (!new String(bytes, 0, n, StandardCharsets.ISO_8859_1).contains(LOCAL_STORAGE)) continue;
            if (metaStamp != null) {
                CachedStorage entry = buildCached(storage, metaPath, metaStamp,
                        new Path[] { containers.toPath(), shared.toPath(), appGroups.toPath(), g.toPath() });
                if (entry != null) LOCAL_STORAGE_CACHE.put(key, entry);
            }
            return storage;
        }
        return null;
    }

    /** base/rel, if it stays inside base through links; throws otherwise. */
    static File inside(File base, String rel, String id) throws FileNotFoundException {
        // A document id must name the root only by its empty path. In particular,
        // an alias like "folder/.." must not permit deletion of the root.
        if (!rel.isEmpty()) {
            for (String part : rel.split("/", -1))
                if (part.isEmpty() || part.equals(".") || part.equals(".."))
                    throw new FileNotFoundException("invalid document path: " + id);
        }
        File f = rel.isEmpty() ? base : new File(base, rel);
        try {
            String b = base.getCanonicalPath();
            String p = f.getCanonicalPath();
            String prefix = b.endsWith(File.separator) ? b : b + File.separator;
            if (!p.equals(b) && !p.startsWith(prefix))
                throw new FileNotFoundException(id + " leaves its root");
        } catch (IOException e) {
            throw new FileNotFoundException(id + ": " + e.getMessage());
        }
        return f;
    }

    /**
     * Lists children of base/parentRel that stay inside base through links, hiding only
     * specifically identified iOS root-level bookkeeping entries at the root itself.
     */
    static List<File> listChildren(File base, String parentRel, String parentId) throws FileNotFoundException {
        File dir = inside(base, parentRel, parentId);
        String baseCanon;
        String dirCanon;
        try {
            baseCanon = base.getCanonicalPath();
            dirCanon = dir.getCanonicalPath();
        } catch (IOException e) {
            throw new FileNotFoundException(parentId + ": " + e.getMessage());
        }
        File[] children = dir.listFiles();
        if (children == null) return Collections.emptyList();
        boolean atRoot = dirCanon.equals(baseCanon);
        String basePrefix = baseCanon.endsWith(File.separator) ? baseCanon : baseCanon + File.separator;
        List<File> visible = new ArrayList<>(children.length);
        for (File f : children) {
            if (isHiddenBookkeeping(f.getName(), atRoot)) continue;
            try {
                String p = f.getCanonicalPath();
                if (!p.equals(baseCanon) && !p.startsWith(basePrefix)) continue;
            } catch (IOException e) {
                continue;
            }
            visible.add(f);
        }
        return visible;
    }

    /** f and, for a folder, everything in it; a link is removed, never followed. */
    static boolean delete(File f) {
        if (f.isDirectory() && !isLink(f)) {
            File[] all = f.listFiles();
            if (all != null) for (File c : all) delete(c);
        }
        return f.delete();
    }

    static boolean isLink(File f) {
        try {
            File p = f.getParentFile();
            File here = p == null ? f : new File(p.getCanonicalFile(), f.getName());
            return !here.getCanonicalPath().equals(here.getAbsolutePath());
        } catch (IOException e) {
            return true;
        }
    }
}
