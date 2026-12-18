// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;

public final class InstallJobsTest {
    static void check(boolean ok) { if (!ok) throw new AssertionError(); }

    static void write(File f, String data) throws IOException {
        Files.createDirectories(f.getParentFile().toPath());
        Files.write(f.toPath(), data.getBytes(StandardCharsets.UTF_8));
    }

    static void shares(File home) throws IOException {
        InstallJobs store = new InstallJobs(home);
        String uuid = java.util.UUID.randomUUID().toString();
        String key = "install-" + uuid;
        String name = String.join("", java.util.Collections.nCopies(80, "包")) + ".TIPA";
        File preview = new File(store.shares, java.util.UUID.randomUUID() + ".part");
        File legacyPreview = new File(store.shares, java.util.UUID.randomUUID() + ".part");
        write(new File(preview, name), "preview");
        write(legacyPreview, "old");
        write(new File(new File(store.shares, key), name), "confirmed");
        store.discardPreviews();
        check(!preview.exists() && !legacyPreview.exists());
        check(store.claimShare(key).isFile());
        store = new InstallJobs(home); // killed before the first job write
        File file = store.claimShare(key);
        InstallJobs.Job job = store.resumeShare(key, file);
        check(job.name.equals(name) && job.id.endsWith(uuid));
        store.save(job, "unpacking", "");
        File partial = new File(store.inbox, job.id + ".part");
        write(new File(partial, "partial"), "x");
        store = new InstallJobs(home);
        store.recover();
        check(store.resumeShare(key, store.claimShare(key)).id.equals(job.id) && !partial.exists());
        store.save(job, "waiting", "");
        check(new File(store.inbox, job.id).mkdir());
        check(store.resumeShare(key, file) == null); // already published
        String old = "install-" + java.util.UUID.randomUUID() + "-Old.ipa";
        write(new File(store.shares, old), "old");
        InstallJobs.Job legacy = store.resumeShare(old, store.claimShare(old));
        check(legacy.name.equals("Old.ipa"));

        // Android stopped before removing the claimed sources. The guest finished the first job.
        File receipt = new File(store.inbox, ".results/" + job.id);
        write(receipt, "installed\ndev.example.reader");
        check(new File(store.inbox, job.id).delete());
        store.fail(legacy, null, "bad ZIP");
        for (int i = 0; i < 33; i++)
            store.fail(new InstallJobs.Job(InstallJobs.newId(), "newer.ipa"), null, "bad ZIP");

        // A regular file makes list() fail even when the test process can bypass permissions.
        File saved = new File(home, "saved-shares");
        Files.move(store.pendingShares.toPath(), saved.toPath());
        write(store.pendingShares, "unavailable");
        store.recover();
        check(receipt.isFile() && store.list().size() == 35);
        Files.delete(store.pendingShares.toPath());
        Files.move(saved.toPath(), store.pendingShares.toPath());

        // Recovery can trim history before GuestShare scans pending-shares on the next boot.
        store = new InstallJobs(home);
        store.recover();
        check(store.resumeShare(key, store.claimShare(key)) == null);
        check(store.resumeShare(old, store.claimShare(old)) == null);
        check(receipt.isFile() && store.list().size() == 34);
        InstallJobs.deletePart(new File(store.pendingShares, key));
        InstallJobs.deletePart(new File(store.pendingShares, old));
        store.recover();
        check(!receipt.exists() && store.list().size() == 32);
    }

    static void clipboard(File home) throws IOException {
        File apps = new File(home, "apps").getCanonicalFile();
        File selected = new File(home, "selection");
        String clip = java.util.UUID.randomUUID().toString().toUpperCase(java.util.Locale.ROOT);
        String assistant = java.util.UUID.randomUUID().toString();
        String metadata = ".com.apple.mobile_container_manager.metadata.plist";
        write(new File(new File(apps, clip), metadata), "dev.idroid.clip");
        write(new File(new File(apps, assistant), metadata), "dev.idroid.install");
        check(InstallJobs.clipboardCache(apps, selected) == null);
        // Old Clip before migration; Assistant after migration even if the old pipes survive.
        write(selected, "dev.idroid.clip\n" + clip);
        check(InstallJobs.clipboardCache(apps, selected).equals(new File(apps, clip + "/Library/Caches")));
        write(selected, "dev.idroid.install\n" + assistant);
        check(InstallJobs.clipboardCache(apps, selected).equals(new File(apps, assistant + "/Library/Caches")));
        write(selected, "dev.idroid.install\n" + clip);
        check(InstallJobs.clipboardCache(apps, selected) == null);
    }

    static void helper(File home) throws IOException {
        String[] parts = {"Info.plist", "Install", "PlugIns/Share.appex/Info.plist", "PlugIns/Share.appex/Share",
                "PlugIns/Folder.appex/Info.plist", "PlugIns/Folder.appex/Folder"};
        for (int omit = -1; omit < parts.length; omit++) {
            File apk = new File(home, "helper.zip");
            try (java.util.zip.ZipOutputStream out = new java.util.zip.ZipOutputStream(Files.newOutputStream(apk.toPath()))) {
                for (int i = 0; i < parts.length; i++) if (i != omit) {
                    out.putNextEntry(new java.util.zip.ZipEntry(InstallJobs.HELPER + parts[i]));
                    out.write(1);
                    out.closeEntry();
                }
            }
            try (java.util.zip.ZipFile zip = new java.util.zip.ZipFile(apk)) {
                check(InstallJobs.bundledHelper(zip) == (omit == -1));
            }
        }
    }

    static void metadata(File staging) throws IOException {
        String info = "Payload/Reader.app/Info.plist";
        check(InstallJobs.payloadFile(staging, "././" + info).equals(InstallJobs.payloadFile(staging, info)));
        check(InstallJobs.payloadFile(staging, "./Payload/") == null);
        check(InstallJobs.payloadFile(staging, "../" + info) == null);
        check(InstallJobs.payloadFile(staging, "/" + info) == null);
        for (String second : new String[]{info, "./" + info, "Payload/Other.app/Info.plist"}) {
            InstallJobs.Payload payload = new InstallJobs.Payload();
            payload.entry(staging, info);
            payload.entry(staging, "Payload/Reader.app/PlugIns/Share.appex/Info.plist");
            try {
                payload.entry(staging, second);
                throw new AssertionError("accepted a second application plist");
            } catch (IOException expected) { }
        }
    }

    private static void handoff(File home) {
        InstallJobs store = new InstallJobs(home);
        String id = InstallJobs.newId();
        File pending = new File(store.inbox, id);
        File claim = new File(home, "root/private/var/mobile/Library/iDroidInstallTransactions/" + id);
        check(!store.guestBusy());
        check(pending.mkdirs() && store.guestBusy());
        check(claim.mkdirs() && pending.renameTo(new File(claim, "input")));
        check(store.guestBusy());
        InstallJobs.deletePart(claim);
        check(!store.guestBusy());
    }

    public static void main(String[] args) throws Exception {
        File home = Files.createTempDirectory("ipa-job-test").toFile();
        try {
            handoff(new File(home, "handoff"));
            clipboard(home);
            helper(home);
            metadata(new File(home, "metadata"));
            shares(new File(home, "shares"));
            InstallJobs store = new InstallJobs(home);
            File staged = new File(store.inbox, "malformed.part");
            check(InstallJobs.payloadFile(staged, "iTunesMetadata.plist") == null);
            check(InstallJobs.payloadFile(staged, "Payload/Reader.app/Info.plist")
                    .equals(new File(staged, "Payload/Reader.app/Info.plist").getCanonicalFile()));
            for (String name : new String[]{"Payload/../.phase", "Payload/../Payload2/data", "Payload/../../other",
                    "./Payload/../.phase"}) {
                try {
                    InstallJobs.payloadFile(staged, name);
                    throw new AssertionError(name);
                } catch (IOException expected) { }
            }
            InstallJobs.Job large = new InstallJobs.Job(InstallJobs.newId(), "large.ipa");
            File failed = new File(store.inbox, large.id + ".part");
            write(new File(failed, "Payload/App.app/partial"), "partial");
            File badStatus = new File(home, "root/private/var/idroid/install-jobs/" + large.id + ".tmp");
            write(new File(badStatus, "busy"), "simulate unavailable status");
            try {
                store.fail(large, failed, "out of space");
                throw new AssertionError("expected a failed write");
            } catch (IOException expected) {
                check(!failed.exists());
            }
            InstallJobs.deletePart(badStatus);
            java.util.UUID request = java.util.UUID.randomUUID();
            String first = InstallJobs.newId(), second = InstallJobs.newId(request);
            check(second.endsWith("-" + request));
            check(first.compareTo(second) < 0);
            InstallJobs.Job a = new InstallJobs.Job(first, "更新\nReader.ipa");
            InstallJobs.Job b = new InstallJobs.Job(second, "Reader.ipa");
            File source = new File(home, "Download/Reader.ipa");
            File part = new File(store.inbox, first + ".part");
            File pending = new File(store.inbox, second);
            File claim = new File(home, "root/private/var/mobile/Library/iDroidInstallTransactions/" + second);
            File rollback = new File(claim, ".previous/Info.plist");
            File receipt = new File(store.inbox, ".results/" + second);
            write(source, "original");
            write(new File(part, "Payload/tmp"), "partial");
            write(new File(pending, "Payload/Reader.app/Info.plist"), "app");
            a.bytes = 32768;
            store.save(a, "unpacking", "");
            store.save(b, "waiting", "");
            File legacy = new File(store.inbox, "20250101-123456-888.part");
            check(legacy.mkdirs() && legacy.setLastModified(10000));
            // A bundled Clip copy has no IPA history record. Only an abandoned part expires.
            File clipPart = new File(store.inbox, InstallJobs.newId() + ".part");
            File clip = new File(store.inbox, InstallJobs.newId());
            for (File dir : new File[]{clipPart, clip}) {
                write(new File(dir, "Payload/Clip.app/Clip"), "helper");
                check(dir.setLastModified(10000));
            }
            File unrelated = new File(store.inbox, "other.part");
            check(unrelated.mkdirs() && unrelated.setLastModified(10000));
            // Emulate another process reopening the host while iOS is still offline.
            store = new InstallJobs(home);
            store.recover();
            check(!part.exists() && !legacy.exists() && unrelated.exists() && pending.exists());
            check(!clipPart.exists() && new File(clip, "Payload/Clip.app/Clip").isFile());
            check(store.list().size() == 2);
            InstallJobs pad = new InstallJobs(new File(home, "pad"));
            pad.save(new InstallJobs.Job(second, "Tablet.ipa"), "queued", "");
            pad.recover();
            check(pad.list().size() == 1 && pad.list().get(0).stage.equals("interrupted"));
            check(store.list().get(0).stage.equals("waiting"));
            check(store.list().get(1).stage.equals("interrupted"));
            check(store.list().get(1).bytes == 32768 && store.list().get(1).name.equals("更新 Reader.ipa"));
            File phase = new File(pending, ".phase");
            write(phase, "restoring");
            check(store.list().get(0).stage.equals("waiting"));
            write(phase, "installed");
            check(store.list().get(0).stage.equals("waiting"));
            // The daemon moves the entire input out of the inbox before its first receipt.
            check(claim.mkdirs() && pending.renameTo(new File(claim, "input")));
            store.recover();
            check(store.list().get(0).stage.equals("waiting"));
            write(rollback, "keep");
            for (String stage : new String[]{"checking","moving","registering","restoring","recovery","restored"}) {
                write(receipt, stage + "\nmessage");
                InstallJobs.Job updated = store.list().get(0);
                check(updated.id.equals(second) && updated.stage.equals(stage) && updated.detail.equals("message"));
                check(updated.finished() == stage.equals("restored"));
                check(store.list().get(1).stage.equals("interrupted"));
            }
            write(receipt, "installed\ndev.example.reader");
            InstallJobs.Job installed = store.list().get(0);
            check(installed.finished() && installed.id.equals(second)
                    && installed.stage.equals("installed") && installed.detail.equals("dev.example.reader"));
            InstallJobs.Job noResult = new InstallJobs.Job(InstallJobs.newId(), "missing.ipa");
            store.save(noResult, "waiting", "");
            check(store.list().get(0).stage.equals("unknown"));
            for (int i = 0; i < 35; i++) {
                InstallJobs.Job job = new InstallJobs.Job(InstallJobs.newId(), "test.ipa");
                store.save(job, "unpack_failed", "bad ZIP");
            }
            store.recover();
            check(rollback.exists() && receipt.exists() && source.exists());
            check(store.list().size() == 33);
            // Only the daemon retires a transaction. Its receipt survives until the next trim.
            InstallJobs.deletePart(claim);
            check(store.list().get(32).stage.equals("installed"));
            store.recover();
            check(store.list().size() == 32 && !receipt.exists());
            check(new String(Files.readAllBytes(source.toPath()), StandardCharsets.UTF_8).equals("original"));
            System.out.println("InstallJobsTest passed: offline, interruption, isolation, retention and cleanup");
        } finally {
            InstallJobs.deletePart(home);
        }
    }
}
