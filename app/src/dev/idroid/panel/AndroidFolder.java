// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import android.app.Activity;
import android.content.ContentResolver;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.database.Cursor;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.net.Uri;
import android.provider.DocumentsContract;
import android.provider.DocumentsContract.Document;
import android.util.Log;
import android.widget.Toast;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.io.BufferedInputStream;
import java.io.BufferedOutputStream;
import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.File;
import java.io.FileNotFoundException;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.util.concurrent.ArrayBlockingQueue;
import java.util.concurrent.RejectedExecutionException;
import java.util.concurrent.ThreadPoolExecutor;
import java.util.concurrent.TimeUnit;

/** Read-only bridge for the tree chosen by the user. The guest never supplies a URI. */
final class AndroidFolder {
    private static final int PICK = 0x4644;
    private static final int READ = Intent.FLAG_GRANT_READ_URI_PERMISSION;
    private static final String[] COLUMNS = { Document.COLUMN_DOCUMENT_ID, Document.COLUMN_DISPLAY_NAME,
            Document.COLUMN_MIME_TYPE, Document.COLUMN_SIZE, Document.COLUMN_LAST_MODIFIED };
    private static final ThreadPoolExecutor readers = new ThreadPoolExecutor(3, 3, 0, TimeUnit.SECONDS,
            new ArrayBlockingQueue<>(6));
    private static final java.util.EnumMap<Device, LocalSocket> active = new java.util.EnumMap<>(Device.class);

    private static SharedPreferences prefs(Context c) {
        return c.getSharedPreferences("shared-folders", Context.MODE_PRIVATE);
    }

    static void choose(Activity a, Device device) {
        String saved = prefs(a).getString(device.name(), null);
        Dialogs.Builder dialog = Dialogs.builder(a)
                .setTitle(R.string.folder_title)
                .setMessage(saved == null ? R.string.folder_detail : R.string.folder_title)
                .setPositiveButton(R.string.folder_choose, (d, i) -> {
                    Intent pick = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE)
                            .addFlags(READ | Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION);
                    try {
                        a.startActivityForResult(pick, PICK);
                    } catch (android.content.ActivityNotFoundException e) {
                        Toast.makeText(a, R.string.ipa_no_picker, Toast.LENGTH_LONG).show();
                    }
                }).setNegativeButton(android.R.string.cancel, null);
        if (saved != null) dialog.setNeutralButton(R.string.folder_stop, (d, i) -> set(a, device, null));
        Dialogs.Modal shown = dialog.show();
        if (saved != null) new Thread(() -> {
            Uri tree = Uri.parse(saved);
            Uri root = DocumentsContract.buildDocumentUriUsingTree(tree, DocumentsContract.getTreeDocumentId(tree));
            try (Cursor c = a.getContentResolver().query(root, new String[]{Document.COLUMN_DISPLAY_NAME}, null, null, null)) {
                if (c != null && c.moveToFirst()) {
                    String message = a.getString(R.string.folder_selected, c.getString(0));
                    a.runOnUiThread(() -> shown.setMessage(message));
                    return;
                }
            } catch (SecurityException | IllegalArgumentException e) {
                Log.i("iDroid", "Shared folder unavailable");
            }
            a.runOnUiThread(() -> shown.setMessage(a.getString(R.string.folder_failed)));
        }, "Shared folder name").start();
    }

    static void picked(Activity a, int request, int result, Intent data) {
        if (request != PICK || result != Activity.RESULT_OK || data == null || data.getData() == null) return;
        Uri tree = data.getData();
        if (!DocumentsContract.isTreeUri(tree)) return;
        try {
            a.getContentResolver().takePersistableUriPermission(tree, READ);
            set(a, Device.current(a), tree.toString());
            Toast.makeText(a, R.string.folder_ready, Toast.LENGTH_LONG).show();
        } catch (SecurityException e) {
            Toast.makeText(a, R.string.folder_failed, Toast.LENGTH_LONG).show();
        }
    }

    private static void set(Context c, Device device, String tree) {
        SharedPreferences p = prefs(c);
        String old = p.getString(device.name(), null);
        p.edit().putString(device.name(), tree).apply();
        if (tree == null) stop(device);
        else new Thread(() -> start(c, device), "Start shared folder").start();
        if (old != null && !p.getAll().containsValue(old)) {
            try { c.getContentResolver().releasePersistableUriPermission(Uri.parse(old), READ); }
            catch (SecurityException e) { Log.i("iDroid", "Folder permission already revoked"); }
        }
    }

    static synchronized void stop(Device device) {
        LocalSocket socket = active.remove(device);
        if (socket == null) return;
        // Wake accept on the listening descriptor. The listener thread owns close.
        try {
            android.system.Os.shutdown(socket.getFileDescriptor(), android.system.OsConstants.SHUT_RDWR);
        } catch (android.system.ErrnoException e) {
            Log.w("iDroid", "Cannot shut down folder listener", e);
        }
    }

    static synchronized void start(Context context, Device device) {
        if (!device.ios()) return;
        Context app = context.getApplicationContext();
        String saved = prefs(app).getString(device.name(), null);
        if (saved == null || !app.getContentResolver().getPersistedUriPermissions().stream()
                .anyMatch(p -> p.isReadPermission() && saved.equals(p.getUri().toString()))) {
            stop(device);
            return;
        }
        File home = device.home(app);
        File path = new File(home, "folder.sock");
        if (active.containsKey(device) && path.exists()) return;
        stop(device);
        if (GuestFiles.copy(app, InstallJobs.HELPER + "PlugIns/Folder.appex/",
                new File(home, "folder-provider")) == 0) return;
        path.delete();
        LocalSocket socket = new LocalSocket(LocalSocket.SOCKET_STREAM);
        LocalServerSocket server;
        try {
            socket.bind(new LocalSocketAddress(path.getPath(), LocalSocketAddress.Namespace.FILESYSTEM));
            server = new LocalServerSocket(socket.getFileDescriptor());
        } catch (IOException e) {
            try { socket.close(); } catch (IOException close) { e.addSuppressed(close); }
            Log.e("iDroid", "Cannot start Android folder listener", e);
            return;
        }
        active.put(device, socket);
        new Thread(() -> {
            try {
                for (;;) {
                    LocalSocket client = server.accept();
                    try {
                        readers.execute(() -> serve(app, device, client));
                    } catch (RejectedExecutionException busy) {
                        try { client.close(); } catch (IOException e) { Log.w("iDroid", "Closing excess client", e); }
                    }
                }
            } catch (IOException e) {
                synchronized (AndroidFolder.class) {
                    if (active.remove(device, socket)) Log.e("iDroid", "Android folder listener stopped", e);
                }
            } finally {
                try { socket.close(); } catch (IOException e) { Log.w("iDroid", "Closing folder listener", e); }
            }
        }, "Android folder").start();
    }

    private static void frame(DataOutputStream out, byte[] bytes) throws IOException {
        out.writeInt(bytes.length);
        out.write(bytes);
    }

    private static void serve(Context app, Device device, LocalSocket peer) {
        try (LocalSocket socket = peer) {
            socket.setSoTimeout(5000);
            DataInputStream in = new DataInputStream(new BufferedInputStream(socket.getInputStream()));
            DataOutputStream out = new DataOutputStream(new BufferedOutputStream(socket.getOutputStream()));
            int length = in.readInt();
            if (length < 1 || length > 65536) return;
            byte[] bytes = new byte[length];
            in.readFully(bytes);
            String saved = prefs(app).getString(device.name(), null);
            if (saved == null) {
                frame(out, "{\"error\":\"offline\"}".getBytes(StandardCharsets.UTF_8));
            } else {
                JSONObject request = new JSONObject(new String(bytes, StandardCharsets.UTF_8));
                try {
                    respond(app, device, saved, request, out);
                } catch (FileNotFoundException e) {
                    frame(out, "{\"error\":\"missing\"}".getBytes(StandardCharsets.UTF_8));
                }
            }
            out.flush();
        } catch (IOException | JSONException | RuntimeException e) {
            Log.w("iDroid", "Folder request failed: " + e.getClass().getSimpleName());
        }
    }

    // Resolve every component by enumerating the selected tree. A fabricated document ID
    // cannot select an unrelated document, even if Android has another grant for it.
    private static void respond(Context app, Device device, String saved, JSONObject request,
                                DataOutputStream out) throws IOException, JSONException {
        Uri tree = Uri.parse(saved);
        ContentResolver resolver = app.getContentResolver();
        String op = request.getString("op");
        JSONArray path = request.getJSONArray("path");
        String id = DocumentsContract.getTreeDocumentId(tree);
        if (path.length() == 0 && "item".equals(op)) {
            Uri root = DocumentsContract.buildDocumentUriUsingTree(tree, id);
            try (Cursor c = resolver.query(root, new String[]{Document.COLUMN_MIME_TYPE}, null, null, null)) {
                if (c == null || !c.moveToFirst() || !Document.MIME_TYPE_DIR.equals(c.getString(0)))
                    throw new FileNotFoundException();
            } catch (FileNotFoundException | SecurityException | IllegalArgumentException e) {
                frame(out, "{\"error\":\"offline\"}".getBytes(StandardCharsets.UTF_8));
                return;
            }
        }
        JSONObject item = new JSONObject().put("name", "Android").put("folder", true);
        for (int i = 0; i < path.length(); i++) {
            String child = path.getString(i);
            item = children(resolver, tree, id, child).getJSONObject(0);
            id = child;
        }
        JSONObject result = new JSONObject().put("item", item);
        if ("list".equals(op)) result.put("children", children(resolver, tree, id, null));
        if (!"get".equals(op)) {
            frame(out, result.toString().getBytes(StandardCharsets.UTF_8));
            return;
        }
        if (item.getBoolean("folder")) throw new FileNotFoundException();
        try (InputStream source = resolver.openInputStream(DocumentsContract.buildDocumentUriUsingTree(tree, id))) {
            if (source == null) throw new FileNotFoundException();
            frame(out, result.toString().getBytes(StandardCharsets.UTF_8));
            byte[] buffer = new byte[65536];
            for (int n; (n = source.read(buffer)) != -1; ) {
                if (!saved.equals(prefs(app).getString(device.name(), null))) throw new IOException("revoked");
                out.writeInt(n);
                out.write(buffer, 0, n);
            }
            out.writeInt(0);
        }
    }

    private static JSONArray children(ContentResolver resolver, Uri tree, String parent, String wanted)
            throws IOException, JSONException {
        Uri uri = DocumentsContract.buildChildDocumentsUriUsingTree(tree, parent);
        JSONArray rows = new JSONArray();
        try (Cursor c = resolver.query(uri, COLUMNS, null, null, null)) {
            if (c == null) throw new IOException("No directory listing");
            while (c.moveToNext()) {
                String id = c.getString(0);
                if (wanted != null && !wanted.equals(id)) continue;
                JSONObject entry = new JSONObject().put("id", id).put("name", c.getString(1))
                        .put("folder", Document.MIME_TYPE_DIR.equals(c.getString(2)));
                if (!c.isNull(3)) entry.put("size", c.getLong(3));
                if (!c.isNull(4)) entry.put("modified", c.getLong(4));
                rows.put(entry);
                if (wanted != null) return rows;
            }
        }
        if (wanted != null) throw new FileNotFoundException();
        return rows;
    }
}
