// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.StandardCopyOption;
import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.Date;
import java.util.HashSet;
import java.util.List;
import java.util.Locale;
import java.util.Set;
import java.util.UUID;

final class InstallJobs {
    private static final String STAMP = "[0-9]{8}-[0-9]{6}-[0-9]{3}";
    private static final String ID = STAMP + "-[0-9a-f-]{36}";
    final File home, inbox;
    final File shares, pendingShares;
    private final File jobs, results, transactions;

    InstallJobs(File home) {
        this.home = home;
        inbox = new File(home, "root/private/var/mobile/Media/iDroidInbox");
        shares = new File(inbox.getParentFile(), "iDroidShare");
        pendingShares = new File(home, "pending-shares");
        transactions = new File(home, "root/private/var/mobile/Library/iDroidInstallTransactions");
        jobs = new File(home, "root/private/var/idroid/install-jobs");
        results = new File(inbox, ".results");
    }

    private static final String UUID_PATTERN = "[0-9a-f]{8}-(?:[0-9a-f]{4}-){3}[0-9a-f]{12}";
    private static final String SHARE_KEY = "(?s)install-" + UUID_PATTERN + "(-.+)?";
    private static final int UUID_LENGTH = 36;
    private static final int REQUEST_LENGTH = "install-".length() + UUID_LENGTH;

    private static String requestUuid(String key) {
        return key.substring("install-".length(), REQUEST_LENGTH);
    }

    // Called only after the previous guest has stopped. No preview can still be active.
    void discardPreviews() {
        File[] files = shares.listFiles();
        if (files != null) for (File file : files)
            if (file.getName().matches(UUID_PATTERN + "\\.part")) deletePart(file);
    }

    static boolean packageName(String name) {
        String lower = name.toLowerCase(Locale.ROOT);
        return lower.endsWith(".ipa") || lower.endsWith(".tipa");
    }

    // Keep the original request outside the guest root until extraction has a durable outcome.
    // Assistant 11 sent a single install-UUID-filename file instead of a directory.
    File claimShare(String key) throws IOException {
        if (!key.matches(SHARE_KEY)) return null;
        File entry = new File(pendingShares, key);
        if (!Files.exists(entry.toPath(), LinkOption.NOFOLLOW_LINKS)) {
            File source = new File(shares, key);
            if (!Files.exists(source.toPath(), LinkOption.NOFOLLOW_LINKS)) return null;
            Files.createDirectories(pendingShares.toPath());
            Files.move(source.toPath(), entry.toPath(), StandardCopyOption.ATOMIC_MOVE);
        }
        File file = entry;
        if (key.length() == REQUEST_LENGTH && Files.isDirectory(entry.toPath(), LinkOption.NOFOLLOW_LINKS)) {
            File[] children = entry.listFiles();
            if (children == null) throw new IOException("Cannot read shared package directory");
            if (children.length == 1) file = children[0];
        }
        if (packageName(file.getName()) && Files.isRegularFile(file.toPath(), LinkOption.NOFOLLOW_LINKS))
            return file;
        deletePart(entry);
        return null;
    }

    Job resumeShare(String key, File file) throws IOException {
        String uuid = requestUuid(key);
        for (Job job : list()) {
            if (!job.id.endsWith(uuid)) continue;
            if (published(job.id) || !("queued".equals(job.stage) || "unpacking".equals(job.stage)
                    || "interrupted".equals(job.stage) || "waiting".equals(job.stage))) return null;
            deletePart(new File(inbox, job.id + ".part"));
            return new Job(job.id, job.name);
        }
        return new Job(newId(UUID.fromString(uuid)), key.length() == REQUEST_LENGTH
                ? file.getName() : key.substring(REQUEST_LENGTH + 1));
    }

    static final class Job {
        final String id, name;
        String stage, detail;
        long bytes;
        Job(String id, String name) {
            this.id = id;
            this.name = name;
            stage = "queued";
            detail = "";
        }

        boolean finished() {
            switch (stage) {
                case "installed": case "restored": case "failed": case "invalid":
                case "unpack_failed": case "interrupted": case "unknown": return true;
                default: return false;
            }
        }
    }

    private static long lastId;

    static String newId() {
        return newId(UUID.randomUUID());
    }

    static synchronized String newId(UUID uuid) {
        // 同一批多个包可能在一毫秒内入队。保留选择顺序，尤其是相同应用的连续更新。
        lastId = Math.max(System.currentTimeMillis(), lastId + 1);
        return new SimpleDateFormat("yyyyMMdd-HHmmss-SSS", Locale.ROOT).format(new Date(lastId))
                + "-" + uuid;
    }

    private static String clean(String s) {
        if (s == null) return "";
        return s.substring(0, Math.min(s.length(), 300)).replaceAll("\\p{Cntrl}", " ");
    }

    void save(Job job, String stage, String detail) throws IOException {
        Files.createDirectories(jobs.toPath());
        job.stage = stage;
        job.detail = clean(detail);
        File tmp = new File(jobs, job.id + ".tmp");
        String value = clean(job.name) + "\n" + job.bytes + "\n" + stage + "\n" + job.detail;
        Files.deleteIfExists(tmp.toPath());
        Files.write(tmp.toPath(), value.getBytes(StandardCharsets.UTF_8), java.nio.file.StandardOpenOption.CREATE_NEW);
        Files.move(tmp.toPath(), new File(jobs, job.id).toPath(), StandardCopyOption.ATOMIC_MOVE);
    }

    // 先释放解包空间，再写失败记录。磁盘已满时，状态写入本身也可能失败。
    void fail(Job job, File staging, String reason) throws IOException {
        if (staging != null) deletePart(staging);
        save(job, "unpack_failed", reason);
    }

    // Match the daemon's LaunchServices decision, even when both clients have cached pipes.
    static File clipboardCache(File apps, File selected) throws IOException {
        String[] fields = read(selected).split("\n", -1);
        if (fields.length != 2 || !("dev.idroid.install".equals(fields[0]) || "dev.idroid.clip".equals(fields[0]))
                || !fields[1].toLowerCase(Locale.ROOT).matches(UUID_PATTERN)) return null;
        File container = new File(apps, fields[1]);
        File dir = new File(container, "Library/Caches");
        if (!dir.equals(dir.getCanonicalFile())) return null;
        File metadata = new File(container, ".com.apple.mobile_container_manager.metadata.plist");
        if (!metadata.isFile() || metadata.length() > 65536 || !metadata.equals(metadata.getCanonicalFile())) return null;
        String record = new String(Files.readAllBytes(metadata.toPath()), StandardCharsets.ISO_8859_1);
        return record.contains(fields[0]) ? dir : null;
    }

    static final String HELPER = "assets/share/Payload/Install.app/";

    static boolean bundledHelper(java.util.zip.ZipFile apk) {
        for (String file : new String[]{"Info.plist", "Install", "PlugIns/Share.appex/Info.plist", "PlugIns/Share.appex/Share",
                "PlugIns/Folder.appex/Info.plist", "PlugIns/Folder.appex/Folder"}) {
            java.util.zip.ZipEntry entry = apk.getEntry(HELPER + file);
            if (entry == null || entry.isDirectory() || entry.getSize() <= 0) return false;
        }
        return true;
    }

    // Only the application's own Info.plist counts, never an embedded extension's.
    static final class Payload {
        private boolean metadata;

        File entry(File staging, String name) throws IOException {
            File file = payloadFile(staging, name);
            if (file != null && file.getName().equals("Info.plist") && file.getParentFile().getName().endsWith(".app")
                    && file.getParentFile().getParentFile().equals(new File(staging.getCanonicalFile(), "Payload"))) {
                if (metadata) throw new IOException("Multiple application Info.plist entries");
                metadata = true;
            }
            return file;
        }
    }

    static File payloadFile(File staging, String name) throws IOException {
        // A repacked IPA can mix Payload/ and ./Payload/ entries. Strip only leading
        // current-directory components, before the containment and duplicate checks.
        int start = 0;
        while (name.startsWith("./", start)) start += 2;
        name = name.substring(start);
        if (!name.startsWith("Payload/") || name.equals("Payload/")) return null;
        File root = new File(staging.getCanonicalFile(), "Payload");
        File file = new File(staging, name).getCanonicalFile();
        if (!file.getPath().startsWith(root.getPath() + File.separator))
            throw new IOException("Invalid IPA payload path");
        return file;
    }

    private static String read(File f) throws IOException {
        if (!Files.isRegularFile(f.toPath(), LinkOption.NOFOLLOW_LINKS)) return "";
        byte[] buf = new byte[4096];
        int n = 0;
        try (InputStream in = Files.newInputStream(f.toPath(), LinkOption.NOFOLLOW_LINKS)) {
            while (n < buf.length) {
                int i = in.read(buf, n, buf.length - n);
                if (i <= 0) break;
                n += i;
            }
        }
        return new String(buf, 0, n, StandardCharsets.UTF_8);
    }

    // Check in handoff order: the daemon creates the transaction before moving the inbox entry.
    private boolean published(String id) {
        return new File(inbox, id).isDirectory() || new File(transactions, id).isDirectory();
    }

    // The Android worker may be done while the guest is still registering the bundle.
    // Check the inbox first so a claim moving into transactions cannot slip between scans.
    boolean guestBusy() {
        for (File dir : new File[]{inbox, transactions}) {
            File[] entries = dir.listFiles();
            if (entries == null) {
                if (dir.exists()) return true;
                continue;
            }
            for (File entry : entries) {
                String name = entry.getName();
                if (!name.startsWith(".") && !name.endsWith(".part") && entry.isDirectory()) return true;
            }
        }
        return false;
    }

    List<Job> list() {
        List<Job> all = new ArrayList<>();
        String[] ids = jobs.list();
        if (ids == null) return all;
        Arrays.sort(ids, Collections.reverseOrder());
        for (String id : ids) {
            if (!id.matches(ID)) continue;
            try {
                String[] row = read(new File(jobs, id)).split("\n", 4);
                if (row.length != 4) continue;
                Job j = new Job(id, row[0]);
                j.bytes = Long.parseLong(row[1]);
                j.stage = row[2];
                j.detail = row[3];
                if ("waiting".equals(j.stage)) {
                    boolean pending = new File(inbox, id + ".part").isDirectory() || published(id);
                    String[] receipt = read(new File(results, id)).split("\n", 2);
                    if (receipt.length == 2) {
                        j.stage = receipt[0];
                        j.detail = clean(receipt[1]);
                    }
                    // The guest writes the final receipt before retiring its entry.
                    if (!pending && !j.finished()) j.stage = "unknown";
                }
                all.add(j);
            } catch (IOException | NumberFormatException ignored) { }
        }
        return all;
    }

    // 仅由唯一解包线程在任务之间执行，禁止清理 iOS 正在安装或等待恢复的完整目录。
    void recover() throws IOException {
        // Android can stop after publishing a job but before removing the claimed source.
        // GuestShare will offer it again on startup. Keep the job and receipt for resumeShare.
        String[] keys = pendingShares.list();
        boolean canTrim = keys != null || Files.notExists(pendingShares.toPath(), LinkOption.NOFOLLOW_LINKS);
        Set<String> claimed = new HashSet<>();
        if (keys != null) for (String key : keys)
            if (key.matches(SHARE_KEY)) claimed.add(requestUuid(key));

        int keep = 0;
        for (Job j : list()) {
            File part = new File(inbox, j.id + ".part");
            if ("queued".equals(j.stage) || "unpacking".equals(j.stage) ||
                    ("waiting".equals(j.stage) && part.isDirectory())) {
                if (published(j.id)) save(j, "waiting", "");
                else {
                    deletePart(part);
                    save(j, "interrupted", "");
                }
            }
            if (canTrim && j.finished() && ++keep > 32 && !published(j.id)
                    && !claimed.contains(j.id.substring(j.id.length() - UUID_LENGTH))) {
                Files.deleteIfExists(new File(jobs, j.id).toPath());
                Files.deleteIfExists(new File(results, j.id).toPath());
            }
        }
        File[] files = inbox.listFiles();
        if (files != null) for (File f : files) {
            if (f.getName().matches(STAMP + "(-[0-9a-f-]{36})?\\.part") &&
                    System.currentTimeMillis() - f.lastModified() > 86400000L) deletePart(f);
        }
    }

    static void deletePart(File f) {
        if (Files.isDirectory(f.toPath(), LinkOption.NOFOLLOW_LINKS)) {
            File[] children = f.listFiles();
            if (children != null) for (File ch : children) deletePart(ch);
        }
        f.delete();
    }
}
