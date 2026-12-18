// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.DataInputStream;
import java.io.EOFException;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.ByteBuffer;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.Path;
import java.util.Arrays;

/** PosterBoard on 24B156 reuses even an entirely transparent snapshot across boots. */
final class PosterCache {
    private PosterCache() {}

    private static final String[] GENERATED = {"descriptors", "staticdescriptors", "configurations"};
    private static final byte[] TEXTURE = {'A', 'A', 'P', 'L', '\r', '\n', 0x1a, '\n'};
    private static final int BLOCKS = 16384; // where a texture's ASTC blocks start
    // A block of one colour, transparent black (ASTC's void extent).
    private static final long CLEAR = 0xfcfdffffffffffffL; // first eight bytes in file order; the rest are zero

    private interface Check {
        boolean of(File image) throws IOException;
    }

    // Run before launchd. Only visit the two built-in providers' generated scratch
    // caches, never their settings, user images, or links out of the guest root.
    static void refresh(File root) throws IOException {
        for (String provider : new String[]{"com.apple.MercuryPoster", "com.apple.WallpaperKit.CollectionsPoster"})
            setAside(new File(extensions(root), provider), "SnapshotCache.before-png", true, PosterCache::isTexture);
    }

    // With a GPU for everything: v0.8 took each snapshot in the P3 gamut, which came out
    // empty. Set aside the caches of every provider that hold such a picture, once each:
    // PosterBoard takes new ones as it needs them.
    static void refreshEmpty(File root) throws IOException {
        for (File provider : children(extensions(root)))
            setAside(provider, "SnapshotCache.empty", false, PosterCache::isEmpty);
    }

    private static File extensions(File root) throws IOException {
        return new File(root.getCanonicalFile(), "private/var/mobile/Library/Application Support/"
                + "PRBPosterExtensionDataStore/61/Extensions");
    }

    // As `as` and, where `again`, -2, -3 and so on: an older build can regenerate ATX after an
    // upgrade. Preserve any earlier backup.
    private static void setAside(File provider, String as, boolean again, Check check) throws IOException {
        for (String kind : GENERATED) {
            for (File item : children(new File(provider, kind))) {
                for (File version : children(new File(item, "versions"))) {
                    File scratch = new File(version, "scratch");
                    File cache = new File(scratch, "SnapshotCache.cachedb");
                    Path saved = new File(scratch, as).toPath();
                    if (!again && Files.exists(saved, LinkOption.NOFOLLOW_LINKS) || !has(cache, check)) continue;
                    for (int n = 2; Files.exists(saved, LinkOption.NOFOLLOW_LINKS); n++)
                        saved = new File(scratch, as + "-" + n).toPath();
                    Files.move(cache.toPath(), saved);
                }
            }
        }
    }

    private static File[] children(File dir) throws IOException {
        File[] files = dir.equals(dir.getCanonicalFile()) ? dir.listFiles() : null;
        return files != null ? files : new File[0];
    }

    private static boolean has(File cache, Check check) throws IOException {
        // The resource name stays Composite.atx even when the encoder wrote PNG.
        for (File bundle : children(new File(cache, "PosterSnapshotCache.bundle/SnapshotBundles"))) {
            File image = new File(bundle, "Snapshot.pks/Resources/Composite.atx");
            if (!image.equals(image.getCanonicalFile()) || !image.isFile()) continue;
            if (check.of(image)) return true;
        }
        return false;
    }

    private static boolean isTexture(File image) throws IOException {
        try (InputStream in = Files.newInputStream(image.toPath())) {
            return in.read() == 'A' && in.read() == 'A' && in.read() == 'P' && in.read() == 'L';
        }
    }

    // Whether every block of the texture is transparent black. One that shows something ends
    // the look at its first other block; zeros are the padding after the last row.
    private static boolean isEmpty(File image) throws IOException {
        try (FileInputStream file = new FileInputStream(image)) {
            long blocks = (image.length() - BLOCKS) / 16;
            if (blocks <= 0) return false;
            DataInputStream in = new DataInputStream(file);
            byte[] head = new byte[TEXTURE.length];
            in.readFully(head);
            if (!Arrays.equals(head, TEXTURE)) {
                // Preserve a short header's read failure if the file shrank after length().
                if (file.getChannel().size() < BLOCKS) throw new EOFException();
                return false;
            }
            file.getChannel().position(BLOCKS);
            // Only a clear first block can begin an empty texture, never padding.
            long first = in.readLong(), colour = in.readLong();
            if (first != CLEAR || colour != 0) return false;
            if (--blocks == 0) return true;

            // An empty texture needs a full scan. Read many blocks at a time before boot.
            byte[] chunk = new byte[8192];
            ByteBuffer data = ByteBuffer.wrap(chunk);
            while (blocks > 0) {
                int count = (int) Math.min(blocks, chunk.length / 16);
                int n = in.read(chunk, 0, count * 16);
                if (n < 0) throw new EOFException();
                for (int i = 0; i < n; i += 16) {
                    // On a short read, finish a partial block only if we get that far.
                    if (i + 16 > n) in.readFully(chunk, n, i + 16 - n);
                    long tag = data.getLong(i);
                    if (tag != CLEAR && tag != 0) return false;
                    if (data.getLong(i + 8) != 0) return false;
                    blocks--;
                }
            }
            return true;
        }
    }
}
