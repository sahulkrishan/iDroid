// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.graphics.RectF;
import android.view.MotionEvent;

import java.util.function.Consumer;

/** Absolute mouse input for Mac apps that wait for a mouse event even on a touchscreen. */
final class MacTouchMouse {
    private final RectF bounds = new RectF();
    private final int slop;
    private final Consumer<MotionEvent> trackpad;
    private PanelLink link;
    private MotionEvent down;
    private float x, y;
    private boolean dragging, twoFingers;

    MacTouchMouse(int slop, Consumer<MotionEvent> trackpad) {
        this.slop = slop;
        this.trackpad = trackpad;
    }

    void start(MotionEvent e, RectF screen, PanelLink target) {
        cancel(PanelView.timeOf(e));
        if (!screen.contains(e.getX(), e.getY())) return;
        bounds.set(screen);
        link = target;
        down = MotionEvent.obtain(e);
        // Position the cursor immediately, but defer the press. A second
        // contact can still turn this into a right click or a scroll.
        position(e.getX(), e.getY());
        pointer(PanelView.timeOf(e), false);
    }

    void follow(MotionEvent e) {
        int action = e.getActionMasked();
        if (twoFingers) {
            trackpad.accept(e);
            if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) twoFingers = false;
            return;
        }
        if (down == null) return;
        long time = PanelView.timeOf(e);
        int i = e.findPointerIndex(down.getPointerId(0));
        if (action == MotionEvent.ACTION_CANCEL || i < 0) {
            cancel(time);
            return;
        }
        if (action == MotionEvent.ACTION_POINTER_DOWN && !dragging) {
            // Start at the current position so any movement before the
            // second finger arrived does not count toward scrolling.
            down.setLocation(e.getX(i), e.getY(i));
            trackpad.accept(down);
            cancel(time);
            twoFingers = true;
            trackpad.accept(e);
            return;
        }
        boolean up = action == MotionEvent.ACTION_UP ||
                (action == MotionEvent.ACTION_POINTER_UP && i == e.getActionIndex());
        if (up && (e.getFlags() & MotionEvent.FLAG_CANCELED) != 0) {
            cancel(time);
            return;
        }
        if (action != MotionEvent.ACTION_MOVE && !up) return;
        for (int h = 0; h < e.getHistorySize(); h++)
            move(PanelView.timeOf(e, h), e.getHistoricalX(i, h), e.getHistoricalY(i, h));
        move(time, e.getX(i), e.getY(i));
        if (up) {
            if (!dragging) {
                pointer(time, true);
                pointer(time, false);
            }
            cancel(time);
        }
    }

    private void move(long time, float px, float py) {
        if (!dragging) {
            float dx = px - down.getX(), dy = py - down.getY();
            if (dx * dx + dy * dy <= slop * slop) return;
            pointer(time, true);
            dragging = true;
        }
        float lastX = x, lastY = y;
        position(px, py);
        if (x != lastX || y != lastY) pointer(time, true);
    }

    private void position(float px, float py) {
        x = Math.max(0f, Math.min(1f, (px - bounds.left) / bounds.width()));
        y = Math.max(0f, Math.min(1f, (py - bounds.top) / bounds.height()));
    }

    private void pointer(long time, boolean pressed) {
        link.pointer(time, pressed ? 1 : 0, PanelLink.POINTER_ABSOLUTE, x, y);
    }

    boolean active() {
        return down != null || twoFingers;
    }

    void cancel(long time) {
        if (dragging) pointer(time, false);
        dragging = twoFingers = false;
        if (down != null) down.recycle();
        down = null;
        link = null;
    }
}
