// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import android.app.Activity;
import android.content.ActivityNotFoundException;
import android.content.Intent;
import android.net.Uri;
import android.provider.DocumentsContract;
import android.widget.Toast;

import java.io.BufferedReader;
import java.io.File;
import java.io.IOException;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.util.Arrays;
import java.util.concurrent.atomic.AtomicBoolean;

/** Settings actions for the Mac's Downloads folder. Extraction never starts an app. */
final class MacApps {
    private static final AtomicBoolean busy = new AtomicBoolean();

    private MacApps() {}

    static boolean extracting() {
        return busy.get();
    }

    static void downloads(Activity a) {
        if (IosFiles.macDownloads(a) != null) {
            Uri uri = DocumentsContract.buildDocumentUri(IosFiles.AUTHORITY, IosFiles.MAC_DOWNLOADS + ":");
            try {
                a.startActivity(new Intent(Intent.ACTION_VIEW)
                        .setDataAndType(uri, DocumentsContract.Document.MIME_TYPE_DIR)
                        .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION));
                return;
            } catch (ActivityNotFoundException | SecurityException ignored) {
                // Some phones have no file manager that accepts a directory URI.
            }
        }
        message(a, R.string.files_mac_downloads, a.getString(R.string.mac_downloads_help));
    }

    static String[] images(File downloads) {
        if (downloads == null) return null;
        String[] names = downloads.list((dir, name) ->
                !name.startsWith(".") && name.regionMatches(true, name.length() - 4, ".dmg", 0, 4)
                && Files.isRegularFile(new File(dir, name).toPath(), LinkOption.NOFOLLOW_LINKS));
        if (names != null) Arrays.sort(names, String.CASE_INSENSITIVE_ORDER);
        return names;
    }

    static void choose(Activity a) {
        if (extracting()) {
            Toast.makeText(a, R.string.mac_dmg_busy, Toast.LENGTH_SHORT).show();
            return;
        }
        new Thread(() -> {
            String[] names = images(IosFiles.macDownloads(a));
            a.runOnUiThread(() -> {
                if (a.isFinishing() || a.isDestroyed() || Device.current(a) != Device.MAC) return;
                if (names == null) {
                    message(a, R.string.files_mac_downloads, a.getString(R.string.mac_downloads_help));
                    return;
                }
                Dialogs.Builder picker = Dialogs.builder(a).setTitle(R.string.mac_dmg)
                        .setNegativeButton(android.R.string.cancel, null);
                if (names.length == 0) {
                    picker.setMessage(R.string.mac_dmg_none)
                            .setPositiveButton(R.string.files_mac_downloads, (d, w) -> downloads(a));
                } else {
                    picker.setMessage(R.string.mac_dmg_pick)
                            .setItems(names, (d, which) -> extract(a, names[which]));
                }
                picker.show();
            });
        }, "mac-downloads").start();
    }

    private static void message(Activity a, int title, String body) {
        Dialogs.builder(a).setTitle(title).setMessage(body)
                .setPositiveButton(android.R.string.ok, null).show();
    }

    private static void extract(Activity a, String name) {
        if (!busy.compareAndSet(false, true)) {
            Toast.makeText(a, R.string.mac_dmg_busy, Toast.LENGTH_SHORT).show();
            return;
        }
        Dialogs.Modal progress = Dialogs.builder(a).setTitle(R.string.mac_dmg)
                .setMessage(a.getString(R.string.mac_dmg_working, name)).show();
        File tool = new File(a.getApplicationInfo().nativeLibraryDir, "libfwprep.so");
        File home = Device.MAC.home(a);
        Installer.enqueue(() -> {
            int result;
            try {
                result = unpack(tool, home, name);
            } catch (RuntimeException e) {
                result = R.string.mac_dmg_failed;
            } finally {
                busy.set(false);
            }
            if (result == R.string.mac_dmg_done) {
                Uri children = DocumentsContract.buildChildDocumentsUri(IosFiles.AUTHORITY,
                        IosFiles.MAC_DOWNLOADS + ":");
                a.getContentResolver().notifyChange(children, null, false);
            }
            String body = a.getString(result, name.substring(0, name.length() - 4));
            a.runOnUiThread(() -> {
                if (a.isFinishing() || a.isDestroyed()) {
                    Toast.makeText(a.getApplicationContext(), body, Toast.LENGTH_LONG).show();
                    return;
                }
                progress.dismiss();
                message(a, R.string.mac_dmg, body);
            });
        });
    }

    static int unpack(File tool, File home, String name) {
        try {
            Process p = new ProcessBuilder(tool.getPath(), "mac-apps", home.getPath(), name)
                    .redirectErrorStream(true).start();
            String status;
            try (BufferedReader in = new BufferedReader(
                    new InputStreamReader(p.getInputStream(), StandardCharsets.UTF_8))) {
                status = in.readLine();
                while (in.readLine() != null) { }
            }
            if (p.waitFor() == 0) return R.string.mac_dmg_done;
            if ("dmg exists".equals(status)) return R.string.mac_dmg_exists;
            if ("dmg unsupported".equals(status)) return R.string.mac_dmg_unsupported;
            if ("dmg empty".equals(status)) return R.string.mac_dmg_no_apps;
            if ("dmg space".equals(status)) return R.string.mac_dmg_space;
        } catch (IOException ignored) {
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
        return R.string.mac_dmg_failed;
    }
}
