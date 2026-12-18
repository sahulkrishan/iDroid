// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Activity;
import android.content.ClipData;
import android.content.Context;
import android.content.Intent;
import android.content.res.AssetFileDescriptor;
import android.database.Cursor;
import android.net.Uri;
import android.os.Handler;
import android.os.Looper;
import android.provider.OpenableColumns;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.util.Log;
import android.widget.Toast;

import java.io.BufferedInputStream;
import java.io.File;
import java.io.FileDescriptor;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.Path;
import java.util.LinkedHashMap;
import java.util.Map;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

/**
 * Puts IPA files into iOS (InstallActivity hands them to MainActivity, which calls this).
 * The app's part is unpacking: an IPA's Payload/ goes into iOS's inbox,
 * /private/var/mobile/Media/iDroidInbox/NAME (written as NAME.part, renamed when whole), and
 * a byte into the FIFO .wake there wakes the installer daemon in iOS
 * (guest/installer/idroid-installd.m), which installs it: the Android history reads the job receipt. While iOS is not running nobody reads the FIFO: the daemon
 * looks into the inbox when it starts.
 */
final class Installer {
    private static final String TAG = "iDroid";
    static final String ACTION = "dev.idroid.panel.INSTALL";
    private static final ExecutorService worker = Executors.newSingleThreadExecutor();

    /** The worker's tasks queued or under way (busy). */
    private static final java.util.concurrent.atomic.AtomicInteger pending = new java.util.concurrent.atomic.AtomicInteger();

    private Installer() { }

    /**
     * `task` on the worker, for the system in `home`: not at all once that system is deleted
     * (Kernel.deleteSystem, which runs between the worker's tasks), so that nothing makes its
     * root again.
     */
    private static void run(File home, Runnable task) {
        enqueue(() -> {
            if (new File(home, "root/sbin/launchd").exists()) task.run();
            else Log.w(TAG, "IPA work for " + home + " dropped: its system is deleted");
        });
    }

    /** Count queued and running work so both system deletion guards can respond immediately. */
    static void enqueue(Runnable task) {
        pending.incrementAndGet();
        worker.execute(() -> {
            try {
                task.run();
            } finally {
                pending.decrementAndGet();
            }
        });
    }

    /** Whether an IPA is queued or being unpacked, or other work of the worker's is. */
    static boolean busy() {
        return pending.get() > 0;
    }

    static int busyMessage() {
        return MacApps.extracting() ? R.string.mac_dmg_busy : R.string.settings_delete_system_installing;
    }

    /** `task` on the worker, between its tasks; returns what it returns, once it has run. */
    static <T> T between(java.util.concurrent.Callable<T> task) throws Exception {
        return worker.submit(task).get();
    }

    /** The name a content provider gives the file, or null. */
    static String displayName(Context c, Uri u) {
        if ("file".equals(u.getScheme())) return u.getLastPathSegment();
        try (Cursor cur = c.getContentResolver().query(u, new String[] {OpenableColumns.DISPLAY_NAME}, null, null, null)) {
            if (cur != null && cur.moveToFirst() && !cur.isNull(0)) return cur.getString(0);
        } catch (RuntimeException e) {
            Log.w(TAG, "no name for " + u, e);
        }
        return null;
    }

    static void recover(Context c) {
        Device device = Device.current(c);
        if (!device.ios()) return;
        File home = device.home(c);
        run(home, () -> {
            try { new InstallJobs(home).recover(); }
            catch (IOException e) { Log.w(TAG, "Cannot recover IPA jobs", e); }
        });
    }

    /** Serialize extraction and cleanup on the same worker, even for multi-file shares. */
    static void handle(Activity activity, Intent intent) {
        if (intent == null || !ACTION.equals(intent.getAction()) || intent.getClipData() == null) return;
        Context app = activity.getApplicationContext();
        // 固定选择时的系统目录。排队期间切换设备不会把安装包投递给另一个系统。
        Device device = Device.current(app);
        if (!device.ios()) return;
        File home = device.home(app);
        ClipData clip = intent.getClipData();
        run(home, () -> {
            try {
                InstallJobs store = new InstallJobs(home);
                try { store.recover(); }
                catch (IOException e) { Log.w(TAG, "Cannot recover earlier IPA jobs", e); }
                Map<InstallJobs.Job, Uri> queue = new LinkedHashMap<>();
                for (int i = 0; i < clip.getItemCount(); i++) {
                    Uri u = clip.getItemAt(i).getUri();
                    if (u == null) continue;
                    String name = displayName(app, u);
                    InstallJobs.Job j = new InstallJobs.Job(InstallJobs.newId(),
                            name != null ? name : String.valueOf(u.getLastPathSegment()));
                    try {
                        store.save(j, "queued", "");
                        queue.put(j, u);
                    } catch (IOException | RuntimeException e) {
                        Log.e(TAG, "Cannot queue IPA", e);
                        toast(app, app.getString(R.string.ipa_status_error));
                    }
                }
                for (Map.Entry<InstallJobs.Job, Uri> item : queue.entrySet()) {
                    try {
                        install(app, store, item.getKey(), item.getValue());
                    } catch (IOException | RuntimeException e) {
                        Log.e(TAG, "Cannot save IPA result", e);
                        toast(app, app.getString(R.string.ipa_status_error));
                    }
                }
                store.recover();
            } catch (IOException | RuntimeException e) {
                Log.e(TAG, "IPA queue unavailable", e);
                toast(app, app.getString(R.string.ipa_status_error));
            }
        });
        InstallHistory.show(activity);
    }

    private static void install(Context c, InstallJobs store, InstallJobs.Job job, Uri uri) throws IOException {
        File inbox = store.inbox, part = new File(inbox, job.id + ".part");
        File staging = null;
        String failure = null;
        try {
            if (!inbox.isDirectory() && !inbox.mkdirs()) throw new IOException("Cannot create inbox");
            store.save(job, "unpacking", "");
            if (!part.mkdir()) throw new IOException("Cannot create staging directory");
            staging = part;
            int found = unpack(c, uri, part, store, job);
            String incomplete = found == 0 ? IpaPayload.check(part) : null;
            if (found != 0) {
                failure = c.getString(found < 0 ? R.string.ipa_not_zip : R.string.ipa_no_payload, job.name);
            } else if (incomplete != null) {
                // The daemon would refuse this too, but only after copying it into the inbox.
                failure = incomplete;
            } else {
                // 先记录等待状态再发布完整目录，避免覆盖客体刚写回的结果。
                store.save(job, "waiting", "");
                if (!part.renameTo(new File(inbox, job.id))) throw new IOException("Cannot publish IPA");
            }
        } catch (IpaSpace.Full e) {
            failure = e.needed < 0 ? c.getString(R.string.ipa_storage_full)
                    : c.getString(R.string.ipa_no_space, Setup.bytes(e.needed), Setup.bytes(e.free));
        } catch (IOException | RuntimeException e) {
            Log.e(TAG, "Cannot unpack IPA", e);
            failure = diskFull(e) ? c.getString(R.string.ipa_storage_full)
                    : c.getString(R.string.ipa_read_failed, job.name) +
                            (e.getMessage() != null ? " " + e.getMessage() : "");
        }
        if (failure != null) store.fail(job, staging, failure);
        else wake(new File(inbox, ".wake"));
    }

    static void manageHelper(Activity activity, Device device) {
        if (!device.installed(activity)) {  // the Assistant goes into a root: there is none to take it
            toast(activity, activity.getString(R.string.ipa_no_ios));
            return;
        }
        File home = device.home(activity);
        run(home, () -> {
            try {
                File info = helperInfo(home);
                boolean installed = info != null;
                boolean bundled;
                try (java.util.zip.ZipFile apk = new java.util.zip.ZipFile(activity.getApplicationInfo().sourceDir)) {
                    bundled = InstallJobs.bundledHelper(apk);
                }
                if (!installed && !bundled) {
                    toast(activity, activity.getString(R.string.helper_unavailable));
                    return;
                }
                boolean newer = installed && bundled && GuestFiles.differs(activity, InstallJobs.HELPER, info.getParentFile());
                int message = device == Device.PAD
                        ? (installed ? R.string.helper_remove_pad : R.string.helper_install_pad)
                        : (installed ? R.string.helper_remove_confirm : R.string.helper_install_confirm);
                activity.runOnUiThread(() -> {
                    if (activity.isDestroyed() || activity.isFinishing() || Device.current(activity) != device) return;
                    Dialogs.Builder dialog = Dialogs.builder(activity)
                            .setTitle(R.string.share_install)
                            .setMessage(message)
                            .setNegativeButton(android.R.string.cancel, null);
                    if (installed) {
                        dialog.setPositiveButton(R.string.helper_remove, (d, i) -> {
                            if (!signal(new File(new InstallJobs(home).inbox, ".wake"), (byte)'U'))
                                toast(activity, activity.getString(R.string.helper_offline));
                        });
                        if (newer) dialog.setNeutralButton(R.string.helper_update, (d, i) -> installHelper(activity, device));
                    } else dialog.setPositiveButton(R.string.helper_install, (d, i) -> installHelper(activity, device));
                    Dialogs.Modal shown = dialog.show();
                    // The installed state's positive action is "remove", which is destructive.
                    if (installed) Dialogs.danger(shown);
                });
            } catch (IOException e) {
                Log.e(TAG, "Cannot inspect assistant", e);
                toast(activity, activity.getString(R.string.share_failed));
            }
        });
    }

    private static File helperInfo(File home) throws IOException {
        File[] containers = new File(home, "root/private/var/containers/Bundle/Application").listFiles();
        if (containers != null) for (File container : containers) {
            File info = new File(container, "Install.app/Info.plist");
            if (info.isFile() && info.length() <= 65536 && new String(java.nio.file.Files.readAllBytes(info.toPath()),
                    java.nio.charset.StandardCharsets.UTF_8).contains("<string>dev.idroid.install</string>")) return info;
        }
        return null;
    }

    private static void installHelper(Context context, Device device) {
        Context c = context.getApplicationContext();
        run(device.home(c), () -> {
            File inbox = new InstallJobs(device.home(c)).inbox;
            // Use the IPA worker's staging names so recovery can reclaim interrupted copies.
            // Bundled apps keep the guest's error alerts.
            File entry = new File(inbox, InstallJobs.newId());
            File stage = new File(entry + ".part");
            try {
                if (GuestFiles.copy(c, "assets/share/", stage) < 2 || !stage.renameTo(entry))
                    throw new IOException("Could not stage assistant");
                wake(new File(inbox, ".wake"));
                toast(c, c.getString(R.string.share_pending));
            } catch (IOException e) {
                InstallJobs.deletePart(stage);
                toast(c, c.getString(R.string.share_failed));
            }
        });
    }

    static void shared(Context app, InstallJobs store, String key) {
        run(store.home, () -> {
            try {
                File file = store.claimShare(key);
                if (file == null) return;
                InstallJobs.Job job = store.resumeShare(key, file);
                if (job != null) {
                    store.save(job, "queued", "");
                    install(app, store, job, Uri.fromFile(file));
                }
                InstallJobs.deletePart(new File(store.pendingShares, key));
            } catch (IOException | RuntimeException e) {
                Log.e(TAG, "Cannot install shared package", e);
                toast(app, app.getString(R.string.ipa_status_error));
            }
        });
    }

    /** Payload/ of the IPA into `to`. 0: done; -1: not a ZIP archive; 1: no Payload/ in it. */
    private static int unpack(Context c, Uri uri, File to, InstallJobs store, InstallJobs.Job job) throws IOException {
        IpaSpace space = new IpaSpace(to::getUsableSpace);
        try (AssetFileDescriptor asset = c.getContentResolver().openAssetFileDescriptor(uri, "r")) {
            if (asset == null) throw new IOException("no stream");
            // 仅对完整普通文件读取中央目录。管道和子区间直接从原始流解包，避免重复请求文件。
            long length = asset.getParcelFileDescriptor().getStatSize();
            boolean whole = length >= 0 && asset.getStartOffset() == 0
                    && (asset.getDeclaredLength() < 0 || asset.getDeclaredLength() == length);
            File fd = new File("/proc/self/fd/" + asset.getParcelFileDescriptor().getFd());
            space.check(whole ? IpaSpace.payloadBytes(fd) : 0);
            IpaPayload.Symlinks symlinks = whole ? IpaPayload.readSymlinks(fd) : IpaPayload.Symlinks.EMPTY;
            if (whole) {
                // Read through the central directory when the whole file is
                // available: streaming local headers reject TrollDecrypt
                // entries whose local header declares size 0 (real size in
                // a data descriptor / the central directory), and reopening
                // /proc/self/fd for ZipFile can answer EACCES. A dup of the
                // descriptor gives a seekable channel to the same file.
                android.os.ParcelFileDescriptor dup = null;
                java.io.FileInputStream fis = null;
                CdEntries cd = null;
                try {
                    dup = asset.getParcelFileDescriptor().dup();
                    fis = new java.io.FileInputStream(dup.getFileDescriptor());
                    cd = new CdEntries(fis.getChannel());
                } catch (IOException | RuntimeException notSeekable) {
                    // Not a seekable whole file after all; fall through to
                    // the streaming reader, whose position is untouched.
                    // Only setup is forgiven: CdEntries parses before any
                    // extraction, so a failure here has written nothing,
                    // while a failure mid-extraction must not restart it.
                    // fis wraps dup's descriptor; closing dup alone closes
                    // the fd once (closing both could close a reused fd).
                    if (dup != null) try { dup.close(); } catch (IOException ignored) { }
                }
                if (cd != null) {
                    try {
                        return extract(to, store, job, cd, space, symlinks);
                    } finally {
                        try { dup.close(); } catch (IOException ignored) { }
                    }
                }
            }
            try (ZipInputStream zip = new ZipInputStream(new BufferedInputStream(asset.createInputStream(), 1 << 16))) {
                return extract(to, store, job, new Entries() {
                    @Override public ZipEntry next() throws IOException {
                        return zip.getNextEntry();
                    }
                    @Override public InputStream open(ZipEntry e) {
                        // The caller closes what open() returns; the
                        // streaming reader itself must stay open.
                        return new java.io.FilterInputStream(zip) {
                            @Override public void close() { }
                        };
                    }
                }, space, symlinks);
            }
        }
    }

    /** Archive entries in order, each openable once. The streaming reader
     *  returns itself; the central-directory reader returns a fresh stream. */
    private interface Entries {
        ZipEntry next() throws IOException;
        InputStream open(ZipEntry e) throws IOException;
    }

    /**
     * Central-directory reader over a seekable channel. Reopening
     * /proc/self/fd for ZipFile can answer EACCES, and streaming local
     * headers reject TrollDecrypt entries whose local header declares
     * size 0 (the real size lives in a data descriptor and here). The
     * central directory carries every entry's method, compressed size and
     * local-header offset, which is all extraction needs.
     */
    private static final class CdEntries implements Entries {
        private static final class CdEntry extends ZipEntry {
            final int method;
            final long crc;
            final long size;
            final long compressedSize;
            final long localOffset;
            CdEntry(String name, int method, long crc, long size,
                    long compressedSize, long localOffset) {
                super(name);
                this.method = method;
                this.crc = crc;
                this.size = size;
                this.compressedSize = compressedSize;
                this.localOffset = localOffset;
            }
        }

        private final java.nio.channels.FileChannel channel;
        private final java.util.List<CdEntry> list = new java.util.ArrayList<>();
        private int at;

        CdEntries(java.nio.channels.FileChannel channel) throws IOException {
            this.channel = channel;
            long len = channel.size();
            if (len < 22) throw new IOException("not a zip");
            int tailLen = (int) Math.min(len, 22L + 65535L);
            byte[] tail = readAt(len - tailLen, tailLen);
            int eocd = -1;
            for (int i = tailLen - 22; i >= 0; i--) {
                if (le32(tail, i) == 0x06054b50L && i + 22 + le16(tail, i + 20) == tailLen) {
                    eocd = i;
                    break;
                }
            }
            if (eocd < 0) throw new IOException("no end of central directory");
            if (le16(tail, eocd + 4) != 0 || le16(tail, eocd + 6) != 0)
                throw new IOException("multi-disk archive");
            long count = le16(tail, eocd + 10);
            if (count != le16(tail, eocd + 8))
                throw new IOException("multi-disk archive");
            long cdSize = le32(tail, eocd + 12);
            long cdOffset = le32(tail, eocd + 16);
            if (count == 0xffff || cdSize == 0xffffffffL
                    || cdOffset == 0xffffffffL) {
                long locPos = len - tailLen + eocd - 20;
                if (locPos < 0) throw new IOException("no zip64 locator");
                byte[] loc = readAt(locPos, 20);
                if (le32(loc, 0) != 0x07064b50L) throw new IOException("bad zip64 locator");
                byte[] z64 = readAt(le64(loc, 8), 56);
                if (le32(z64, 0) != 0x06064b50L) throw new IOException("bad zip64 record");
                if (le32(z64, 16) != 0 || le32(z64, 20) != 0
                        || le64(z64, 24) != le64(z64, 32))
                    throw new IOException("multi-disk archive");
                count = le64(z64, 32);
                cdSize = le64(z64, 40);
                cdOffset = le64(z64, 48);
            }
            if (cdOffset < 0 || cdSize <= 0 || cdOffset > len || cdSize > len - cdOffset
                    || count <= 0 || count > cdSize / 46
                    // Bound retained metadata: beyond this the streaming
                    // reader, which keeps no per-entry state, takes over.
                    || count > 1_000_000)
                throw new IOException("central directory out of range");
            long nameBytes = 0;
            // Parse entry by entry: a crafted directory must not force an
            // allocation the size of the archive.
            long pos = cdOffset;
            long cdEnd = cdOffset + cdSize;
            for (long i = 0; i < count; i++) {
                if (pos + 46 > cdEnd) throw new IOException("bad central directory entry");
                byte[] cd = readAt(pos, 46);
                if (le32(cd, 0) != 0x02014b50L)
                    throw new IOException("bad central directory entry");
                int flags = le16(cd, 8);
                if ((flags & 1) != 0 || le16(cd, 34) != 0)
                    throw new IOException("encrypted or multi-disk entry");
                int method = le16(cd, 10);
                long crc = le32(cd, 16);
                long compressed = le32(cd, 20);
                long size = le32(cd, 24);
                int nameLen = le16(cd, 28);
                int extraLen = le16(cd, 30);
                int commentLen = le16(cd, 32);
                long localOffset = le32(cd, 42);
                if (nameLen == 0 || pos + 46L + nameLen + extraLen + commentLen > cdEnd
                        || (nameBytes += nameLen) > (64L << 20))
                    throw new IOException("bad central directory entry");
                byte[] rest = readAt(pos + 46, nameLen + extraLen + commentLen);
                int nameAt = 0;
                // ZIP64 extra field carries the real values, in order, for
                // whichever of size/compressed/offset are 0xffffffff.
                int extraAt = nameAt + nameLen;
                int extraEnd = extraAt + extraLen;
                for (int x = extraAt; x + 4 <= extraEnd; ) {
                    int tag = le16(rest, x);
                    int fieldLen = le16(rest, x + 2);
                    int v = x + 4;
                    if (fieldLen > extraEnd - v)
                        throw new IOException("bad extra field");
                    if (tag == 0x0001) {
                        int end = v + fieldLen;
                        if (size == 0xffffffffL) {
                            if (end - v < 8) throw new IOException("bad zip64 extra");
                            size = le64(rest, v); v += 8;
                        }
                        if (compressed == 0xffffffffL) {
                            if (end - v < 8) throw new IOException("bad zip64 extra");
                            compressed = le64(rest, v); v += 8;
                        }
                        if (localOffset == 0xffffffffL) {
                            if (end - v < 8) throw new IOException("bad zip64 extra");
                            localOffset = le64(rest, v);
                        }
                    }
                    x += 4 + fieldLen;
                }
                if (size < 0 || compressed < 0 || localOffset < 0
                        || localOffset > len - 30)
                    throw new IOException("entry out of range");
                String name = new String(rest, nameAt, nameLen, StandardCharsets.UTF_8);
                CdEntry e = new CdEntry(name, method, crc, size, compressed, localOffset);
                e.setSize(size);
                e.setCompressedSize(compressed);
                e.setCrc(crc);
                list.add(e);
                pos += 46L + nameLen + extraLen + commentLen;
            }
            // An understated count must not silently drop entries: any
            // further directory record after the declared ones is a
            // malformed archive, not padding.
            if (pos + 4 <= cdEnd && le32(readAt(pos, 4), 0) == 0x02014b50L)
                throw new IOException("more entries than declared");
            // Extract in
            // local-header order, as the streaming reader did, so a later
            // duplicate entry still wins over an earlier one.
            java.util.Collections.sort(list, new java.util.Comparator<CdEntry>() {
                @Override public int compare(CdEntry a, CdEntry b) {
                    return Long.compare(a.localOffset, b.localOffset);
                }
            });
        }

        @Override public ZipEntry next() {
            return at < list.size() ? list.get(at++) : null;
        }

        @Override public InputStream open(ZipEntry entry) throws IOException {
            CdEntry e = (CdEntry) entry;
            byte[] hdr = readAt(e.localOffset, 30);
            if (le32(hdr, 0) != 0x04034b50L || le16(hdr, 8) != e.method
                    || (le16(hdr, 6) & 1) != 0)
                throw new IOException("bad local header");
            long dataAt = e.localOffset + 30 + le16(hdr, 26) + le16(hdr, 28);
            if (dataAt > channel.size() || e.compressedSize > channel.size() - dataAt)
                throw new IOException("truncated entry");
            InputStream bounded = new InputStream() {
                private long pos = dataAt;
                private long left = e.compressedSize;
                @Override public int read() throws IOException {
                    byte[] one = new byte[1];
                    int n = read(one, 0, 1);
                    return n < 0 ? -1 : one[0] & 0xff;
                }
                @Override public int read(byte[] b, int off, int len) throws IOException {
                    if (left <= 0) return -1;
                    int want = (int) Math.min(len, left);
                    java.nio.ByteBuffer buf = java.nio.ByteBuffer.wrap(b, off, want);
                    int n = channel.read(buf, pos);
                    if (n < 0) throw new IOException("truncated entry");
                    pos += n;
                    left -= n;
                    return n;
                }
            };
            InputStream raw;
            final java.util.zip.Inflater inflater =
                    e.method == ZipEntry.DEFLATED ? new java.util.zip.Inflater(true) : null;
            if (e.method == ZipEntry.STORED) raw = bounded;
            else if (inflater != null)
                raw = new java.util.zip.InflaterInputStream(bounded, inflater, 1 << 16);
            else throw new IOException("unsupported compression method " + e.method);
            // ZipInputStream verified CRC and size at entry end; keep that
            // check here so a corrupt entry cannot install silently.
            return new java.io.FilterInputStream(raw) {
                private final java.util.zip.CRC32 crc = new java.util.zip.CRC32();
                private long total;
                private boolean done;
                @Override public int read() throws IOException {
                    int n = super.read();
                    if (n < 0) finish(); else { crc.update(n); total++; }
                    return n;
                }
                @Override public int read(byte[] b, int off, int len) throws IOException {
                    int n = super.read(b, off, len);
                    if (n < 0) finish();
                    else if (n > 0) { crc.update(b, off, n); total += n; }
                    return n;
                }
                @Override public void close() throws IOException {
                    try { super.close(); }
                    finally { if (inflater != null) inflater.end(); }
                }
                private void finish() throws IOException {
                    if (done) return;
                    done = true;
                    if (total != e.size || crc.getValue() != e.crc)
                        throw new IOException("entry CRC mismatch: " + e.getName());
                }
            };
        }

        private byte[] readAt(long pos, int len) throws IOException {
            if (pos < 0 || len < 0 || pos > channel.size() - len)
                throw new IOException("truncated archive");
            byte[] out = new byte[len];
            java.nio.ByteBuffer buf = java.nio.ByteBuffer.wrap(out);
            while (buf.hasRemaining()) {
                int n = channel.read(buf, pos + buf.position());
                if (n < 0) throw new IOException("truncated archive");
            }
            return out;
        }

        private static int le16(byte[] b, int at) {
            return (b[at] & 0xff) | ((b[at + 1] & 0xff) << 8);
        }
        private static long le32(byte[] b, int at) {
            return (b[at] & 0xffL) | ((b[at + 1] & 0xffL) << 8)
                    | ((b[at + 2] & 0xffL) << 16) | ((b[at + 3] & 0xffL) << 24);
        }
        private static long le64(byte[] b, int at) {
            return le32(b, at) | (le32(b, at + 4) << 32);
        }
    }

    private static int extract(File to, InstallJobs store, InstallJobs.Job job,
                               Entries entries0, IpaSpace space, IpaPayload.Symlinks symlinks) throws IOException {
        boolean any = false, payload = false;
        InstallJobs.Payload entries = new InstallJobs.Payload();
        File payloadRoot = new File(to.getCanonicalFile(), "Payload");
        Map<File, String> pendingSymlinks = new LinkedHashMap<>();
        final long progressMs = 350;
        long last = android.os.SystemClock.elapsedRealtime();
        byte[] buf = new byte[1 << 16];
        for (ZipEntry e; (e = entries0.next()) != null; ) {
            any = true;
            boolean isSymlink = symlinks.nextIsSymlink(e.getName());
            // macOS stores a file's extended attributes as ._NAME beside it, and the daemon counts
            // Payload/._Name.app as a second app: leave them out, as scripts/install-ipa.sh does.
            if (IpaPayload.sidecar(e.getName())) continue;
            File f = entries.entry(to, e.getName());
            if (f == null) continue;
            payload = true;
            if (e.isDirectory()) {
                pendingSymlinks.remove(f);
                space.entry();
                f.mkdirs();
                continue;
            }
            if (isSymlink) {
                String target;
                try (InputStream in = entries0.open(e)) {
                    target = readSymlinkTarget(in);
                }
                if (target != null && IpaPayload.symlinkTargetSafe(payloadRoot, f, target)) {
                    pendingSymlinks.put(f, target);
                }
                continue;
            }
            pendingSymlinks.remove(f);
            space.entry();
            f.getParentFile().mkdirs();
            try (InputStream in = entries0.open(e);
                 OutputStream out = new FileOutputStream(f)) {
                for (int n; (n = in.read(buf)) > 0; ) {
                    // Deflated entries can return a few hundred bytes per read. Group short
                    // reads into the same buffer, but still report progress on a slow provider.
                    while (n < buf.length && android.os.SystemClock.elapsedRealtime() - last < progressMs) {
                        int more = in.read(buf, n, buf.length - n);
                        if (more <= 0) break;
                        n += more;
                    }
                    space.beforeWrite(n);
                    out.write(buf, 0, n);
                    job.bytes += n;
                    long now = android.os.SystemClock.elapsedRealtime();
                    if (now - last >= progressMs) {
                        store.save(job, "unpacking", "");
                        last = now;
                    }
                }
            }
        }
        createSymlinks(payloadRoot, pendingSymlinks, space);
        space.check(0);
        return !any ? -1 : payload ? 0 : 1;
    }

    private static String readSymlinkTarget(InputStream zip) throws IOException {
        byte[] buf = new byte[4096];
        int total = 0;
        for (int n; total < buf.length && (n = zip.read(buf, total, buf.length - total)) > 0; ) {
            total += n;
        }
        if (total == 0 || zip.read() != -1) return null;
        return new String(buf, 0, total, StandardCharsets.UTF_8);
    }

    private static void createSymlinks(File payloadRoot, Map<File, String> pending,
                                      IpaSpace space) throws IOException {
        if (pending.isEmpty()) return;
        Path root = payloadRoot.toPath().toAbsolutePath().normalize();
        // Defer symlink creation until regular entries finish so extracted writes cannot traverse them.
        for (Map.Entry<File, String> entry : pending.entrySet()) {
            File linkFile = entry.getKey();
            File parent = linkFile.getParentFile();
            if (parent == null) continue;
            Path parentPath = parent.toPath().toAbsolutePath().normalize();
            if (hasSymlinkAncestor(parentPath, root)) continue;
            if (Files.exists(linkFile.toPath(), LinkOption.NOFOLLOW_LINKS)) continue;
            space.entry();
            parent.mkdirs();
            try {
                Os.symlink(entry.getValue(), linkFile.getPath());
            } catch (ErrnoException x) {
                throw new IOException("symlink " + linkFile.getName(), x);
            }
        }
    }

    private static boolean hasSymlinkAncestor(Path dir, Path root) {
        for (Path cur = dir; cur != null && cur.startsWith(root) && !cur.equals(root); cur = cur.getParent()) {
            if (Files.isSymbolicLink(cur)) return true;
        }
        return false;
    }

    private static boolean diskFull(Throwable error) {
        for (Throwable t = error; t != null; t = t.getCause()) {
            if (t instanceof ErrnoException && ((ErrnoException) t).errno == OsConstants.ENOSPC) return true;
        }
        return false;
    }

    /** A byte into the daemon's FIFO; nothing if nobody reads it (iOS not running yet). */
    private static void wake(File fifo) {
        signal(fifo, (byte)'\n');
    }

    static boolean quickAction(Context c, byte command) {
        return signal(new File(Device.PHONE.home(c), "quick-actions.fifo"), command);
    }

    static boolean checkNetwork(Context c, Device device) {
        return device.ios() && Device.current(c) == device && device.installed(c)
                && signal(new File(device.home(c), "quick-actions.fifo"), (byte)'D');
    }

    static boolean setOrientationLocked(Context c, Device device, boolean locked) {
        return device.ios() && Device.current(c) == device && device.installed(c)
                && signal(new File(device.home(c), "quick-actions.fifo"), (byte)(locked ? 'R' : 'r'));
    }

    private static boolean signal(File fifo, byte command) {
        try {
            FileDescriptor fd = Os.open(fifo.getPath(), OsConstants.O_WRONLY | OsConstants.O_NONBLOCK | OsConstants.O_NOFOLLOW, 0);
            try { return OsConstants.S_ISFIFO(Os.fstat(fd).st_mode) && Os.write(fd, new byte[]{command}, 0, 1) == 1; }
            finally { Os.close(fd); }
        } catch (ErrnoException | IOException e) {
            Log.i(TAG, "Guest FIFO unavailable: " + e.getMessage());
            return false;
        }
    }

    private static void toast(Context c, String text) {
        Log.w(TAG, text);
        new Handler(Looper.getMainLooper()).post(() -> Toast.makeText(c, text, Toast.LENGTH_LONG).show());
    }
}
