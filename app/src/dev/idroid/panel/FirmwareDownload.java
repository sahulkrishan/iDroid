// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.util.Log;

import java.io.ByteArrayOutputStream;
import java.io.EOFException;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.io.RandomAccessFile;
import java.net.HttpURLConnection;
import java.net.URL;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.channels.FileChannel;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicReference;
import java.util.zip.CRC32;
import java.util.zip.Inflater;
import java.util.zip.InflaterInputStream;
import java.util.zip.ZipException;

/**
 * The firmware, from Apple's servers: of the IPSW (a zip archive, the phone's 11.4 GB) only
 * the members iDroid uses, read with byte ranges: the System volume's image, the OS cryptex's
 * (the shared cache; a watch has none) and the device tree. Which they are is the Device's. Each goes to files/firmware/NAME.part
 * in chunks of CHUNK bytes, up to the number the user chose at a time (FirmwareConnections;
 * Apple's servers give one connection only so much speed); files/firmware/NAME.part.chunks
 * says how much of each chunk is on the storage, so a download goes on from where it stopped.
 * When all are there, its CRC (the zip's) is checked and it is renamed NAME. Run by
 * DownloadService; the guide shows `status`.
 */
final class FirmwareDownload {
    private static final String TAG = "iDroid";

    /** What is downloaded of the firmware of the device the app is now (Device has its members). */
    static long total(Context c) {
        return Device.current(c).downloadTotal();
    }

    enum Phase { IDLE, CONNECTING, DOWNLOADING, WAITING, VERIFYING, PAUSED, DONE, FAILED }

    /** What the guide and the notification show; written by the download's thread. */
    static final class Status {
        volatile Phase phase = Phase.IDLE;
        volatile long done;
        volatile double speed;     // bytes a second, smoothed
        volatile int retryIn;      // seconds, while WAITING
        volatile String error;     // while FAILED
        volatile boolean noSpace;  // while FAILED
    }

    static final Status status = new Status();

    /** A member is fetched in chunks of this size; a stopped download loses at most the chunks under way. */
    private static final long CHUNK = 32L << 20;

    private final Context context;
    private final Device device;  // whose firmware this downloads
    private final int rangeConnections;
    private volatile boolean stopped;
    private final Set<HttpURLConnection> connections = Collections.synchronizedSet(new HashSet<>());
    private String etag;

    FirmwareDownload(Context c) {
        context = c.getApplicationContext();
        device = Device.current(context);
        rangeConnections = FirmwareConnectionChooser.get(context);
    }

    static File dir(Context c) {
        return new File(Kernel.home(c), "firmware");
    }

    /** Where a member goes, whole and checked. */
    static File file(Context c, String member) {
        return new File(dir(c), member.substring(member.lastIndexOf('/') + 1));
    }

    private static File part(Context c, String member) {
        return new File(file(c, member).getPath() + ".part");
    }

    /**
     * How much of each chunk of a member's .part is on the storage: a line "I" for chunk I
     * whole, "I+N" for its first N bytes (where a stopped download left it).
     */
    private static File chunks(Context c, String member) {
        return new File(file(c, member).getPath() + ".part.chunks");
    }

    private static long chunkSize(long size, int i) {
        return Math.min(size, (i + 1) * CHUNK) - i * CHUNK;
    }

    /**
     * How many bytes, from its start, of each chunk of the member's .part are there. A .part
     * without a list is one an earlier build wrote from its start, as far as its length.
     */
    private static long[] chunksGot(Context c, String member, long size) {
        File part = part(c, member), list = chunks(c, member);
        long[] got = new long[(int) ((size + CHUNK - 1) / CHUNK)];
        if (!part.exists()) return got;
        long have = part.length();
        if (have > size) return got;  // not this member's
        if (!list.exists()) {
            for (int i = 0; i < got.length; i++) got[i] = Math.max(0, Math.min(chunkSize(size, i), have - i * CHUNK));
            return got;
        }
        String text;
        try {
            text = new String(readAll(list), StandardCharsets.US_ASCII);
        } catch (IOException e) {
            Log.w(TAG, "cannot read " + list, e);
            return got;
        }
        // Only lines ended by a newline: one cut short when the app was ended ("1" of "12",
        // "12+3" of "12+33554432") says more than is there. What it was about is fetched again.
        for (String line : text.substring(0, text.lastIndexOf('\n') + 1).split("\n")) {
            try {
                int plus = line.indexOf('+');
                int i = Integer.parseInt(plus < 0 ? line : line.substring(0, plus));
                if (i < 0 || i >= got.length) continue;
                long n = plus < 0 ? chunkSize(size, i) : Long.parseLong(line.substring(plus + 1));
                if (n >= 0 && n <= chunkSize(size, i)) {
                    // A progress record cannot vouch for bytes past the end of a truncated part.
                    got[i] = Math.max(got[i], Math.min(n, have - i * CHUNK));
                }
            } catch (NumberFormatException e) {
                // not a line of this format: ignored
            }
        }
        return got;
    }

    private static long bytes(long[] got) {
        long n = 0;
        for (long g : got) n += g;
        return n;
    }

    static boolean downloaded(Context c) {
        for (String m : Device.current(c).members) if (!file(c, m).exists()) return false;
        return true;
    }

    /** How much is on the device: what the guide shows before a download starts again. */
    static long have(Context c) {
        long n = 0;
        for (String m : Device.current(c).members) {
            long size = sizeOf(c, m);
            n += file(c, m).exists() ? size : bytes(chunksGot(c, m, size));
        }
        return n;
    }

    static void delete(Context c) {
        for (String m : Device.current(c).members) deleteMember(c, m);
        status.phase = Phase.IDLE;
        status.done = 0;
    }

    static boolean deleteMember(Context c, String member) {
        File list = chunks(c, member);
        File part = part(c, member);
        boolean deleted = true;
        for (File f : new File[] {part, new File(part.getPath() + ".inflated"), list, new File(list.getPath() + ".new"), file(c, member)}) {
            if (!f.delete() && f.exists()) {
                Log.w(TAG, "cannot delete " + f);
                deleted = false;
            }
        }
        return deleted;
    }

    private static long sizeOf(Context c, String member) {
        Device d = Device.current(c);
        for (int i = 0; i < d.members.length; i++) if (d.members[i].equals(member)) return d.sizes[i];
        throw new IllegalArgumentException(member);
    }

    /** Ends the download where it is (from any thread); run() returns with PAUSED. */
    void stop() {
        stopped = true;
        disconnectAll();
    }

    private void disconnectAll() {
        HttpURLConnection[] open;
        synchronized (connections) {
            open = connections.toArray(new HttpURLConnection[0]);
        }
        for (HttpURLConnection c : open) c.disconnect();
    }

    private static synchronized void addDone(long n) {
        status.done += n;
    }

    private static final class Stopped extends IOException { }

    /** A download that trying again would not mend. */
    private static final class Failed extends IOException {
        final boolean noSpace;

        Failed(String why, boolean noSpace) {
            super(why);
            this.noSpace = noSpace;
        }
    }

    /** Downloads what is missing; returns when it is all there, paused, or failed for good. */
    void run() {
        status.error = null;
        status.noSpace = false;
        status.speed = 0;
        status.done = have(context);
        int wait = 2;
        while (true) {
            status.phase = Phase.CONNECTING;
            status.done = have(context);  // less what chunks cut short by a failure had of themselves
            try {
                dir(context).mkdirs();
                List<Member> plan = plan();
                for (Member m : plan) {
                    if (file(context, m.name).exists()) continue;
                    fetch(m);
                    wait = 2;
                }
                status.phase = Phase.DONE;
                return;
            } catch (Stopped e) {
                status.phase = Phase.PAUSED;
                return;
            } catch (Failed e) {
                Log.e(TAG, "firmware download failed", e);
                status.error = e.getMessage();
                status.noSpace = e.noSpace;
                status.phase = Phase.FAILED;
                return;
            } catch (IOException e) {
                if (stopped) {
                    status.phase = Phase.PAUSED;
                    return;
                }
                if (isNoSpace(e)) {
                    status.error = e.getMessage();
                    status.noSpace = true;
                    status.phase = Phase.FAILED;
                    return;
                }
                // The network, most likely: again, after a while that grows to half a minute.
                Log.w(TAG, "firmware download: " + e + "; again in " + wait + " s");
                status.speed = 0;
                status.phase = Phase.WAITING;
                for (int s = wait; s > 0 && !stopped; s--) {
                    status.retryIn = s;
                    try {
                        Thread.sleep(1000);
                    } catch (InterruptedException x) {
                        stop();
                    }
                }
                if (stopped) {
                    status.phase = Phase.PAUSED;
                    return;
                }
                wait = Math.min(wait * 2, 30);
            }
        }
    }

    private static boolean isNoSpace(IOException e) {
        String m = String.valueOf(e.getMessage());
        return m.contains("ENOSPC") || m.contains("No space left");
    }

    // ---- the archive ----

    static final class Member {
        String name;
        int method;       // 0 stored, 8 deflated
        long crc, size, compressedSize, header;  // header: the local header's offset
        long data;        // the data's offset, from the local header
    }

    /** The members to fetch, where they are in the archive, from its end (the central directory). */
    private List<Member> plan() throws IOException {
        etag = null;
        long tailFrom = FirmwareRange.tailStart(device.ipswSize, 65536);
        byte[] tail = get(tailFrom, (int) (device.ipswSize - tailFrom));  // also takes the archive's strong ETag, if any
        ByteBuffer b = ByteBuffer.wrap(tail).order(ByteOrder.LITTLE_ENDIAN);
        int eocd = -1;
        for (int i = tail.length - 22; i >= 0; i--)
            if (b.getInt(i) == 0x06054b50) {
                eocd = i;
                break;
            }
        if (eocd < 0) throw new Failed("not a zip archive", false);
        long cdSize = b.getInt(eocd + 12) & 0xffffffffL, cdOffset = b.getInt(eocd + 16) & 0xffffffffL;
        if (cdOffset == 0xffffffffL || cdSize == 0xffffffffL) {
            // ZIP64: its locator just before the end record gives its own end record.
            int loc = eocd - 20;
            if (loc < 0 || b.getInt(loc) != 0x07064b50) throw new Failed("no ZIP64 end record", false);
            long z = b.getLong(loc + 8);
            byte[] rec = get(z, 56);
            ByteBuffer r = ByteBuffer.wrap(rec).order(ByteOrder.LITTLE_ENDIAN);
            if (r.getInt(0) != 0x06064b50) throw new Failed("bad ZIP64 end record", false);
            cdSize = r.getLong(40);
            cdOffset = r.getLong(48);
        }
        if (cdSize <= 0 || cdSize > (16 << 20)) throw new Failed("central directory of " + cdSize + " bytes", false);
        ByteBuffer cd = ByteBuffer.wrap(get(cdOffset, (int) cdSize)).order(ByteOrder.LITTLE_ENDIAN);
        List<Member> plan = new ArrayList<>();
        for (int p = 0; p + 46 <= cd.limit() && cd.getInt(p) == 0x02014b50; ) {
            Member m = new Member();
            m.method = cd.getShort(p + 10) & 0xffff;
            m.crc = cd.getInt(p + 16) & 0xffffffffL;
            m.compressedSize = cd.getInt(p + 20) & 0xffffffffL;
            m.size = cd.getInt(p + 24) & 0xffffffffL;
            int nameLen = cd.getShort(p + 28) & 0xffff, extraLen = cd.getShort(p + 30) & 0xffff,
                    commentLen = cd.getShort(p + 32) & 0xffff;
            m.header = cd.getInt(p + 42) & 0xffffffffL;
            m.name = new String(cd.array(), p + 46, nameLen, StandardCharsets.UTF_8);
            // The ZIP64 extra field holds, in this order, those of the three that did not fit.
            for (int e = p + 46 + nameLen; e + 4 <= p + 46 + nameLen + extraLen; ) {
                int id = cd.getShort(e) & 0xffff, len = cd.getShort(e + 2) & 0xffff;
                if (id == 1) {
                    int f = e + 4;
                    if (m.size == 0xffffffffL) { m.size = cd.getLong(f); f += 8; }
                    if (m.compressedSize == 0xffffffffL) { m.compressedSize = cd.getLong(f); f += 8; }
                    if (m.header == 0xffffffffL) m.header = cd.getLong(f);
                }
                e += 4 + len;
            }
            for (int i = 0; i < device.members.length; i++)
                if (device.members[i].equals(m.name)) {
                    if (m.compressedSize != device.sizes[i] || (m.method != 0 && m.method != 8))
                        throw new Failed(m.name + " is not as expected", false);
                    plan.add(m);
                }
            p += 46 + nameLen + extraLen + commentLen;
        }
        if (plan.size() != device.members.length) throw new Failed("the archive lacks members iDroid needs", false);
        // The smallest first: what goes wrong with the archive shows in seconds, not after gigabytes.
        java.util.Collections.sort(plan, (x, y) -> Long.compare(x.compressedSize, y.compressedSize));
        for (Member m : plan) {
            ByteBuffer h = ByteBuffer.wrap(get(m.header, 30)).order(ByteOrder.LITTLE_ENDIAN);
            if (h.getInt(0) != 0x04034b50) throw new Failed("bad local header of " + m.name, false);
            m.data = m.header + 30 + (h.getShort(26) & 0xffff) + (h.getShort(28) & 0xffff);
        }
        return plan;
    }

    // ---- the members ----

    void fetch(Member m) throws IOException {
        if (m.method == 8 && m.size > (256L << 20))
            throw new Failed("deflated member of " + m.size + " bytes", false);
        File part = part(context, m.name), whole = file(context, m.name), list = chunks(context, m.name);
        long size = m.compressedSize;
        long[] got = chunksGot(context, m.name, size);
        long have = bytes(got);
        if (have == 0) {  // nothing of it, or not this member's
            part.delete();
            list.delete();
        }
        long free = Setup.freeStorage(context);
        if (!new File(Kernel.home(context), "setup-ignore-space").exists() && free < size - have + (256L << 20))
            throw new Failed("not enough free storage", true);
        if (have < size) {
            List<Integer> todo = new ArrayList<>();
            for (int i = 0; i < got.length; i++) if (got[i] < chunkSize(size, i)) todo.add(i);
            status.phase = Phase.DOWNLOADING;
            if (!list.exists() || part.length() < size) {
                // Also replace a stale list before extending a short file: otherwise
                // a second interruption would count the new zero-filled tail as data.
                // A .part an earlier build wrote from its start, or none: the list says what of
                // it is there before the .part is made whole size (which ends what an earlier
                // build's .part says by its length). Written aside and renamed, so a list is
                // there whole or not at all.
                StringBuilder b = new StringBuilder();
                for (int i = 0; i < got.length; i++)
                    if (got[i] == chunkSize(size, i)) b.append(i).append('\n');
                    else if (got[i] > 0) b.append(i).append('+').append(got[i]).append('\n');
                File next = new File(list.getPath() + ".new");
                try (FileOutputStream o = new FileOutputStream(next)) {
                    o.write(b.toString().getBytes(StandardCharsets.US_ASCII));
                    o.getFD().sync();
                }
                if (!next.renameTo(list)) throw new IOException("cannot rename " + next);
            }
            try (RandomAccessFile file = new RandomAccessFile(part, "rw");
                 FileOutputStream log = FirmwareChunkLog.append(list)) {
                if (file.length() != size) file.setLength(size);
                download(m, file.getChannel(), log, todo, got);
            }
        }
        status.phase = Phase.VERIFYING;
        if (m.method == 8) {
            File inflated = new File(part.getPath() + ".inflated");
            try {
                if (inflateToFile(part, inflated, m.size) != m.crc)
                    throw new Failed(m.name + ": wrong checksum", false);
            } catch (Failed corrupt) {
                // The list marks the compressed bytes complete. Retrying with it would
                // just inflate the same bad stream. Keep the other members and keep
                // this one too on pause or an I/O failure writing the output.
                inflated.delete();
                part.delete();
                list.delete();
                status.done = have(context);
                throw corrupt;
            } catch (IOException e) {
                inflated.delete();
                throw e;
            }
            if (!inflated.renameTo(whole)) {
                inflated.delete();
                throw new Failed("cannot rename " + inflated, false);
            }
            part.delete();
            list.delete();
            Log.i(TAG, "firmware: " + m.name + " downloaded");
            return;
        } else if (crc(part) != m.crc) {
            addDone(-part.length());
            part.delete();
            list.delete();
            throw new IOException(m.name + ": wrong checksum, downloading it again");
        }
        if (!part.renameTo(whole)) throw new Failed("cannot rename " + part, false);
        list.delete();
        Log.i(TAG, "firmware: " + m.name + " downloaded");
    }

    /**
     * The chunks `todo` of the member, `rangeConnections` at a time, each from where `got` says it
     * stopped, written where they go in `out`. What is on the storage is put on `log`: a chunk
     * once whole, or as far as it got when the download stops or fails. Returns when all are
     * there, or throws what ended the first that failed (the others are ended with it).
     */
    private void download(Member m, FileChannel out, FileOutputStream log, List<Integer> todo, long[] got)
            throws IOException {
        AtomicInteger next = new AtomicInteger();
        AtomicReference<IOException> failure = new AtomicReference<>();
        int n = Math.min(rangeConnections, todo.size());
        Thread[] workers = new Thread[n];
        for (int w = 0; w < n; w++) {
            workers[w] = new Thread(() -> {
                // One heap buffer per worker, shared by its HTTP reads and positional writes.
                ByteBuffer buf = ByteBuffer.allocate(128 << 10);
                try {
                    for (int k; (k = next.getAndIncrement()) < todo.size(); ) {
                        if (stopped) throw new Stopped();
                        if (failure.get() != null) return;
                        int i = todo.get(k);
                        // A connection that breaks is tried again here a few times, before the
                        // whole download stops and waits (run()).
                        for (int attempt = 1; ; attempt++) {
                            try {
                                fetchChunk(m, i, got, out, log, buf, failure);
                                break;
                            } catch (Stopped | Failed e) {
                                throw e;
                            } catch (IOException e) {
                                if (attempt == 3 || failure.get() != null) throw e;
                                Log.w(TAG, "firmware chunk " + i + " of " + m.name + ": " + e + "; again");
                                // The wait ends early when the download stops or another chunk fails.
                                for (long until = System.nanoTime() + attempt * 1_000_000_000L;
                                     System.nanoTime() < until; ) {
                                    if (stopped) throw new Stopped();
                                    if (failure.get() != null) return;
                                    try {
                                        Thread.sleep(50);
                                    } catch (InterruptedException x) {
                                        throw new Stopped();
                                    }
                                }
                            }
                        }
                    }
                } catch (IOException e) {
                    if (failure.compareAndSet(null, e)) disconnectAll();
                } catch (RuntimeException e) {
                    if (failure.compareAndSet(null, new IOException(e))) disconnectAll();
                }
            }, "iDroid-firmware-" + w);
            workers[w].start();
        }
        // The speed, as the workers go.
        long sampleAt = System.nanoTime(), sampleDone = status.done;
        for (Thread t : workers) {
            while (t.isAlive()) {
                try {
                    t.join(1000);
                } catch (InterruptedException e) {
                    stop();
                }
                long now = System.nanoTime();
                if (now - sampleAt >= 1_000_000_000L) {
                    double rate = (status.done - sampleDone) * 1e9 / (now - sampleAt);
                    status.speed = status.speed == 0 ? rate : 0.8 * status.speed + 0.2 * rate;
                    sampleAt = now;
                    sampleDone = status.done;
                }
            }
        }
        if (stopped) throw new Stopped();
        IOException e = failure.get();
        if (e != null) throw e;
    }

    /**
     * Chunk `i` of the member from where `got` says it stopped, written at the same offsets in
     * `out`, and put on `log` and in `got`: whole, or as far as it got if it ends sooner.
     */
    private void fetchChunk(Member m, int i, long[] got, FileChannel out, FileOutputStream log, ByteBuffer buf,
                            AtomicReference<IOException> failure) throws IOException {
        long start = got[i];
        long from = i * CHUNK, to = Math.min(m.compressedSize, from + CHUNK), at = from + start;
        if (at >= to) return;
        // No request once the download has stopped or another chunk failed.
        if (stopped) throw new Stopped();
        if (failure.get() != null) return;
        Exception ended = null;  // what ended the fetch, if anything did
        try {
            HttpURLConnection c = open(m.data + at, m.data + to - 1);
            try (InputStream in = c.getInputStream()) {
                byte[] bytes = buf.array();
                for (int n; at < to && (n = in.read(bytes, 0, (int) Math.min(bytes.length, to - at))) > 0; ) {
                    if (stopped) throw new Stopped();
                    if (failure.get() != null) return;  // another chunk failed: this one goes on later
                    buf.clear();
                    buf.limit(n);
                    while (buf.hasRemaining()) at += out.write(buf, at);
                    addDone(n);
                }
            } finally {
                connections.remove(c);
                c.disconnect();
            }
            if (stopped) throw new Stopped();
            if (failure.get() == null && at < to) throw new IOException("the connection ended early");
        } catch (IOException | RuntimeException e) {
            ended = e;
            throw e;
        } finally {
            // What got onto the storage, on the list. `got` follows the list only: a chunk whose
            // line could not be written is fetched again from where the list has it. A failure
            // here goes with what ended the fetch, if anything did; else it is the failure.
            if (at > from + start) {
                try {
                    out.force(false);
                    String line = at == to ? i + "\n" : i + "+" + (at - from) + "\n";
                    synchronized (log) {
                        log.write(line.getBytes(StandardCharsets.US_ASCII));
                        log.getFD().sync();
                    }
                    got[i] = at - from;
                } catch (IOException e) {
                    if (ended == null) throw e;
                    ended.addSuppressed(e);
                }
            }
        }
    }

    private long crc(File f) throws IOException {
        CRC32 crc = new CRC32();
        byte[] buf = new byte[4 << 20];
        try (InputStream in = new FileInputStream(f)) {
            for (int n; (n = in.read(buf)) > 0; ) {
                if (stopped) throw new Stopped();
                crc.update(buf, 0, n);
            }
        }
        return crc.getValue();
    }

    private long inflateToFile(File src, File dst, long size) throws IOException {
        CRC32 crc = new CRC32();
        Inflater inf = new Inflater(true);
        long total = 0;
        byte[] buf = new byte[65536];
        try (InputStream in = new InflaterInputStream(new FileInputStream(src), inf, 65536);
             OutputStream out = new FileOutputStream(dst)) {
            for (int n; (n = in.read(buf)) > 0; ) {
                if (stopped) throw new Stopped();
                total += n;
                if (total > size) throw new Failed("deflated member larger than expected", false);
                crc.update(buf, 0, n);
                out.write(buf, 0, n);
            }
        } catch (ZipException | EOFException e) {
            throw new Failed("bad deflated member", false);
        } finally {
            inf.end();
        }
        if (total != size) throw new Failed("short deflated member", false);
        return crc.getValue();
    }

    private static byte[] readAll(File f) throws IOException {
        try (InputStream in = new FileInputStream(f)) {
            return readAll(in);
        }
    }

    private static byte[] readAll(InputStream in) throws IOException {
        ByteArrayOutputStream all = new ByteArrayOutputStream();
        byte[] buf = new byte[65536];
        for (int n; (n = in.read(buf)) > 0; ) all.write(buf, 0, n);
        return all.toByteArray();
    }

    // ---- HTTP ----

    /** Bytes `from`..`from + count - 1` of the archive. */
    private byte[] get(long from, int count) throws IOException {
        if (from < 0 || count <= 0 || from > device.ipswSize - count)
            throw new Failed("bad archive range", false);
        HttpURLConnection c = open(from, from + count - 1);
        try (InputStream in = c.getInputStream()) {
            return FirmwareRange.metadata(in, count);
        } finally {
            connections.remove(c);
            c.disconnect();
        }
    }

    /** A bounded range of the archive, `from` to `to` inclusive. */
    private HttpURLConnection open(long from, long to) throws IOException {
        if (stopped) throw new Stopped();
        if (from < 0 || to < from || to >= device.ipswSize)
            throw new Failed("bad archive range", false);
        String rangeHeader = FirmwareRange.requestHeader(from, to);
        HttpURLConnection c = (HttpURLConnection) new URL(device.ipswUrl).openConnection();
        connections.add(c);
        if (stopped) {  // stop() ran before the connection was in the set
            connections.remove(c);
            throw new Stopped();
        }
        c.setConnectTimeout(20000);
        c.setReadTimeout(30000);
        c.setRequestProperty("Accept-Encoding", "identity");
        c.setRequestProperty("Range", rangeHeader);
        if (etag != null) c.setRequestProperty("If-Range", etag);
        int code = -1;
        try {
            code = c.getResponseCode();
            if (code == 200) throw new Failed("the firmware on Apple's server has changed", false);
            if (code == 404 || code == 410) throw new Failed("the firmware is no longer on Apple's server (" + code + ")", false);
            if (code == 416 && !FirmwareRange.unsatisfiedSameArchive(
                    FirmwareRange.singleContentRange(c.getHeaderFields()), device.ipswSize))
                throw new Failed("the firmware on Apple's server is not the expected one", false);
            if (code == 501)
                throw new Failed("HTTP 501: the server does not support this request. Try another network or a local IPSW.", false);
            if (code != 206) throw new IOException("HTTP " + code);
            Map<String, List<String>> headers = c.getHeaderFields();
            if (!FirmwareRange.sameArchive(FirmwareRange.singleContentRange(headers),
                    device.ipswSize, from, to))
                throw new Failed("the firmware on Apple's server is not the expected one", false);
            if (etag == null) etag = FirmwareRange.strongETag(headers);
            return c;
        } catch (IOException e) {
            connections.remove(c);
            c.disconnect();
            if (code == 501 && from < 0 && device.ipswSize >= -from)
                return open(device.ipswSize + from, device.ipswSize - 1);
            throw e;
        }
    }
}
