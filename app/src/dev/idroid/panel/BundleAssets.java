// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.nio.file.attribute.PosixFilePermission;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.EnumSet;
import java.util.Enumeration;
import java.util.HashSet;
import java.util.List;
import java.util.Set;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;

/**
 * Unpacks APK bundle/asset subtrees into the guest filesystem with world-readable/executable
 * modes so non-root guest processes can traverse and read them under guest access(2) checks.
 */
final class BundleAssets {
    private BundleAssets() { }

    interface ModeSetter {
        void chmod(File f, int mode) throws IOException;
    }

    static int install(File archive, String prefix, File to, boolean executableFiles) throws IOException {
        return install(archive, prefix, to, executableFiles, BundleAssets::setPosixMode, null);
    }

    /**
     * Copies every file entry under {@code prefix} from {@code archive} into {@code to},
     * returning the number of matching file entries.
     */
    static int install(File archive, String prefix, File to, boolean executableFiles, ModeSetter chmod)
            throws IOException {
        return install(archive, prefix, to, executableFiles, chmod, null);
    }

    /** Returns a deterministic stamp file path outside the guest root for {@code prefix} and {@code to}. */
    static File stampFile(File stampDir, String prefix, File to) throws IOException {
        return new File(stampDir, sha256Hex(prefix + "\0" + to.getCanonicalPath()) + ".stamp");
    }

    private static String sha256Hex(String text) {
        try {
            byte[] digest = MessageDigest.getInstance("SHA-256").digest(text.getBytes(StandardCharsets.UTF_8));
            StringBuilder hex = new StringBuilder(digest.length * 2);
            for (byte b : digest) {
                hex.append(Character.forDigit((b >>> 4) & 0xf, 16));
                hex.append(Character.forDigit(b & 0xf, 16));
            }
            return hex.toString();
        } catch (NoSuchAlgorithmException e) {
            throw new AssertionError(e);
        }
    }

    private static final class StampedEntry {
        final File file;
        final int mode;

        StampedEntry(File file, int mode) {
            this.file = file;
            this.mode = mode;
        }
    }

    /**
     * Copies every file entry under {@code prefix} from {@code archive} into {@code to},
     * returning the number of matching file entries. When {@code stampFile} is non-null and its
     * recorded archive fingerprint, manifest checksum, and per-file metadata match the live files
     * on disk, skips opening {@code archive} and comparing file contents while still ensuring POSIX
     * modes. Note that the fingerprint detects metadata changes (length and modification time) and
     * does not guarantee byte-for-byte equality if file contents are altered while preserving both.
     */
    static int install(File archive, String prefix, File to, boolean executableFiles, ModeSetter chmod,
                       File stampFile) throws IOException {
        File root = to.getCanonicalFile();
        String rootPrefix = root.getPath() + File.separator;
        String headerPrefix = stampFile != null ? stampHeaderPrefix(archive, prefix, root, executableFiles) : null;
        if (stampFile != null) {
            int fast = tryFastSkip(stampFile, headerPrefix, to, rootPrefix, chmod);
            if (fast > 0) return fast;
        }
        int files = 0;
        Set<File> verifiedDirs = new HashSet<>();
        List<String> manifest = stampFile != null ? new ArrayList<>() : null;
        boolean canStamp = stampFile != null;
        try (ZipFile apk = new ZipFile(archive)) {
            for (Enumeration<? extends ZipEntry> all = apk.entries(); all.hasMoreElements(); ) {
                ZipEntry e = all.nextElement();
                if (e.isDirectory() || !e.getName().startsWith(prefix)) continue;
                String rel = e.getName().substring(prefix.length());
                File f = new File(to, rel);
                if (!f.getCanonicalPath().startsWith(rootPrefix)) {
                    canStamp = false;
                    continue;
                }
                files++;
                File parent = f.getParentFile();
                if (!parent.mkdirs() && !parent.isDirectory())
                    throw new IOException("cannot create bundle directory: " + parent);
                ensureDirModes(parent, to, verifiedDirs, chmod);
                byte[] bytes;
                try (InputStream in = apk.getInputStream(e)) {
                    bytes = readAll(in, e.getSize());
                }
                int mode = (executableFiles || isMachO(bytes)) ? 0755 : 0644;
                if (f.exists() && f.length() == bytes.length
                        && Arrays.equals(bytes, readAll(f, bytes.length))) {
                    chmod.chmod(f, mode);
                } else {
                    // A new file, not the old one written over: a process that has it mapped keeps its own.
                    File fresh = File.createTempFile(".bundle-", ".new", parent);
                    try {
                        try (OutputStream out = new FileOutputStream(fresh)) {
                            out.write(bytes);
                        }
                        chmod.chmod(fresh, mode);
                        if (!fresh.renameTo(f)) throw new IOException("cannot put " + f + " in place");
                    } catch (IOException | RuntimeException failure) {
                        try {
                            Files.deleteIfExists(fresh.toPath());
                        } catch (IOException cleanup) {
                            failure.addSuppressed(cleanup);
                        }
                        throw failure;
                    }
                }
                if (canStamp) {
                    if (rel.indexOf('\t') >= 0 || rel.indexOf('\n') >= 0 || rel.indexOf('\r') >= 0) {
                        canStamp = false;
                    } else {
                        manifest.add(Integer.toOctalString(mode) + "\t" + f.length() + "\t"
                                + f.lastModified() + "\t" + rel);
                    }
                }
            }
        }
        if (stampFile != null) {
            if (canStamp && files > 0) {
                writeStamp(stampFile, headerPrefix, manifest);
            } else {
                stampFile.delete();
            }
        }
        return files;
    }

    private static String stampHeaderPrefix(File archive, String prefix, File root, boolean executableFiles)
            throws IOException {
        return "v2\t" + archive.getCanonicalPath() + "\t" + archive.length() + "\t"
                + archive.lastModified() + "\t" + prefix + "\t" + root.getPath() + "\t"
                + (executableFiles ? 1 : 0) + "\t";
    }

    private static int tryFastSkip(File stampFile, String expectedHeaderPrefix, File to, String rootPrefix,
                                   ModeSetter chmod) throws IOException {
        if (!stampFile.isFile()) return 0;
        List<String> lines;
        try {
            lines = Files.readAllLines(stampFile.toPath(), StandardCharsets.UTF_8);
        } catch (IOException e) {
            return 0;
        }
        if (lines.size() < 3) return 0;
        String header = lines.get(0);
        if (!header.startsWith(expectedHeaderPrefix)) return 0;
        int expectedCount;
        try {
            expectedCount = Integer.parseInt(header.substring(expectedHeaderPrefix.length()));
        } catch (NumberFormatException e) {
            return 0;
        }
        if (expectedCount <= 0 || lines.size() != expectedCount + 2) return 0;
        StringBuilder body = new StringBuilder();
        body.append(header).append('\n');
        for (int i = 1; i <= expectedCount; i++) body.append(lines.get(i)).append('\n');
        if (!("sha256\t" + sha256Hex(body.toString())).equals(lines.get(expectedCount + 1))) return 0;

        List<StampedEntry> entries = new ArrayList<>(expectedCount);
        for (int i = 1; i <= expectedCount; i++) {
            String line = lines.get(i);
            int t1 = line.indexOf('\t');
            int t2 = t1 >= 0 ? line.indexOf('\t', t1 + 1) : -1;
            int t3 = t2 >= 0 ? line.indexOf('\t', t2 + 1) : -1;
            if (t1 <= 0 || t2 <= t1 + 1 || t3 <= t2 + 1 || t3 + 1 >= line.length()) return 0;
            int mode;
            long len;
            long mtime;
            try {
                mode = Integer.parseInt(line.substring(0, t1), 8);
                len = Long.parseLong(line.substring(t1 + 1, t2));
                mtime = Long.parseLong(line.substring(t2 + 1, t3));
            } catch (NumberFormatException e) {
                return 0;
            }
            String rel = line.substring(t3 + 1);
            File f = new File(to, rel);
            if (!f.isFile() || !f.getCanonicalPath().startsWith(rootPrefix)) return 0;
            if (f.length() != len || f.lastModified() != mtime) return 0;
            entries.add(new StampedEntry(f, mode));
        }
        Set<File> verifiedDirs = new HashSet<>();
        for (StampedEntry entry : entries) {
            ensureDirModes(entry.file.getParentFile(), to, verifiedDirs, chmod);
            chmod.chmod(entry.file, entry.mode);
        }
        return entries.size();
    }

    private static void writeStamp(File stampFile, String headerPrefix, List<String> entries) {
        File parent = stampFile.getParentFile();
        if (parent != null && !parent.mkdirs() && !parent.isDirectory()) return;
        File fresh = new File(stampFile.getPath() + ".new");
        StringBuilder body = new StringBuilder();
        body.append(headerPrefix).append(entries.size()).append('\n');
        for (String line : entries) body.append(line).append('\n');
        String full = body + "sha256\t" + sha256Hex(body.toString()) + "\n";
        try {
            try (OutputStream out = new FileOutputStream(fresh)) {
                out.write(full.getBytes(StandardCharsets.UTF_8));
            }
            Files.move(fresh.toPath(), stampFile.toPath(), StandardCopyOption.REPLACE_EXISTING);
        } catch (IOException e) {
            fresh.delete();
        }
    }

    private static void ensureDirModes(File dir, File stopAt, Set<File> verifiedDirs, ModeSetter chmod)
            throws IOException {
        for (File cur = dir; cur != null; cur = cur.getParentFile()) {
            if (verifiedDirs.add(cur)) chmod.chmod(cur, 0755);
            if (cur.equals(stopAt)) break;
        }
    }

    private static void setPosixMode(File f, int mode) throws IOException {
        Set<PosixFilePermission> perms = EnumSet.of(
                PosixFilePermission.OWNER_READ,
                PosixFilePermission.OWNER_WRITE,
                PosixFilePermission.GROUP_READ,
                PosixFilePermission.OTHERS_READ);
        if ((mode & 0111) != 0) {
            perms.add(PosixFilePermission.OWNER_EXECUTE);
            perms.add(PosixFilePermission.GROUP_EXECUTE);
            perms.add(PosixFilePermission.OTHERS_EXECUTE);
        }
        Files.setPosixFilePermissions(f.toPath(), perms);
    }

    private static boolean isMachO(byte[] b) {
        if (b.length < 4) return false;
        int m = ((b[0] & 0xff) << 24) | ((b[1] & 0xff) << 16) | ((b[2] & 0xff) << 8) | (b[3] & 0xff);
        return m == 0xFEEDFACE || m == 0xCEFAEDFE || m == 0xFEEDFACF || m == 0xCFFAEDFE
                || m == 0xCAFEBABE || m == 0xBEBAFECA;
    }

    // A stamp miss compares multi-megabyte graphics files. Read straight into the
    // result when the size is right, but never require the hint to match or reserve
    // more than 8 MiB up front. A larger or growing file takes the old slow path.
    private static byte[] readAll(InputStream in, long size) throws IOException {
        ByteArrayOutputStream all = new ByteArrayOutputStream();
        if (size >= 0 && size <= (8 << 20)) {
            byte[] bytes = new byte[(int) size];
            for (int off = 0; off < bytes.length; ) {
                int n = in.read(bytes, off, bytes.length - off);
                if (n <= 0) return Arrays.copyOf(bytes, off);
                off += n;
            }
            int extra = in.read();
            if (extra < 0) return bytes;
            all.write(bytes);
            all.write(extra);
        }
        byte[] buf = new byte[65536];
        for (int n; (n = in.read(buf)) > 0; ) all.write(buf, 0, n);
        return all.toByteArray();
    }

    private static byte[] readAll(File f, int size) throws IOException {
        try (InputStream in = new FileInputStream(f)) {
            return readAll(in, size);
        }
    }
}
