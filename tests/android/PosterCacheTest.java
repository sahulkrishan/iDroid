// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Comparator;
import java.util.stream.Stream;

public final class PosterCacheTest {
    private static Path cache(Path dir, String type) throws Exception {
        return cache(dir, type.getBytes("US-ASCII"));
    }

    // ASTC blocks from 16384 on, one final padding block, then an incomplete block.
    private static byte[] texture(int clear, int visible) {
        ByteBuffer b = ByteBuffer.allocate(16384 + (clear + visible + 1) * 16 + 8).order(ByteOrder.LITTLE_ENDIAN);
        b.put(new byte[]{'A', 'A', 'P', 'L', '\r', '\n', 0x1a, '\n'}).position(16384);
        for (int i = 0; i < clear + visible; i++) b.putLong(0xfffffffffffffdfcL).putLong(i < clear ? 0 : 0x1234);
        return b.array();
    }

    private static Path cache(Path dir, byte[] image) throws Exception {
        Path db = dir.resolve("id/versions/0/scratch/SnapshotCache.cachedb");
        Path resources = db.resolve("PosterSnapshotCache.bundle/SnapshotBundles/id/Snapshot.pks/Resources");
        Files.createDirectories(resources);
        Files.write(resources.resolve("Composite.atx"), image);
        return db;
    }

    public static void main(String[] args) throws Exception {
        Path root = Files.createTempDirectory("poster-cache");
        try {
            Path ext = root.resolve("private/var/mobile/Library/Application Support/"
                    + "PRBPosterExtensionDataStore/61/Extensions");
            Path mercury = ext.resolve("com.apple.MercuryPoster");
            Path gallery = cache(mercury.resolve("descriptors"), "AAPL");
            Path current = cache(mercury.resolve("configurations"), "AAPL");
            Path other = cache(ext.resolve("other/descriptors"), "AAPL");
            Path png = cache(ext.resolve("com.apple.WallpaperKit.CollectionsPoster/descriptors"), "PNG");
            Path settings = Files.createFile(current.getParent().getParent().resolve("settings"));
            Files.createSymbolicLink(mercury.resolve("descriptors/link"), ext.resolve("other/descriptors/id"));
            PosterCache.refresh(root.toFile());
            if (Files.exists(gallery) || Files.exists(current) || !Files.exists(other)
                    || !Files.exists(settings) || !Files.exists(png)) throw new AssertionError("cache scope");
            cache(mercury.resolve("descriptors"), "PNG");
            PosterCache.refresh(root.toFile());
            if (!Files.exists(gallery) || !Files.exists(gallery.resolveSibling("SnapshotCache.before-png")))
                throw new AssertionError("second boot");
            // Switching to a build that still writes ATX can recreate the cache
            // even when a previous upgrade has already made a backup.
            Path original = current.resolveSibling("SnapshotCache.before-png");
            Path marker = Files.createFile(original.resolve("original"));
            Path retry = current.resolveSibling("SnapshotCache.before-png-2");
            cache(mercury.resolve("configurations"), "AAPL-again");
            PosterCache.refresh(root.toFile());
            if (Files.exists(current) || !Files.isDirectory(retry) || !Files.exists(marker)
                    || !Files.exists(settings) || !Files.exists(other) || !Files.exists(gallery))
                throw new AssertionError("ATX regenerated after migration");
            cache(mercury.resolve("configurations"), "PNG");
            PosterCache.refresh(root.toFile());
            if (!Files.exists(current) || !Files.exists(marker) || !Files.exists(retry)
                    || Files.exists(current.resolveSibling("SnapshotCache.before-png-3")))
                throw new AssertionError("PNG remains active");

            Path photo = ext.resolve("photo");
            Path empty = cache(photo.resolve("configurations"), texture(63, 0));
            Path shown = cache(photo.resolve("descriptors"), texture(40, 23));
            // Cross a full batch after the first block, including a visible block in the next.
            Path large = cache(ext.resolve("large/descriptors"), texture(513, 0));
            Path late = cache(ext.resolve("late/descriptors"), texture(513, 1));
            Path padding = cache(ext.resolve("padding/descriptors"), texture(0, 0));
            PosterCache.refreshEmpty(root.toFile());
            if (Files.exists(large) || !Files.exists(large.resolveSibling("SnapshotCache.empty"))
                    || !Files.exists(late) || !Files.exists(padding))
                throw new AssertionError("multi-batch and padding-only snapshots");
            if (Files.exists(empty) || !Files.exists(empty.resolveSibling("SnapshotCache.empty")) || !Files.exists(shown)
                    || !Files.exists(gallery) || !Files.exists(other) || !Files.exists(png))
                throw new AssertionError("empty snapshots");
            cache(photo.resolve("configurations"), texture(63, 0));
            PosterCache.refreshEmpty(root.toFile());
            if (!Files.exists(empty)) throw new AssertionError("set aside twice");
        } finally {
            try (Stream<Path> paths = Files.walk(root)) {
                for (Path path : paths.sorted(Comparator.reverseOrder()).toArray(Path[]::new)) Files.delete(path);
            }
        }
    }
}
