// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.File;
import java.io.FileOutputStream;
import java.io.FilterInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.InterruptedIOException;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.atomic.AtomicBoolean;

/**
 * Procursus's rootless bootstrap and Sileo, from their projects' servers. iDroid does not
 * carry them: the user who turns the Sileo setting on downloads them, to
 * {@code HOME/sileo-download}, and the next boot installs them (SileoBootstrap) and removes
 * the downloads. Which files they are, with their sizes and SHA-256, is fwprep's to say
 * ({@code fwprep sileo list}, tools/fwprep/sileo.go); a file that is not the one named is
 * not kept, and fwprep checks both again before it unpacks them.
 */
final class SileoDownload {
    static final class Item {
        final String name, sha256, url;
        final long size;

        Item(String name, long size, String sha256, String url) {
            this.name = name;
            this.size = size;
            this.sha256 = sha256;
            this.url = url;
        }
    }

    interface Progress {
        void at(long done, long total);
    }

    interface Fetcher {
        /** The body of the file at an https URL. */
        InputStream open(String url) throws IOException;
    }

    private SileoDownload() { }

    static File dir(File home) {
        return new File(home, "sileo-download");
    }

    /** Are both files there, whole and checked? */
    static boolean ready(File dir) {
        return new File(dir, "ready").isFile();
    }

    /**
     * The downloads were not what fwprep installs (a file changed on the storage, or this
     * build names other files than the one that fetched them): no longer ready, so that the
     * setting is off and turning it on fetches what is wrong again. The files stay; the ones
     * that are still right are not fetched twice.
     */
    static void reject(File dir) {
        new File(dir, "ready").delete();
    }

    static void clear(File dir) {
        File[] files = dir.listFiles();
        if (files != null) for (File f : files) f.delete();
        dir.delete();
    }

    /** What fwprep names: lines of name, size, SHA-256 and URL, tabs between. */
    static List<Item> parse(String listing) throws IOException {
        List<Item> items = new ArrayList<>();
        for (String line : listing.split("\n")) {
            if (line.isEmpty()) continue;
            String[] f = line.split("\t");
            try {
                if (f.length != 4 || f[0].contains("/") || f[0].startsWith(".")
                        || f[2].length() != 64 || !f[3].startsWith("https://")) {
                    throw new IOException("unexpected line from fwprep: " + line);
                }
                items.add(new Item(f[0], Long.parseLong(f[1]), f[2], f[3]));
            } catch (NumberFormatException e) {
                throw new IOException("unexpected line from fwprep: " + line);
            }
        }
        if (items.isEmpty()) throw new IOException("fwprep names no files");
        return items;
    }

    static List<Item> items(File fwprep) throws IOException {
        Process p = new ProcessBuilder(fwprep.getPath(), "sileo", "list").start();
        try (InputStream in = p.getInputStream()) {
            java.io.ByteArrayOutputStream all = new java.io.ByteArrayOutputStream();
            byte[] buf = new byte[4096];
            for (int n; (n = in.read(buf)) > 0; ) all.write(buf, 0, n);
            return parse(new String(all.toByteArray(), StandardCharsets.UTF_8));
        } finally {
            p.destroy();
        }
    }

    static Fetcher https(String userAgent) {
        return url -> {
            HttpURLConnection c = (HttpURLConnection) new URL(url).openConnection();
            c.setConnectTimeout(20000);
            c.setReadTimeout(30000);
            c.setRequestProperty("User-Agent", userAgent);
            int code = c.getResponseCode();
            // A redirect to http is not followed, so what answers is an https server.
            if (code != 200) {
                c.disconnect();
                throw new IOException(new URL(url).getHost() + " answered " + code);
            }
            return new FilterInputStream(c.getInputStream()) {
                @Override public void close() throws IOException {
                    try {
                        super.close();
                    } finally {
                        c.disconnect();
                    }
                }
            };
        };
    }

    /**
     * Downloads what is not yet in {@code dir}. A file is kept under its name only once its
     * size and SHA-256 are the ones fwprep names; {@code ready} says all of them are.
     */
    static void fetch(List<Item> items, File dir, Fetcher fetcher, Progress progress, AtomicBoolean cancelled)
            throws IOException {
        if (!dir.isDirectory() && !dir.mkdirs()) throw new IOException("cannot create " + dir);
        File ready = new File(dir, "ready");
        Files.deleteIfExists(ready.toPath());
        long total = 0, done = 0;
        for (Item item : items) total += item.size;
        byte[] buf = new byte[65536];
        for (Item item : items) {
            File file = new File(dir, item.name);
            if (file.isFile() && file.length() == item.size) {
                try (InputStream in = Files.newInputStream(file.toPath())) {
                    if (item.sha256.equals(sha256(in, null, item.size, buf, cancelled, null, 0, 0))) {
                        done += item.size;
                        progress.at(done, total);
                        continue;
                    }
                }
            }
            File part = new File(dir, item.name + ".part");
            try (InputStream in = fetcher.open(item.url); OutputStream out = new FileOutputStream(part)) {
                String got = sha256(in, out, item.size, buf, cancelled, progress, done, total);
                if (!item.sha256.equals(got)) {
                    throw new IOException(item.name + " is not the expected file (SHA-256 differs)");
                }
            } catch (IOException e) {
                part.delete();
                throw e;
            }
            Files.move(part.toPath(), file.toPath(), StandardCopyOption.REPLACE_EXISTING);
            done += item.size;
        }
        if (!ready.createNewFile()) throw new IOException("cannot create " + ready);
    }

    /** Reads exactly {@code size} bytes to the end of the stream, for their SHA-256 in hex. */
    private static String sha256(InputStream in, OutputStream out, long size, byte[] buf,
            AtomicBoolean cancelled, Progress progress, long before, long total) throws IOException {
        MessageDigest digest;
        try {
            digest = MessageDigest.getInstance("SHA-256");
        } catch (NoSuchAlgorithmException e) {
            throw new IOException(e);
        }
        long got = 0;
        for (int n; (n = in.read(buf)) != -1; ) {
            if (cancelled.get()) throw new InterruptedIOException("cancelled");
            got += n;
            if (got > size) throw new IOException("more data than expected");
            digest.update(buf, 0, n);
            if (out != null) out.write(buf, 0, n);
            if (progress != null) progress.at(before + got, total);
        }
        if (got != size) throw new IOException("less data than expected");
        StringBuilder hex = new StringBuilder(64);
        for (byte b : digest.digest()) hex.append(String.format("%02x", b & 0xff));
        return hex.toString();
    }

    /** The archive fwprep makes of the downloads, or null when they are not there. */
    static SileoBootstrap.Archive archive(File fwprep, File dir) {
        if (!ready(dir)) return null;
        return () -> {
            Process p = new ProcessBuilder(fwprep.getPath(), "sileo", "tar", dir.getPath())
                    .redirectError(new File(dir, "fwprep.log")).start();
            return new FilterInputStream(p.getInputStream()) {
                @Override public void close() throws IOException {
                    super.close();
                    try {
                        if (p.waitFor() != 0) throw new IOException("fwprep sileo tar failed (" + dir + "/fwprep.log)");
                    } catch (InterruptedException e) {
                        p.destroyForcibly();
                        Thread.currentThread().interrupt();
                        throw new InterruptedIOException();
                    }
                }
            };
        };
    }
}
