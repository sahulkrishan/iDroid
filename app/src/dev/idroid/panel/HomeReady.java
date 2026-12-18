// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.os.FileObserver;

import java.io.File;

/**
 * When iOS's Home Screen is up: the app installer's daemon in iOS (guest/installer) writes
 * /private/var/idroid/home-ready once SpringBoard has finished starting, and its Apple
 * logo boot screen is gone. A file, not a message: it says so as well to an app process that
 * comes later, or was not looking then. Kernel.boot removes it before it boots iOS.
 */
final class HomeReady {
    private static final String NAME = "home-ready";
    private static final String REBOOT_REQUEST = "reboot-request";

    private static File dir(Context c) {
        // Not /var/run: the boot makes that anew, and a watch on the one before sees nothing.
        return new File(Kernel.home(c), "root/private/var/idroid");
    }

    /** A new system is about to boot: what the last one said goes. */
    static void forget(Context c) {
        new File(dir(c), NAME).delete();
        new File(dir(c), REBOOT_REQUEST).delete();
    }

    /** Has the Home Screen of the system that runs been up for `ms`? */
    static boolean isSince(Context c, long ms) {
        long at = new File(dir(c), NAME).lastModified();  // 0: there is none
        long age = System.currentTimeMillis() - at;
        return at != 0 && (age >= ms || age < 0);  // (negative: the clock was set back)
    }

    private final File dir;
    private final PanelView panel;
    private final GuestShare share;
    private final Runnable onHomeReady;
    private final android.app.Activity activity;
    private FileObserver observer;
    private long lastNotifiedStamp = -1L;

    HomeReady(Context c, PanelView panel, GuestShare share) {
        this(c, panel, share, null);
    }

    HomeReady(Context c, PanelView panel, GuestShare share, Runnable onHomeReady) {
        this.dir = dir(c);
        this.panel = panel;
        this.share = share;
        this.onHomeReady = onHomeReady;
        this.activity = c instanceof android.app.Activity ? (android.app.Activity) c : null;
    }

    /** Tells the panel now, and when the file comes. */
    @SuppressWarnings("deprecation")  // FileObserver(File, int) is Android 10's
    synchronized void start() {
        stop();
        dir.mkdirs();
        observer = new FileObserver(dir.getPath(), FileObserver.MOVED_TO | FileObserver.CLOSE_WRITE | FileObserver.CREATE) {
            @Override
            public void onEvent(int event, String path) {
                if (NAME.equals(path)) check();
                else if (REBOOT_REQUEST.equals(path) && (event & FileObserver.MOVED_TO) != 0)
                    checkRebootRequest();
                else if (SafeModeNotice.NAME.equals(path)
                        && (event & (FileObserver.MOVED_TO | FileObserver.CLOSE_WRITE)) != 0)
                    SafeModeNotice.checkAndShow(activity);
            }
        };
        observer.startWatching();
        checkRebootRequest();
        check();
    }

    synchronized void stop() {
        share.stop();
        if (observer != null) observer.stopWatching();
        observer = null;
    }

    private synchronized void checkRebootRequest() {
        if (observer == null || activity == null || Device.current(activity) != Device.PHONE) return;
        if (!new File(dir, REBOOT_REQUEST).delete()) return;
        int boot = Kernel.generation();
        Context app = activity.getApplicationContext();
        new Thread(() -> {
            // Let pkgd return the command result to Sileo before ending its guest process.
            android.os.SystemClock.sleep(250);
            if (!Kernel.restartPhoneIfCurrent(app, boot)) return;
            activity.runOnUiThread(() -> {
                if (!activity.isFinishing() && !activity.isDestroyed()) activity.recreate();
            });
        }, "package guest reboot").start();
    }

    private synchronized void check() {
        if (observer == null) return;
        File f = new File(dir, NAME);
        boolean ready = f.exists();
        long stamp = ready ? f.lastModified() : 0L;
        panel.onReady(ready, stamp);
        SafeModeNotice.checkAndShow(activity);
        if (ready) {
            share.start();
            if (stamp != lastNotifiedStamp) {
                lastNotifiedStamp = stamp;
                if (onHomeReady != null) onHomeReady.run();
            }
        } else {
            lastNotifiedStamp = -1L;
        }
    }
}
