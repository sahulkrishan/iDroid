// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Activity;
import android.app.Presentation;
import android.content.Context;
import android.graphics.Color;
import android.graphics.Rect;
import android.graphics.drawable.ColorDrawable;
import android.hardware.display.DisplayManager;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.util.DisplayMetrics;
import android.view.Display;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.PointerIcon;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.Window;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;

import java.util.function.Predicate;

/**
 * Routes macOS rendering to a connected presentation display (USB-C DP/HDMI,
 * wireless Miracast/Cast, or simulated secondary display) while turning the
 * phone screen into a dedicated trackpad.
 */
final class MacExternalDisplay implements DisplayManager.DisplayListener {
    private static final long IMMERSIVE_REHIDE_DELAY_MS = 2000;

    interface Listener {
        void onExternalDisplayChanged(boolean available, boolean active, String label);
    }

    private final Activity activity;
    private final PanelView panel;
    private final Listener listener;
    private final Predicate<KeyEvent> keyHandler;
    private final Runnable onFocusLost;
    private final DisplayManager displayManager;
    private final Handler handler = new Handler(Looper.getMainLooper());

    private boolean started;
    private boolean enabled = true;
    private int lastActivityDisplayId;
    private ExternalPresentation presentation;
    private int activeDisplayId = Display.INVALID_DISPLAY;
    private static volatile int launchDisplayId = Display.DEFAULT_DISPLAY;

    /** Records the display MainActivity is running on for macOS boot geometry lookup. */
    static void setLaunchDisplayId(int displayId) {
        launchDisplayId = displayId;
    }

    /**
     * Returns the display macOS should size its framebuffer for: MainActivity's own non-default
     * display (e.g. scrcpy --new-display or desktop window) if active, else a connected
     * presentation display, or null to fall back to DEFAULT_DISPLAY.
     */
    static Display pickBootDisplay(Context c) {
        DisplayManager dm = c.getSystemService(DisplayManager.class);
        int id = launchDisplayId;
        if (dm != null && id != Display.DEFAULT_DISPLAY) {
            Display d = dm.getDisplay(id);
            if (d != null && d.getState() != Display.STATE_OFF) return d;
        }
        return pickDisplay(c);
    }

    MacExternalDisplay(Activity activity, PanelView panel, Listener listener,
                       Predicate<KeyEvent> keyHandler, Runnable onFocusLost) {
        this.activity = activity;
        this.panel = panel;
        this.listener = listener;
        this.keyHandler = keyHandler;
        this.onFocusLost = onFocusLost;
        this.displayManager = activity.getSystemService(DisplayManager.class);
        this.lastActivityDisplayId = activityDisplayId(activity);
        this.enabled = this.lastActivityDisplayId == Display.DEFAULT_DISPLAY;
    }

    boolean hasWindowFocus() {
        return presentation != null && presentation.isShowing() && presentation.windowFocused;
    }

    /** The external display currently presenting the panel, or null when using the phone screen. */
    Display activeDisplay() {
        return presentation != null && presentation.isShowing() ? presentation.getDisplay() : null;
    }

    /** Returns the first usable non-default presentation display, or null if none. */
    static Display pickDisplay(Context c) {
        return pickDisplay(c, Display.DEFAULT_DISPLAY);
    }

    static Display pickDisplay(Context c, int excludeDisplayId) {
        DisplayManager dm = c.getSystemService(DisplayManager.class);
        if (dm == null) return null;
        for (Display d : dm.getDisplays(DisplayManager.DISPLAY_CATEGORY_PRESENTATION)) {
            if (d != null && d.getDisplayId() != Display.DEFAULT_DISPLAY
                    && d.getDisplayId() != excludeDisplayId
                    && d.getState() != Display.STATE_OFF) {
                return d;
            }
        }
        return null;
    }

    void start() {
        if (started) return;
        started = true;
        if (displayManager != null) displayManager.registerDisplayListener(this, handler);
        sync();
    }

    void stop() {
        if (!started) return;
        started = false;
        if (displayManager != null) displayManager.unregisterDisplayListener(this);
        dismissPresentation();
        notifyListener(false, false, "");
    }

    void toggle() {
        enabled = !enabled;
        sync();
    }

    void onActivityDisplayChanged() {
        int id = activityDisplayId(activity);
        if (id != lastActivityDisplayId) {
            lastActivityDisplayId = id;
            enabled = (id == Display.DEFAULT_DISPLAY);
        }
        if (started) sync();
    }

    void refreshState() {
        if (started) sync();
    }

    @Override
    public void onDisplayAdded(int displayId) {
        sync();
    }

    @Override
    public void onDisplayRemoved(int displayId) {
        sync();
    }

    @Override
    public void onDisplayChanged(int displayId) {
        sync();
    }

    @SuppressWarnings("deprecation")
    static int activityDisplayId(Activity a) {
        Display d = Build.VERSION.SDK_INT >= 30 ? a.getDisplay() : a.getWindowManager().getDefaultDisplay();
        return d != null ? d.getDisplayId() : Display.DEFAULT_DISPLAY;
    }

    private void sync() {
        if (!started || activity.isFinishing() || activity.isDestroyed()) return;
        Display picked = pickDisplay(activity, activityDisplayId(activity));
        if (picked == null) {
            dismissPresentation();
            notifyListener(false, false, "");
            return;
        }
        String label = formatLabel(picked);
        if (!enabled) {
            dismissPresentation();
            notifyListener(true, false, label);
            return;
        }
        if (presentation != null && activeDisplayId == picked.getDisplayId() && presentation.isShowing()) {
            notifyListener(true, true, label);
            return;
        }
        dismissPresentation();
        ExternalPresentation next = new ExternalPresentation(activity, picked);
        try {
            next.show();
            presentation = next;
            activeDisplayId = picked.getDisplayId();
            notifyListener(true, true, label);
        } catch (WindowManager.InvalidDisplayException e) {
            dismissPresentation();
            notifyListener(false, false, "");
        }
    }

    private void dismissPresentation() {
        ExternalPresentation p = presentation;
        presentation = null;
        activeDisplayId = Display.INVALID_DISPLAY;
        if (p != null) {
            p.windowFocused = false;
            try {
                if (p.isShowing()) p.dismiss();
            } catch (IllegalArgumentException ignored) {
                // Display already detached.
            }
            panel.setExternalSurface(null, 0, 0);
            if (onFocusLost != null) onFocusLost.run();
        }
    }

    private void notifyListener(boolean available, boolean active, String label) {
        if (listener != null) listener.onExternalDisplayChanged(available, active, label);
    }

    private static String formatLabel(Display d) {
        DisplayMetrics dm = new DisplayMetrics();
        d.getRealMetrics(dm);
        String res = dm.widthPixels > 0 && dm.heightPixels > 0
                ? dm.widthPixels + "x" + dm.heightPixels
                : "";
        String name = d.getName();
        if (name != null) name = name.trim();
        if (name != null && !name.isEmpty() && !res.isEmpty()) return name + " (" + res + ")";
        if (!res.isEmpty()) return res;
        return name != null ? name : "External";
    }

    private final class ExternalPresentation extends Presentation implements SurfaceHolder.Callback {
        private final SurfaceView surfaceView;
        boolean windowFocused;
        private final Runnable rehideBars = () -> {
            if (isShowing()) hideSystemBars(getWindow());
        };

        ExternalPresentation(Context outerContext, Display display) {
            super(outerContext, display);
            setCancelable(false);
            setCanceledOnTouchOutside(false);
            setOnDismissListener(d -> {
                windowFocused = false;
                if (presentation != this) return;
                int dismissedId = activeDisplayId;
                presentation = null;
                activeDisplayId = Display.INVALID_DISPLAY;
                Display cur = pickDisplay(activity, activityDisplayId(activity));
                if (cur != null && cur.getDisplayId() == dismissedId) enabled = false;
                panel.setExternalSurface(null, 0, 0);
                if (onFocusLost != null) onFocusLost.run();
                sync();
            });
            surfaceView = new SurfaceView(getContext());
            surfaceView.setFocusable(true);
            surfaceView.setFocusableInTouchMode(true);
            surfaceView.setPointerIcon(PointerIcon.getSystemIcon(getContext(), PointerIcon.TYPE_NULL));
            surfaceView.getHolder().addCallback(this);
        }

        @Override
        protected void onCreate(Bundle savedInstanceState) {
            super.onCreate(savedInstanceState);
            Window w = getWindow();
            if (w != null) {
                w.setBackgroundDrawable(new ColorDrawable(Color.BLACK));
                w.clearFlags(WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE);
                w.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
                if (Build.VERSION.SDK_INT >= 30) {
                    w.setDecorFitsSystemWindows(false);
                    installInsetsListener(w);
                }
            }
            setContentView(surfaceView);
            surfaceView.requestFocus();
            hideSystemBars(w);
        }

        @Override
        public void onWindowFocusChanged(boolean hasFocus) {
            super.onWindowFocusChanged(hasFocus);
            windowFocused = hasFocus;
            if (hasFocus) hideSystemBars(getWindow());
            else if (onFocusLost != null) onFocusLost.run();
        }

        @Override
        protected void onStop() {
            windowFocused = false;
            Window w = getWindow();
            View decor = w != null ? w.peekDecorView() : null;
            if (decor != null) decor.removeCallbacks(rehideBars);
            if (onFocusLost != null) onFocusLost.run();
            super.onStop();
        }

        @android.annotation.TargetApi(30)
        private void installInsetsListener(Window w) {
            View decor = w.getDecorView();
            decor.setOnApplyWindowInsetsListener((v, insets) -> {
                if (insets.isVisible(WindowInsets.Type.statusBars())
                        || insets.isVisible(WindowInsets.Type.navigationBars())) {
                    v.removeCallbacks(rehideBars);
                    v.postDelayed(rehideBars, IMMERSIVE_REHIDE_DELAY_MS);
                } else {
                    v.removeCallbacks(rehideBars);
                }
                return v.onApplyWindowInsets(insets);
            });
        }

        @Override
        public boolean dispatchKeyEvent(KeyEvent event) {
            if (keyHandler != null && keyHandler.test(event)) return true;
            return super.dispatchKeyEvent(event);
        }

        @Override
        public boolean dispatchGenericMotionEvent(MotionEvent event) {
            if (panel.handleMouseEvent(event, surfaceView.getWidth(), surfaceView.getHeight(), true)) return true;
            return super.dispatchGenericMotionEvent(event);
        }

        @Override
        public boolean dispatchTouchEvent(MotionEvent event) {
            if (PanelView.isMouseEvent(event)
                    && panel.handleMouseEvent(event, surfaceView.getWidth(), surfaceView.getHeight(), true)) {
                return true;
            }
            return super.dispatchTouchEvent(event);
        }

        @SuppressWarnings("deprecation")
        private void hideSystemBars(Window w) {
            if (w == null) return;
            if (Build.VERSION.SDK_INT >= 30) {
                WindowInsetsController c = w.getInsetsController();
                if (c != null) {
                    c.setSystemBarsBehavior(WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
                    c.hide(WindowInsets.Type.systemBars());
                }
            } else {
                w.getDecorView().setSystemUiVisibility(
                        View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
                        | View.SYSTEM_UI_FLAG_FULLSCREEN
                        | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                        | View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                        | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                        | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN);
            }
        }

        @Override
        public void surfaceCreated(SurfaceHolder holder) {
            if (presentation != this) return;
            Rect f = holder.getSurfaceFrame();
            int w = f != null ? f.width() : 0;
            int h = f != null ? f.height() : 0;
            if (w <= 0 || h <= 0) {
                DisplayMetrics dm = new DisplayMetrics();
                getDisplay().getRealMetrics(dm);
                w = dm.widthPixels;
                h = dm.heightPixels;
            }
            panel.setExternalSurface(surfaceView, w, h);
        }

        @Override
        public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
            if (presentation != this) return;
            panel.setExternalSurface(surfaceView, width, height);
        }

        @Override
        public void surfaceDestroyed(SurfaceHolder holder) {
            if (presentation == this) panel.setExternalSurface(null, 0, 0);
        }
    }
}
