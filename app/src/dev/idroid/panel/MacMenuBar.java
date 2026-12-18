// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.graphics.RectF;
import android.os.Handler;
import android.os.Looper;
import android.view.MotionEvent;

import java.io.DataInputStream;
import java.io.File;
import java.io.IOException;
import java.util.concurrent.Executor;
import java.util.concurrent.Executors;
import java.util.function.Consumer;

/** macOS 26B131 handles direct taps in open menus, but not on their titles. */
final class MacMenuBar {
    private static final Executor worker = Executors.newSingleThreadExecutor();
    private static final int TIMEOUT_MS = 250;
    private final Handler ui = new Handler(Looper.getMainLooper());
    private final Runnable timeout = this::restore;
    private final File home;
    private final int slop;
    private final Consumer<MotionEvent> direct;
    private MotionEvent down, up;
    private PanelLink link;
    private float x, y;
    private boolean edge, checking, visible;

    MacMenuBar(File home, int slop, Consumer<MotionEvent> direct) {
        this.home = home;
        this.slop = slop;
        this.direct = direct;
    }

    // Only a single, short tap near the top can become a menu click. Ask
    // Aqua for the actual bounds (including HiDPI) off the input thread.
    boolean begin(MotionEvent e, RectF screen, PanelLink target) {
        restore();
        if (checking || !screen.contains(e.getX(), e.getY())) return false;
        y = (e.getY() - screen.top) / screen.height();
        if (y > 0.1f) return false;
        x = (e.getX() - screen.left) / screen.width();
        edge = e.getY() - screen.top <= slop;
        link = target;
        down = MotionEvent.obtain(e);
        ui.postDelayed(timeout, TIMEOUT_MS);
        checking = true;
        worker.execute(() -> {
            int height = height();
            ui.post(() -> {
                checking = false;
                if (down == null) return;
                visible = height > 0;
                boolean hit = visible ? y * 65535 < height : height == 0 && edge;
                if (!hit) restore();
                else if (up != null) finish();
            });
        });
        return true;
    }

    private int height() {
        try (HostSocket socket = MacInputSource.connect(home)) {
            socket.setSoTimeout(TIMEOUT_MS);
            socket.getOutputStream().write('M');
            return new DataInputStream(socket.getInputStream()).readUnsignedShort();
        } catch (IOException ignored) {
            return -1; // Not logged in yet, an older guest, or no reply.
        }
    }

    boolean follow(MotionEvent e) {
        if (down == null) return false;
        int action = e.getActionMasked();
        if (action == MotionEvent.ACTION_CANCEL ||
                (action == MotionEvent.ACTION_UP && (e.getFlags() & MotionEvent.FLAG_CANCELED) != 0)) {
            cancel();
            return true;
        }
        if (!stillTap(e)) {
            restore(); // Let the digitizer see the original down before a drag or pinch.
            return false;
        }
        if (action == MotionEvent.ACTION_UP) {
            up = MotionEvent.obtain(e);
            if (!checking) finish();
        }
        return true;
    }

    private boolean stillTap(MotionEvent e) {
        if (e.getPointerCount() != 1 || e.getEventTime() - down.getEventTime() > TIMEOUT_MS) return false;
        // A drag may cross the threshold and return within a single frame.
        int n = e.getHistorySize();
        for (int i = 0; i <= n; ++i) {
            float dx = (i == n ? e.getX() : e.getHistoricalX(i)) - down.getX();
            float dy = (i == n ? e.getY() : e.getHistoricalY(i)) - down.getY();
            if (dx * dx + dy * dy > slop * slop) return false;
        }
        return true;
    }

    private void finish() {
        // At the hidden edge only hover. Pressing there would click the
        // full-screen app underneath before the menu bar slides into view.
        long start = PanelView.timeOf(down);
        link.pointer(start, 0, PanelLink.POINTER_ABSOLUTE, x, visible ? y : 0f);
        if (visible) {
            link.pointer(start, 1, PanelLink.POINTER_ABSOLUTE, x, y);
            link.pointer(PanelView.timeOf(up), 0, PanelLink.POINTER_ABSOLUTE, x, y);
        }
        cancel();
    }

    void restore() {
        if (down == null) return;
        direct.accept(down);
        if (up != null) direct.accept(up);
        cancel();
    }

    void cancel() {
        if (down == null) return;
        ui.removeCallbacks(timeout);
        down.recycle();
        if (up != null) up.recycle();
        down = up = null;
        link = null;
    }
}
