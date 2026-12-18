// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.content.ContentResolver;
import android.content.ContentValues;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.net.Uri;
import android.os.FileObserver;
import android.os.Handler;
import android.os.HandlerThread;
import android.provider.MediaStore;
import android.util.Log;
import android.webkit.MimeTypeMap;

import java.io.File;
import java.io.FileFilter;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Locale;
import java.util.Map;
import java.util.Set;

/**
 * iOS to Android, for any file: iOS's Files app has a folder "Send to Android" in On My iPhone
 * (made here once iOS has made On My iPhone); what is saved or moved there (Share > Save to
 * Files, from any app) goes to Android's Download/iOS folder, is taken out of the folder, and is
 * announced with a notification that opens it. A look every few seconds, for the life of the
 * app's process; a file is taken once its writer has closed it (sendFolder) and it has held
 * for one look. It is removed only if it did not change while it was copied. Safari's
 * downloads are copied there as well (copyDownloads). Each look also tells Android when the
 * Files roots change (IosFiles.rootsChanged).
 */
final class SendToAndroid {
    private static final String TAG = "iDroid";
    static final String FOLDER = "Send to Android";
    private static final long PERIOD_MS = 3000;
    private static final String CHANNEL = "ios-files";
    private static final FileFilter REGULAR_FILES = File::isFile;
    private static SendToAndroid instance;

    private final Context context;
    private final Map<String, String> sizes = new HashMap<>();  // path: "size time" at the last look
    private final Runnable lookTask = this::look;
    private Handler handler;
    private String roots;  // IosFiles.rootsState at the last look
    private SharedPreferences prefs;
    private Device lastDownloadsDevice;
    private String sinceKey, doneKey;
    private File lastStorage, sendDir, downloadsDir;

    private SendToAndroid(Context c) {
        context = c.getApplicationContext();
    }

    static synchronized void start(Context c) {
        if (instance != null) return;
        instance = new SendToAndroid(c);
        HandlerThread t = new HandlerThread("send-to-android");
        t.start();
        instance.handler = new Handler(t.getLooper());
        instance.handler.post(instance.lookTask);
    }

    private static String version(File f) {
        return f.length() + " " + f.lastModified();
    }

    /** Whether f has held its size and time since the last look (and is not empty, for a download). */
    private boolean settled(File f) {
        String now = version(f);
        String before = sizes.put(f.getPath(), now);
        return now.equals(before);
    }

    /**
     * A file in Send to Android is taken only on a positive sign that its writer is done: a
     * close after writing or a move into the folder (inotify, which sees every writer: iOS's
     * processes and Android apps writing through IosFiles alike), with no write since. A file
     * that was there before the watch began has had no such sign; it is taken only once it has
     * not changed for QUIET_MS.
     */
    private static final long QUIET_MS = 5 * 60_000L;
    private final Set<String> closed = Collections.synchronizedSet(new HashSet<>());
    private FileObserver watch;
    private String watched;  // the folder watch looks at
    private long watchedSince;

    @SuppressWarnings("deprecation")  // FileObserver(String): FileObserver(File) is Android 10's
    private void watch(File dir) {
        if (dir.getPath().equals(watched)) return;
        if (watch != null) watch.stopWatching();
        closed.clear();
        watched = dir.getPath();
        watchedSince = System.currentTimeMillis();
        watch = new FileObserver(watched, FileObserver.CLOSE_WRITE | FileObserver.MOVED_TO | FileObserver.MODIFY
                | FileObserver.CREATE | FileObserver.MOVED_FROM | FileObserver.DELETE
                | FileObserver.DELETE_SELF | FileObserver.MOVE_SELF) {
            @Override
            public void onEvent(int event, String name) {
                if ((event & (FileObserver.DELETE_SELF | FileObserver.MOVE_SELF)) != 0) {
                    // The folder itself went (deleted or renamed in Files): the next look makes
                    // it again and watches the new one.
                    handler.post(() -> unwatch());
                    return;
                }
                if (name == null) return;
                if ((event & (FileObserver.CLOSE_WRITE | FileObserver.MOVED_TO)) != 0) closed.add(name);
                else closed.remove(name);  // written to, made, moved away or deleted: not done
            }
        };
        watch.startWatching();
    }

    private void unwatch() {
        if (watch != null) watch.stopWatching();
        watch = null;
        watched = null;
        closed.clear();
    }

    private boolean done(File f) {
        // An Android app writing through IosFiles (a document it made, then opened to save into)
        // is not done until it closes the descriptor, whatever closes came before.
        if (IosFiles.writing(f)) return false;
        // A document made here but not yet saved into (IosFiles.createDocument) is empty, not
        // finished; another empty file, closed, is sent like any.
        if (f.length() == 0 && IosFiles.placeholder(f)) return false;
        if (closed.contains(f.getName())) return true;
        return f.lastModified() < watchedSince && System.currentTimeMillis() - f.lastModified() >= QUIET_MS;
    }

    private void look() {
        try {
            lookOnce();
        } catch (RuntimeException e) {
            Log.w(TAG, "send to Android: look failed", e);
        }
        handler.postDelayed(lookTask, PERIOD_MS);
    }

    private void lookOnce() {
        // The transfers need MediaStore's Download collection (Android 10); the roots' refresh does not.
        if (android.os.Build.VERSION.SDK_INT >= 29) {
            Device device = Device.current(context);  // one device for the whole look
            File storage = device.ios() ? IosFiles.localStorage(context, device) : null;
            refreshRoots(IosFiles.rootsState(context, device, storage));
            if (SendToAndroidState.shouldUnwatch(watched != null, lastStorage, storage)) unwatch();
            if (storage != null) {
                if (!storage.equals(lastStorage)) {
                    lastStorage = storage;
                    sendDir = new File(storage, FOLDER);
                    downloadsDir = new File(storage, "Downloads");
                }
                sendFolder(sendDir);
                copyDownloads(device, downloadsDir);
            } else {
                lastStorage = null;
                sendDir = null;
                downloadsDir = null;
                if (device.ios()) copyDownloads(device, null);
            }
        } else {
            refreshRoots(IosFiles.rootsState(context));
        }
    }

    private void refreshRoots(String state) {
        if (!state.equals(roots)) {
            roots = state;
            IosFiles.rootsChanged(context);
        }
    }

    private void sendFolder(File dir) {
        if (!dir.isDirectory()) {
            if (dir.mkdir()) {
                dir.setReadable(true, false);
                dir.setWritable(true, false);
                dir.setExecutable(true, false);
            } else if (!dir.isDirectory()) {
                return;
            }
        }
        watch(dir);
        File[] files = dir.listFiles(REGULAR_FILES);
        if (files == null) return;
        for (File f : files) {
            if (f.getName().startsWith(".")) continue;
            if (!settled(f) || !done(f)) continue;  // still being written, or not known to be done
            String v = version(f);
            Uri u = export(f);
            if (u == null) continue;  // tried again next look
            if (!v.equals(version(f)) || !done(f)) {
                // Written to while it was copied: the copy is not the file.
                context.getContentResolver().delete(u, null, null);
                continue;
            }
            sizes.remove(f.getPath());
            closed.remove(f.getName());
            if (!f.delete()) Log.w(TAG, "send to Android: cannot remove " + f);
            announce(f.getName(), u);
        }
    }

    /**
     * Safari's downloads (On My iPhone/Downloads), copied to Download/iOS as they finish: files
     * there modified after the mark, once their size and time have held for one look (Safari
     * moves a download in when it is whole). They stay in iOS, so nothing is lost if one was
     * not; a later version is copied again. The mark starts at the first look of a device
     * (whether or not Downloads exists yet) and moves only past files copied: one still being
     * written, or whose copy failed, keeps it behind, and the copies made past it are kept in
     * "done" so that they are not made again.
     */
    private void copyDownloads(Device d, File dir) {
        if (prefs == null) prefs = context.getSharedPreferences("send-to-android", Context.MODE_PRIVATE);
        if (d != lastDownloadsDevice) {
            lastDownloadsDevice = d;
            String device = d.name();
            sinceKey = "downloads-since:" + device;
            doneKey = "downloads-done:" + device;
        }
        long since = prefs.getLong(sinceKey, 0);
        if (since == 0) {
            prefs.edit().putLong(sinceKey, System.currentTimeMillis()).apply();
            return;
        }
        File[] files = dir != null ? dir.listFiles(REGULAR_FILES) : null;
        if (files == null) return;
        Set<String> storedDone = prefs.getStringSet(doneKey, Collections.emptySet());
        if (storedDone == null) storedDone = Collections.emptySet();
        Set<String> done = null;  // copied on demand only when a file is exported this look
        long newest = since, waiting = Long.MAX_VALUE;  // waiting: the oldest file not yet copied
        for (File f : files) {
            if (f.getName().startsWith(".")) continue;
            long m = f.lastModified();
            if (m <= since) continue;
            String key = f.getName() + "\n" + version(f);
            if ((done != null ? done : storedDone).contains(key)) {
                newest = Math.max(newest, m);
                continue;
            }
            if (f.length() == 0 || !settled(f)) {
                waiting = Math.min(waiting, m);
                continue;
            }
            Uri u = export(f);
            if (u == null || !key.equals(f.getName() + "\n" + version(f))) {
                if (u != null) context.getContentResolver().delete(u, null, null);
                waiting = Math.min(waiting, m);  // failed or changed: again at a later look
                continue;
            }
            sizes.remove(f.getPath());
            announce(f.getName(), u);
            if (done == null) done = new HashSet<>(storedDone);
            done.add(key);
            newest = Math.max(newest, m);
        }
        long mark = SendToAndroidState.downloadMark(since, newest, waiting);
        Set<String> currentDone = done != null ? done : storedDone;
        // What the mark now covers needs no record.
        Set<String> kept = SendToAndroidState.pruneDone(mark, currentDone);
        if (!SendToAndroidState.downloadsChanged(since, mark, storedDone, kept)) return;
        prefs.edit().putLong(sinceKey, mark).putStringSet(doneKey, kept).apply();
    }

    static String mime(String name) {
        int dot = name.lastIndexOf('.');
        String m = dot < 0 ? null
                : MimeTypeMap.getSingleton().getMimeTypeFromExtension(name.substring(dot + 1).toLowerCase(Locale.ROOT));
        return m != null ? m : "application/octet-stream";
    }

    private Uri export(File f) {
        ContentResolver cr = context.getContentResolver();
        ContentValues v = new ContentValues();
        v.put(MediaStore.MediaColumns.DISPLAY_NAME, f.getName());
        v.put(MediaStore.MediaColumns.MIME_TYPE, mime(f.getName()));
        v.put(MediaStore.MediaColumns.RELATIVE_PATH, "Download/iOS");
        v.put(MediaStore.MediaColumns.IS_PENDING, 1);
        Uri item = null;
        try {
            item = cr.insert(MediaStore.Downloads.EXTERNAL_CONTENT_URI, v);
            if (item == null) return null;
            try (InputStream in = new FileInputStream(f); OutputStream out = cr.openOutputStream(item)) {
                if (out == null) throw new IOException("no stream");
                byte[] buf = new byte[1 << 16];
                for (int n; (n = in.read(buf)) > 0; ) out.write(buf, 0, n);
            }
            ContentValues done = new ContentValues();
            done.put(MediaStore.MediaColumns.IS_PENDING, 0);
            // Only a published copy lets sendFolder remove its source or Safari advance its mark.
            if (cr.update(item, done, null, null) != 1) throw new IOException("download not published");
            Log.i(TAG, "send to Android: " + f.getName());
            return item;
        } catch (IOException | RuntimeException e) {
            Log.w(TAG, "send to Android: cannot copy " + f, e);
            // The provider may have published the item before reporting a failure.
            if (item != null) {
                try {
                    cr.delete(item, MediaStore.MediaColumns.IS_PENDING + " = 1", null);
                } catch (RuntimeException cleanup) {
                    Log.w(TAG, "send to Android: cannot discard pending download", cleanup);
                }
            }
            return null;
        }
    }

    private void announce(String name, Uri u) {
        NotificationManager nm = context.getSystemService(NotificationManager.class);
        if (nm == null) return;
        nm.createNotificationChannel(new NotificationChannel(CHANNEL, context.getString(R.string.send_to_android_channel),
                NotificationManager.IMPORTANCE_DEFAULT));
        Intent view = new Intent(Intent.ACTION_VIEW).setDataAndType(u, mime(name))
                .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_ACTIVITY_NEW_TASK);
        PendingIntent open = PendingIntent.getActivity(context, name.hashCode(), Intent.createChooser(view, name)
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), PendingIntent.FLAG_IMMUTABLE | PendingIntent.FLAG_UPDATE_CURRENT);
        Notification n = new Notification.Builder(context, CHANNEL)
                .setSmallIcon(R.drawable.ic_launcher_monochrome)
                .setContentTitle(context.getString(R.string.send_to_android_received))
                .setContentText(name)
                .setContentIntent(open)
                .setAutoCancel(true)
                .build();
        try {
            nm.notify(("ios-file:" + name).hashCode(), n);
        } catch (SecurityException e) {
            Log.w(TAG, "send to Android: cannot notify", e);
        }
    }
}
