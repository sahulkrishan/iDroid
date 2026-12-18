// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.util.Comparator;
import java.util.HashMap;
import java.util.Map;
import java.io.ByteArrayInputStream;
import java.io.FilterInputStream;
import java.security.MessageDigest;
import java.util.Arrays;
import java.util.List;
import java.util.concurrent.atomic.AtomicBoolean;

public final class SileoBootstrapTest {
    private static void check(boolean ok, String msg) {
        if (!ok) throw new AssertionError(msg);
    }

    private static void writeOctal(byte[] hdr, int off, int len, long val) {
        String oct = Long.toOctalString(val);
        int pad = len - 1 - oct.length();
        for (int i = 0; i < pad; i++) hdr[off + i] = '0';
        for (int i = 0; i < oct.length(); i++) hdr[off + pad + i] = (byte) oct.charAt(i);
        hdr[off + len - 1] = 0;
    }

    private static void writeTarEntry(OutputStream out, String name, int mode, byte type,
                                      String link, byte[] data) throws IOException {
        byte[] hdr = new byte[512];
        byte[] nb = name.getBytes(StandardCharsets.UTF_8);
        System.arraycopy(nb, 0, hdr, 0, Math.min(nb.length, 100));
        writeOctal(hdr, 100, 8, mode);
        writeOctal(hdr, 108, 8, 0);
        writeOctal(hdr, 116, 8, 0);
        writeOctal(hdr, 124, 12, data == null ? 0 : data.length);
        writeOctal(hdr, 136, 12, 1700000000L);
        for (int i = 148; i < 156; i++) hdr[i] = ' ';
        hdr[156] = type;
        if (link != null) {
            byte[] lb = link.getBytes(StandardCharsets.UTF_8);
            System.arraycopy(lb, 0, hdr, 157, Math.min(lb.length, 100));
        }
        System.arraycopy("ustar\0".getBytes(StandardCharsets.US_ASCII), 0, hdr, 257, 6);
        System.arraycopy("00".getBytes(StandardCharsets.US_ASCII), 0, hdr, 263, 2);
        long sum = 0;
        for (byte b : hdr) sum += (b & 0xff);
        writeOctal(hdr, 148, 7, sum);
        hdr[155] = ' ';
        out.write(hdr);
        if (data != null && data.length > 0) {
            out.write(data);
            int pad = (512 - (data.length % 512)) % 512;
            if (pad > 0) out.write(new byte[pad]);
        }
    }

    private static byte[] pax(String field) {
        String suffix = " " + field + "\n";
        int n = suffix.getBytes(StandardCharsets.UTF_8).length;
        int size = n + 1;
        while (size != n + Integer.toString(size).length()) size = n + Integer.toString(size).length();
        return (size + suffix).getBytes(StandardCharsets.UTF_8);
    }

    private static final String LONG = "资源/" + String.join("", java.util.Collections.nCopies(40, "abc"));

    private static byte[] buildSampleTar(String markerPayload) throws IOException {
        ByteArrayOutputStream raw = new ByteArrayOutputStream();
        try (OutputStream gz = raw) {
            writeTarEntry(gz, "bin/sh", 0755, (byte) '0', null, "#!/bin/sh\n".getBytes(StandardCharsets.UTF_8));
            writeTarEntry(gz, "etc/readonly.conf", 0440, (byte) '0', null, "cfg=1\n".getBytes(StandardCharsets.UTF_8));
            writeTarEntry(gz, "etc/apt/sources.list.d/sileo.sources", 0644, (byte) '0', null,
                    "Types: deb\nURIs: https://repo.chariz.com/\n".getBytes(StandardCharsets.UTF_8));
            writeTarEntry(gz, "usr/bin/bundled-tool", 0755, (byte) '0', null,
                    markerPayload.getBytes(StandardCharsets.UTF_8));
            // Deliberately lack trailing blank line before virtual package append to test repair.
            writeTarEntry(gz, "Library/dpkg/status", 0644, (byte) '0', null,
                    ("Package: launchctl\nStatus: install ok installed\nVersion: 1.0\n"
                     + "Package: dpkg\nStatus: install ok installed\nVersion: 1.22.0")
                            .getBytes(StandardCharsets.UTF_8));
            writeTarEntry(gz, "Applications/Sileo.app/Sileo", 0755, (byte) '0', null,
                    "sileo-main".getBytes(StandardCharsets.UTF_8));
            writeTarEntry(gz, "../escape.txt", 0644, (byte) '0', null,
                    "bad".getBytes(StandardCharsets.UTF_8));
            writeTarEntry(gz, "Pax", 0644, (byte) 'x', null, pax("path=" + LONG));
            writeTarEntry(gz, "short", 0644, (byte) '0', null, new byte[]{1});
            writeTarEntry(gz, "Pax", 0644, (byte) 'x', null, pax("linkpath=" + LONG));
            writeTarEntry(gz, "alias", 0777, (byte) '2', "short", null);
            gz.write(new byte[1024]);
        }
        return raw.toByteArray();
    }

    private static SileoBootstrap.Archive archive(byte[] tar) {
        return () -> new ByteArrayInputStream(tar);
    }

    private static String sha256(byte[] data) throws Exception {
        StringBuilder hex = new StringBuilder();
        for (byte b : MessageDigest.getInstance("SHA-256").digest(data)) hex.append(String.format("%02x", b & 0xff));
        return hex.toString();
    }

    /** The downloads are kept only as the files fwprep names, and are whole before `ready`. */
    private static void download(Path tmp) throws Exception {
        byte[] a = "bootstrap".getBytes(StandardCharsets.UTF_8), b = "package".getBytes(StandardCharsets.UTF_8);
        List<SileoDownload.Item> items = SileoDownload.parse(
                "a.tar.zst\t" + a.length + "\t" + sha256(a) + "\thttps://one.invalid/a\n"
                + "b.deb\t" + b.length + "\t" + sha256(b) + "\thttps://two.invalid/b\n");
        check(items.size() == 2 && items.get(1).url.equals("https://two.invalid/b"), "listing parsed");
        for (String bad : new String[] {"", "x\t1\t" + sha256(a) + "\thttp://plain.invalid/x\n",
                "../x\t1\t" + sha256(a) + "\thttps://one.invalid/x\n", "x\tmany\t" + sha256(a) + "\thttps://one.invalid/x\n"}) {
            try {
                SileoDownload.parse(bad);
                throw new AssertionError("accepted listing: " + bad);
            } catch (IOException expected) { }
        }

        File dir = SileoDownload.dir(tmp.toFile());
        AtomicBoolean cancelled = new AtomicBoolean();
        long[] last = new long[2];
        SileoDownload.Progress progress = (done, total) -> { last[0] = done; last[1] = total; };
        check(SileoDownload.archive(new File("fwprep"), dir) == null, "no archive before a download");

        // Another file under the same URL is not kept, and nothing is ready.
        try {
            SileoDownload.fetch(items, dir, url -> new ByteArrayInputStream(
                    url.endsWith("/a") ? a : "PACKAGE".getBytes(StandardCharsets.UTF_8)), progress, cancelled);
            throw new AssertionError("changed package accepted");
        } catch (IOException expected) { }
        check(new File(dir, "a.tar.zst").isFile(), "checked file kept");
        check(!new File(dir, "b.deb").exists() && !new File(dir, "b.deb.part").exists(), "changed package discarded");
        check(!SileoDownload.ready(dir), "not ready after a failed check");
        for (byte[] wrongSize : new byte[][] {"pack".getBytes(StandardCharsets.UTF_8), "package+".getBytes(StandardCharsets.UTF_8)}) {
            try {
                SileoDownload.fetch(items, dir, url -> new ByteArrayInputStream(url.endsWith("/a") ? a : wrongSize),
                        progress, cancelled);
                throw new AssertionError("wrong size accepted");
            } catch (IOException expected) { }
        }

        // What is already there and checked is not fetched again.
        int[] opened = {0};
        SileoDownload.fetch(items, dir, url -> {
            opened[0]++;
            check(url.endsWith("/b"), "only the missing file is fetched");
            return new ByteArrayInputStream(b);
        }, progress, cancelled);
        check(opened[0] == 1 && SileoDownload.ready(dir), "ready after both are checked");
        check(last[0] == a.length + b.length && last[1] == last[0], "progress reaches the total");
        check(Arrays.equals(b, SileoBootstrap.readAll(new File(dir, "b.deb"))), "package stored");

        // Downloads fwprep refused are fetched again from Settings, only the file that is wrong.
        Files.write(new File(dir, "b.deb").toPath(), "changed".getBytes(StandardCharsets.UTF_8));
        SileoDownload.reject(dir);
        check(!SileoDownload.ready(dir) && SileoDownload.archive(new File("fwprep"), dir) == null,
                "rejected downloads are not ready");
        opened[0] = 0;
        SileoDownload.fetch(items, dir, url -> {
            opened[0]++;
            check(url.endsWith("/b"), "only the changed file is fetched again");
            return new ByteArrayInputStream(b);
        }, progress, cancelled);
        check(opened[0] == 1 && SileoDownload.ready(dir), "ready again after the retry");
        check(Arrays.equals(b, SileoBootstrap.readAll(new File(dir, "b.deb"))), "changed package replaced");

        cancelled.set(true);
        check(new File(dir, "b.deb").delete(), "remove package");
        try {
            SileoDownload.fetch(items, dir, url -> new ByteArrayInputStream(b), progress, cancelled);
            throw new AssertionError("cancelled download completed");
        } catch (java.io.InterruptedIOException expected) { }
        check(!SileoDownload.ready(dir), "not ready after a cancelled download");
        SileoDownload.clear(dir);
        check(!dir.exists(), "downloads removed");
    }

    private static void deleteTree(Path root) throws IOException {
        if (!Files.exists(root, LinkOption.NOFOLLOW_LINKS)) return;
        Files.walk(root).sorted(Comparator.reverseOrder()).forEach(p -> {
            try { Files.deleteIfExists(p); } catch (IOException ignored) { }
        });
    }

    public static void main(String[] args) throws Exception {
        Path tmp = Files.createTempDirectory("sileo-bootstrap-test");
        try {
            File root = tmp.resolve("root").toFile();
            SileoBootstrap.Archive apk1 = archive(buildSampleTar("v1"));
            SileoBootstrap.Archive apk2 = archive(buildSampleTar("v2-upgraded"));
            download(tmp);

            // 1. Disabled by default: stock guest environment keeps zero /private/var/jb or /bin/sh.
            SileoBootstrap.installOrRefresh(apk1, root, false);
            check(!new File(root, "private/var/jb").exists(), "stock root has no /private/var/jb");
            check(!Files.exists(new File(root, "bin/sh").toPath(), LinkOption.NOFOLLOW_LINKS),
                    "stock root has no /bin/sh symlink");

            // 2. First opt-in extraction records 0440 restrictive modes, blocks ../ traversal, repairs
            //    dpkg/status blank-line separation, and stages idroid-pkgclient shims.
            File libexec = new File(root, "usr/libexec");
            check(libexec.mkdirs(), "create usr/libexec");
            Files.write(new File(libexec, "idroid-pkgclient").toPath(),
                    "pkgclient-v1".getBytes(StandardCharsets.UTF_8));

            Map<String, Integer> recordedModes = new HashMap<>();
            SileoBootstrap.ModeSetter recorder = (f, mode, dir) -> {
                SileoBootstrap.setPosixMode(f, mode, dir);
                String pth = f.getCanonicalPath();
                if (pth.endsWith(".new")) pth = pth.substring(0, pth.length() - 4);
                recordedModes.put(pth, mode);
            };
            try {
                SileoBootstrap.installOrRefresh(apk1, root, true, (file, mode, dir) -> {
                    if (file.getName().equals("Applications")) throw new IOException("interrupted");
                    recorder.setMode(file, mode, dir);
                });
                throw new AssertionError("expected interruption after dpkg/status");
            } catch (IOException expected) {
                if (!"interrupted".equals(expected.getMessage())) throw expected;
            }
            check(new File(root, "private/var/jb/Library/dpkg/status").isFile(), "partial status");
            check(!SileoBootstrap.isInstalled(root), "partial bootstrap is not ready");
            SileoBootstrap.installOrRefresh(apk1, root, false, recorder);
            check(!SileoBootstrap.isInstalled(root), "disabled boot must not complete extraction");
            SileoBootstrap.installOrRefresh(apk1, root, true, recorder);
            check(new File(root, "private/var/jb/Applications/Sileo.app/Sileo").isFile(), "retried extraction");

            // An archive fwprep did not write whole (close fails) leaves nothing installed.
            File cut = tmp.resolve("cut/root").toFile();
            try {
                SileoBootstrap.installOrRefresh(() -> new FilterInputStream(new ByteArrayInputStream(buildSampleTar("cut"))) {
                    @Override public void close() throws IOException {
                        throw new IOException("fwprep failed");
                    }
                }, cut, true, recorder);
                throw new AssertionError("expected the archive's failure");
            } catch (IOException expected) {
                if (!"fwprep failed".equals(expected.getMessage())) throw expected;
            }
            check(!SileoBootstrap.isInstalled(cut), "failed archive is not an installation");
            SileoBootstrap.installOrRefresh(null, tmp.resolve("none/root").toFile(), true, recorder);
            check(!tmp.resolve("none/root").toFile().exists(), "nothing downloaded, nothing installed");

            File jb = new File(root, "private/var/jb");
            check(SileoBootstrap.isInstalled(root), "bootstrap marked installed");
            SileoBootstrap.installOrRefresh(null, root, true, recorder);
            check(SileoBootstrap.isInstalled(root), "existing install needs no archive");
            check(new File(jb, LONG).isFile(), "UTF-8 PAX path");
            check(LONG.equals(Files.readSymbolicLink(new File(jb, "alias").toPath()).toString()), "PAX linkpath");
            check(!new File(root, "private/var/escape.txt").exists(), "tar traversal blocked");
            File roConf = new File(jb, "etc/readonly.conf");
            check(Integer.valueOf(0440).equals(recordedModes.get(roConf.getCanonicalPath())),
                    "readonly.conf preserves 0440 guest mode");
            check(roConf.canWrite(), "host readonly.conf remains owner-writable for xattrs");

            String status = new String(SileoBootstrap.readAll(new File(jb, "Library/dpkg/status")),
                    StandardCharsets.UTF_8);
            check(status.contains("Version: 99:1.2.0-idroid\n\nPackage: dpkg\n"),
                    "missing blank line between launchctl and dpkg repaired");
            check(status.contains("\n\nPackage: libkrw0-plugin\n"),
                    "virtual package stanzas blank-line separated");
            check("pkgclient-v1".equals(new String(
                    SileoBootstrap.readAll(new File(jb, "Applications/Sileo.app/giveMeRoot")),
                    StandardCharsets.UTF_8)), "giveMeRoot staged");

            // An IPA installed independently with Sileo's bundle ID remains owned by the
            // IPA installer. Bootstrap repair must not rewrite any file in its container.
            File unmanaged = new File(root,
                    "private/var/containers/Bundle/Application/Unmanaged/Sileo.app");
            check(unmanaged.mkdirs(), "create unmanaged Sileo container");
            Files.write(new File(unmanaged, "Info.plist").toPath(),
                    "org.coolstar.SileoStore".getBytes(StandardCharsets.UTF_8));
            Files.write(new File(unmanaged, "giveMeRoot").toPath(),
                    "ipa-owned-helper".getBytes(StandardCharsets.UTF_8));
            SileoBootstrap.installOrRefresh(apk1, root, true, recorder);
            check("ipa-owned-helper".equals(new String(
                    SileoBootstrap.readAll(new File(unmanaged, "giveMeRoot")),
                    StandardCharsets.UTF_8)), "unmanaged Sileo helper preserved on enabled boot");

            // 3. Upgrade preservation: remove Sileo.app, sileo.sources, and bundled-tool, update
            //    idroid-pkgclient and the archive, and verify removed items stay removed while
            //    managed shims (sbreload/ldrestart/launchctl/reboot) update to v2.
            deleteTree(new File(jb, "Applications/Sileo.app").toPath());
            check(new File(jb, "etc/apt/sources.list.d/sileo.sources").delete(), "delete repo");
            check(new File(jb, "usr/bin/bundled-tool").delete(), "delete bundled tool");
            Files.write(new File(libexec, "idroid-pkgclient").toPath(),
                    "pkgclient-v2".getBytes(StandardCharsets.UTF_8));

            SileoBootstrap.installOrRefresh(apk2, root, true, recorder);
            check("ipa-owned-helper".equals(new String(
                    SileoBootstrap.readAll(new File(unmanaged, "giveMeRoot")),
                    StandardCharsets.UTF_8)), "unmanaged Sileo helper preserved on bootstrap refresh");
            check(!new File(jb, "Applications/Sileo.app").exists(),
                    "removed Sileo.app is not restored on upgrade");
            check(!new File(jb, "etc/apt/sources.list.d/sileo.sources").exists(),
                    "removed APT source list is not restored on upgrade");
            check(!new File(jb, "usr/bin/bundled-tool").exists(),
                    "removed package binary is not restored on upgrade");
            check("pkgclient-v2".equals(new String(
                    SileoBootstrap.readAll(new File(jb, "usr/bin/sbreload")),
                    StandardCharsets.UTF_8)), "managed sbreload shim updated to v2");

            // A migration interrupted after moving some plugins resumes without losing them.
            File ti = new File(jb, "usr/lib/TweakInject");
            File dl = new File(jb, "Library/MobileSubstrate/DynamicLibraries");
            check(ti.mkdirs() && dl.mkdirs(), "create split tweak directories");
            Files.write(new File(ti, "AlreadyMoved.dylib").toPath(), "a".getBytes(StandardCharsets.UTF_8));
            Files.write(new File(dl, "Remaining.dylib").toPath(), "b".getBytes(StandardCharsets.UTF_8));
            SileoBootstrap.normalizeTweakInjectLayout(jb, SileoBootstrap::setPosixMode);
            check(Files.isSymbolicLink(dl.toPath()), "DynamicLibraries converted to symlink");
            check(Paths.get("/var/jb/usr/lib/TweakInject").equals(Files.readSymbolicLink(dl.toPath())),
                    "DynamicLibraries points to TweakInject");
            check(new File(ti, "AlreadyMoved.dylib").isFile()
                    && new File(ti, "Remaining.dylib").isFile(), "tweak files retained");

            // 4. Tar extraction refuses entries whose parent resolves through a symlink outside destRoot,
            //    rejects dangling parent symlinks, replaces symlinked directory targets, and never chmods outside.
            File outside = Files.createTempDirectory(tmp, "outside").toFile();
            File tarDest = Files.createTempDirectory(tmp, "tardest").toFile();
            String outsideCanon = outside.getCanonicalPath();
            boolean[] chmodOutside = { false };
            ByteArrayOutputStream evilTar = new ByteArrayOutputStream();
            writeTarEntry(evilTar, "Pax", 0644, (byte) 'x', null, pax("linkpath=" + outside.getAbsolutePath()));
            writeTarEntry(evilTar, "escape", 0777, (byte) '2', "x", null);
            writeTarEntry(evilTar, "escape/pwned", 0644, (byte) '0', null,
                    "bad".getBytes(StandardCharsets.UTF_8));
            writeTarEntry(evilTar, "dangling", 0777, (byte) '2', "/nonexistent-sileo-target", null);
            writeTarEntry(evilTar, "dangling/pwned", 0644, (byte) '0', null,
                    "bad".getBytes(StandardCharsets.UTF_8));
            writeTarEntry(evilTar, "escape", 0755, (byte) '5', null, null);
            writeTarEntry(evilTar, "ok/good", 0644, (byte) '0', null,
                    "ok".getBytes(StandardCharsets.UTF_8));
            evilTar.write(new byte[1024]);
            SileoBootstrap.extractTar(new ByteArrayInputStream(evilTar.toByteArray()), tarDest,
                    (f, m, d) -> {
                        String c = f.getCanonicalPath();
                        if (c.equals(outsideCanon) || c.startsWith(outsideCanon + File.separator)) {
                            chmodOutside[0] = true;
                        }
                    });
            check(!new File(outside, "pwned").exists(),
                    "tar extraction blocks symlink-parent escape outside destRoot");
            check(!chmodOutside[0],
                    "tar extraction never sets permissions outside destRoot");
            check(Files.isDirectory(new File(tarDest, "escape").toPath(), LinkOption.NOFOLLOW_LINKS)
                    && !Files.isSymbolicLink(new File(tarDest, "escape").toPath()),
                    "directory entry replaces symlink rather than following it");
            check(new File(tarDest, "ok/good").isFile(),
                    "tar extraction still writes safe entries after blocked escape");

        } finally {
            deleteTree(tmp);
        }
    }
}
