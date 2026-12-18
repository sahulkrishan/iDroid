// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Activity;
import android.content.Context;
import android.content.SharedPreferences;
import android.database.ContentObserver;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Matrix;
import android.graphics.Paint;
import android.graphics.Rect;
import android.graphics.RectF;
import android.net.Uri;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.os.PowerManager;
import android.os.SystemClock;
import android.provider.Settings;
import android.view.Choreographer;
import android.view.Display;
import android.view.Gravity;
import android.view.InputDevice;
import android.view.MotionEvent;
import android.view.PointerIcon;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.VelocityTracker;
import android.view.ViewGroup;
import android.view.View;
import android.view.ViewConfiguration;
import android.view.Window;
import android.view.WindowManager;
import android.widget.FrameLayout;

import java.lang.ref.WeakReference;
import java.nio.ByteBuffer;
import java.util.Collections;
import java.util.concurrent.atomic.AtomicBoolean;

/**
 * The phone's front: the panel showing what iOS presents, fitted to this screen or centered
 * at its native size in pixel-perfect mode. Touches go to the digitizer; one
 * beside the panel, where the shapes differ, enters it at its edge, and a finger coming in
 * over the rim of this screen is at the panel's edge (how iOS tells edge swipes such as
 * the one that goes Home). If iOS turns the panel off, a touch is the side button.
 *
 * While iOS is not there the panel shows the boot animation instead. It starts when iOS
 * has been missing for a moment (so not when the app comes back to a running system), plays
 * its story once and holds its last picture, and stays until iOS's Home Screen is up, so
 * iOS's own boot screen (the Apple logo) never shows; then the panel fades in over it. A touch
 * then cuts the story short.
 *
 * When the Home Screen is up: iOS says it has finished starting (onReady), and the Apple logo
 * still stands, still, for a second or so. Then iOS takes it away, moving: the frames that
 * come after the word are that, and when they stop (or after a while, if the Home Screen
 * keeps moving) the Home Screen is there.
 */
final class PanelView extends SurfaceView implements SurfaceHolder.Callback, PanelLink.Listener, MouseState.Output {
    /**
     * The rate to ask for with saver off: the guest's own, as it reports it
     * (onPower). Never raised above it (see saverObserver).
     */
    private volatile int requestedHz;
    private volatile boolean saverOn;  // saver as last applied; any thread
    // Battery saver changes, as Settings.Global's low_power: on, this panel's rate
    // requests cap at 60 Hz; off, they go back to the guest's own rate. The guest's
    // beat cannot move (kernel/main.cpp baked --refresh into its environment at
    // boot, at the capped peak whether saver was on or not), only these requests.
    // A CPU guest beats at ikernel's 60 Hz default (no --refresh is passed where
    // the GPU's host did not start), so going back to its reported rate, never to
    // the peak, keeps its requests at its own rate after saver leaves.
    private final ContentObserver saverObserver = new ContentObserver(new Handler(Looper.getMainLooper())) {
        @Override
        public void onChange(boolean selfChange, Uri uri) {
            boolean saver = saverOnNow();
            if (saver == saverOn) return;
            saverOn = saver;
            applyRate(effectiveHz(saver));
        }
    };
    private final float defaultAspect;
    /**
     * A watch: its panel is small, as a watch's is, with round corners, in a case (WatchCase).
     * It is drawn a whole number of times its own pixels, the most that leaves WATCH_FILL of
     * this screen's width to it (the case and the crown take the rest): twice on a phone, so
     * every watch is about as large as the largest is in the hand, and sharp.
     */
    private final boolean watch;
    private final boolean mac;
    private static final float WATCH_FILL = 0.70f;
    static final float WATCH_CORNER = 0.2f;
    private volatile float pixelScale;  // this screen's pixels for one of the panel's
    private final SharedPreferences phoneDisplayPrefs;
    private volatile boolean pixelPerfect;
    private boolean nativeSizeLayout;  // guarded by lock, with screen
    private final SharedPreferences.OnSharedPreferenceChangeListener phoneDisplayChanged = (prefs, key) -> {
        if (key == null || PhoneDisplay.PIXEL_PERFECT.equals(key)) refreshPixelPerfect(prefs);
    };
    /**
     * An iPad's panel is larger than a phone's screen shows well: two fingers make it larger
     * and move it (the view, not iPadOS: its panel keeps its size, and a touch still lands
     * where the finger is on the picture). A button in the corner gives the two fingers back
     * to iPadOS, for its own pinches, and takes them again. A phone's panel fills this screen
     * and a watch has its case: neither has this.
     */
    private final ZoomButton zoomButton;  // iPad only
    private static final float ZOOM_MOST = 4f, ZOOM_BUTTON_DP = 44f, ZOOM_BUTTON_MARGIN_DP = 14f;
    static final String PAD_ZOOM = "pad_zoom_panel";  // panel prefs: two fingers zoom the view, not iPadOS
    private boolean zoomTakes = true;  // main thread: two fingers are the view's, not iPadOS's
    private float zoom = 1f;           // guarded by lock
    private float zoomX = 0.5f, zoomY = 0.5f;  // guarded by lock: the point of the panel (0..1) at the view's middle
    private boolean zooming;          // main thread: the gesture under way is the view's
    private float zoomFrom, zoomSpan, zoomAtX, zoomAtY;  // main thread: the panel point between the fingers
    private Runnable onLayout;
    private final android.graphics.Path outline = new android.graphics.Path();  // guarded by lock
    /**
     * A watch seen from an angle (WatchCase turns it): the picture is drawn through this, and a
     * touch comes back through its inverse. Guarded by lock; `posed` false: seen from the front.
     */
    private final android.graphics.Matrix pose = new android.graphics.Matrix(), poseBack = new android.graphics.Matrix();
    private boolean posed, away;  // away: its back is to the eye, and nothing of it shows
    // Only WatchCase calls pose(). Until then input need not take the native display lock.
    private volatile boolean hasPoseSource;
    private static final int MAX_FINGERS = 5;
    /** How near the top or bottom edge, in mm of this screen's glass, a finger comes down to be taken for one coming in over it. */
    private static final float RIM_MM = 5f;
    /** Android caps system back-gesture exclusion to 200 dp vertically per edge. */
    private static final float GESTURE_EXCLUSION_HEIGHT_DP = 200f;
    private static final float GESTURE_EXCLUSION_WIDTH_DP = 48f;
    private static final long SPLASH_AFTER_MS = 300, SPLASH_FADE_MS = 500;
    /** How wide the robot is, of the panel. */
    private static final float SPLASH_WIDTH = 0.22f;
    /** How long iOS may take to say it is ready, once there (the first boot of a Data volume takes minutes). */
    private static final long READY_AT_LATEST_MS = 120_000;
    /** A watch's system has nothing of ours in it to say so: it is taken to be up this long after it is there. */
    private static final long WATCH_READY_MS = 45_000;
    /** macOS fades in as soon as WindowServer draws its first frame, or after this fallback. */
    private static final long MAC_READY_MS = 12_000;
    private final long readyAtLatest;
    /**
     * After iOS's word: frames that stop for QUIET_MS have taken the Apple logo away; ones that
     * keep coming have after MOVING_MS; with none at all it is gone NO_FRAMES_MS after the word.
     */
    private static final long QUIET_MS = 300, MOVING_MS = 1500, NO_FRAMES_MS = 3000;

    private final Object lock = new Object();
    private Bitmap frame;              // guarded by lock
    private final Matrix frameMatrix = new Matrix();
    private boolean portraitLocked;   // UI thread
    private int quarterTurns;          // guarded by lock: 0=portrait, 1=90deg CCW, 2=180deg, 3=90deg CW
    private boolean surfaceReady;      // guarded by lock
    private SurfaceHolder externalHolder;  // guarded by lock; macOS external display when connected
    private int externalWidth, externalHeight;  // guarded by lock
    private boolean surfaceCleared;    // guarded by lock
    private boolean trackpadDrawn;     // guarded by lock
    private volatile boolean panelOn = true;
    private BootStats stats;
    private long linkBaseline;

    void observe(PanelLink source, BootStats boot, boolean fresh) {
        boolean resetOrientation = false;
        synchronized (lock) {
            if (link != source) return;
            stats = boot;
            linkBaseline = linkFrames;
            if (boot != null && !fresh) {
                boot.resume(android.os.SystemClock.elapsedRealtime(), DisplayLink.frames());
                if (orientationSyncedBoot == boot) orientationSynced = true;
            } else if (fresh) {
                orientationSynced = false;
                orientationSyncedBoot = null;
                orientationResyncPosted = false;
                readyStamp = 0;
                resetOrientation = true;
            }
        }
        if (resetOrientation) removeCallbacks(orientationResync);
        // Keep the last guest level across reconnects to the same boot. A replacement
        // BootStats is a new guest: drop the cached level even when this observation is
        // not marked fresh. A retired link can skip the first fresh observe, and the
        // next start then passes fresh=false while Kernel.stats is already the new boot.
        post(() -> {
            synchronized (lock) {
                if (link != source) return;
            }
            if (guestBrightnessBoot == boot) return;
            guestBrightnessBoot = boot;
            guestBrightness = -1;
            if (getContext() instanceof Activity) applyBrightness((Activity) getContext());
        });
    }

    void sampleFrames() {
        // The diagnostics window may be on a different display or running at a
        // different rate. Record the panel's rate alongside the frame sample.
        Display display = getDisplay();
        int hz = display == null ? 0 : Math.round(display.getRefreshRate());
        synchronized (lock) {
            if (stats != null && stats == Kernel.stats && !stats.ended())
                stats.sample(android.os.SystemClock.elapsedRealtime(), DisplayLink.frames() + linkFrames - linkBaseline,
                        externalHolder == null ? hz : 0);
        }
    }

    private boolean connected;
    private ReadyRedraw readyRedraw;   // guarded by lock: only the current connection's fallback
    private boolean ready;             // guarded by lock; iOS said its Home Screen is up
    private long connectedAt;          // guarded by lock
    // Guarded by lock: the frames after iOS's word, how many there were then, how many were last
    // seen and when, and when the first after it came (0: none yet).
    private long readyAt, framesAtReady, framesSeen, lastFrameAt, firstFrameAt;
    private long linkFrames;           // guarded by lock: the ones the link brought
    // The host pictures' size the rectangle was made for (0 where it is not made for them: the
    // link's frames, a watch, no link). Main thread's; the link's reads it and posts back.
    private volatile long laidOutSize;
    private final RectF screen = new RectF();
    private int exclusionWidth, exclusionHeight;  // main thread: last bounds sent to gesture exclusion
    private float exclusionDensity;
    private boolean exclusionActive;   // main thread: whether non-empty exclusion rects are applied
    private final AtomicBoolean controlsRefreshQueued = new AtomicBoolean();
    private final Runnable controlsRefresh = () -> {
        controlsRefreshQueued.set(false);
        updateControls();
    };
    private final Paint bitmapPaint = new Paint(Paint.FILTER_BITMAP_FLAG);
    private Bitmap cursorBitmap;  // guarded by lock (CPU fallback)
    private byte[] cursorRgba;    // guarded by lock
    private int cursorImgW, cursorImgH;  // guarded by lock
    private int cursorX, cursorY, cursorW, cursorH, cursorPanelW, cursorPanelH;  // guarded by lock
    private boolean cursorVisible;  // guarded by lock
    private final Paint textPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    /**
     * Cosmetic only: on a phone, a cutout is a persistent overlay (CutoutView) above the panel, not
     * part of its frame drawing, so it stays whatever the guest or the GPU layer draws. Island: a
     * Dynamic-Island pill. Notch: iPhone 14's notch, hung from the panel's top edge. Portrait only.
     * Sizes are fractions of the panel's width; the centre follows the camera hole when the window
     * reports one in its top band (see punchHole()), else the middle of the panel.
     */
    static final String NOTCH_STYLE = "notch_style";  // "off", "island" or "notch"
    static final int CUTOUT_OFF = 0, CUTOUT_ISLAND = 1, CUTOUT_NOTCH = 2;
    // iPhone 14 Pro proportions: the island pill is ~378 x ~111 px on the 1179-px panel (32% x 9.4%
    // of panel width), sitting just under the status bar. The notch is 485 x 101 px (41.5% x 8.6%).
    static final float ISLAND_WIDTH_FRAC = 0.32f, ISLAND_HEIGHT_FRAC = 0.094f, ISLAND_MARGIN_FRAC = 0.03f;
    static final float NOTCH_WIDTH_FRAC = 0.415f, NOTCH_HEIGHT_FRAC = 0.086f;  // iPhone 14: 485x101 px
    static final float NOTCH_CORNER = 0.4f;  // bottom corner radius, a share of the notch's height; top corners square
    private final SharedPreferences islandPrefs;
    private final SharedPreferences.OnSharedPreferenceChangeListener islandChanged = (prefs, key) -> {
        if (key == null || NOTCH_STYLE.equals(key)) refreshDynamicIsland(prefs);
    };
    private volatile int cutout;  // CUTOUT_*
    private volatile int cutoutQuadrant;  // the panel's quarter-turns when islandPill was last laid out
    private volatile float[] cachedHole;  // the camera hole, cached on the UI thread (layoutScreen runs off it)
    private final RectF islandPill = new RectF();  // guarded by lock, in this view's coordinates, empty when off
    private final Paint islandPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private CutoutView cutoutView;  // phone only: the overlay that carries islandPill above the panel
    private final SharedPreferences macTouchPrefs;
    private final SharedPreferences.OnSharedPreferenceChangeListener macTouchChanged = (prefs, key) -> {
        if (MacTouchMode.changed(key)) refreshMacTouchMode();
    };
    /** iPad only: the "panel" prefs, so Settings' Panel zoom switch reaches a live view. */
    private final SharedPreferences padZoomPrefs;
    private final SharedPreferences.OnSharedPreferenceChangeListener padZoomChanged = (prefs, key) -> {
        if (key == null || PAD_ZOOM.equals(key)) {
            boolean takes = prefs.getBoolean(PAD_ZOOM, true);
            // Apply on the main thread: zoomTakes is read and written there by the gesture.
            post(() -> applyZoomTakes(takes));
        }
    };
    private MacTouchMode touchMode;     // main thread: mode of the live contacts
    private final MacMenuBar menuBar;
    private final MacTouchMouse touchMouse;
    private final int[] pointerOfFinger = new int[MAX_FINGERS];
    /** Where each finger last was on the panel (0 to 1 each way), for a cancel that no event brings. */
    private final float[] fingerX = new float[MAX_FINGERS], fingerY = new float[MAX_FINGERS];
    /** Active stylus contact forwarded to the current link, and its last normalized position. */
    private int stylusPointerId = -1;
    private float stylusX, stylusY;
    private boolean mouseHasLast;
    private final float[] mousePosition = new float[2];
    private float mouseLastX, mouseLastY;
    private int mouseButtons;
    private boolean mouseSplashPress;  // a press the splash took: none of it goes to the desktop
    private volatile boolean naturalScroll;
    /**
     * The GPU layer's count of frames when this boot began (clearFailure): a frame since then is
     * this boot's own, and the layer shows the panel. The count is the process's and never goes
     * back, so a boot whose window server draws on the processor is not taken for the one before.
     */
    private static volatile long layerFramesAtBoot;
    private boolean waking;            // main thread: the touch under way is the side button
    private volatile String status = "", statusDetail = "";  // none for an ordinary boot
    private volatile boolean failed;  // the boot ended: the word and its reason are the screen, and the layer is hidden
    private final Object drawLock = new Object();  // one drawing at a time: the link's thread, the main one, a boot's
    private PanelLink link;

    private final BootAnimation animation = new BootAnimation();
    private long downSince = SystemClock.uptimeMillis();  // guarded by lock; when iOS was last seen missing
    private long splashStart;          // guarded by lock; when the animation began, 0 while it is not shown
    private long splashFade;           // guarded by lock; when it began to fade into the picture, or 0
    private boolean orientationSynced; // guarded by lock; resynced orientation once Home Screen appeared
    private static volatile BootStats orientationSyncedBoot;  // boot whose first Home Screen resync ran
    private boolean orientationResyncPosted;  // guarded by lock; orientationResync is yet to run
    private volatile Runnable onOrientationResynced;  // told on the main thread after orientationResync
    private long readyStamp;           // guarded by lock; last observed home-ready lastModified()
    private final Runnable orientationResync = () -> {
        synchronized (lock) { orientationResyncPosted = false; }
        updateQuarterTurns(getWidth(), getHeight());
        PanelLink target;
        synchronized (lock) { target = link; }
        if (target != null) target.resyncOrientation();
        Runnable told = onOrientationResynced;
        if (told != null) told.run();
    };
    private final Runnable pendingRotationLayout = () -> {
        int w = getWidth(), h = getHeight();
        if (w > 0 && h > 0) {
            layoutScreen(w, h);
            draw();
        }
    };
    private boolean ticking;           // main thread: a frame callback is pending
    private final Choreographer.FrameCallback tick = nanos -> {
        ticking = false;
        draw();
        keepMoving();
    };

    PanelView(Context context) {
        super(context);
        Device device = Device.current(context);
        watch = device == Device.WATCH;
        mac = device == Device.MAC;
        int slop = ViewConfiguration.get(context).getScaledTouchSlop();
        menuBar = mac ? new MacMenuBar(device.home(context), slop, this::sendDirect) : null;
        touchMouse = mac ? new MacTouchMouse(slop, this::sendContacts) : null;
        phoneDisplayPrefs = device == Device.PHONE
                ? context.getSharedPreferences(PhoneDisplay.PREFS, Context.MODE_PRIVATE) : null;
        macTouchPrefs = mac ? context.getSharedPreferences("panel", Context.MODE_PRIVATE) : null;
        padZoomPrefs = device == Device.PAD ? context.getSharedPreferences("panel", Context.MODE_PRIVATE) : null;
        islandPrefs = device == Device.PHONE ? context.getSharedPreferences("panel", Context.MODE_PRIVATE) : null;
        cutout = islandPrefs != null ? cutoutStyle(islandPrefs) : CUTOUT_OFF;
        islandPaint.setColor(Color.BLACK);
        cutoutView = islandPrefs != null ? new CutoutView(context) : null;
        if (mac) {
            setPointerIcon(PointerIcon.getSystemIcon(context, PointerIcon.TYPE_NULL));
            naturalScroll = MacDesktop.effectiveNaturalScroll(MacDesktopPrefs.load(context));
            int[] geom = Device.macPanelGeometry(context);
            defaultAspect = (float) geom[0] / geom[1];
        } else {
            defaultAspect = device.aspect;
        }
        readyAtLatest = watch ? WATCH_READY_MS : mac ? MAC_READY_MS : READY_AT_LATEST_MS;
        saverOn = saverOnNow();
        zoomButton = device == Device.PAD ? new ZoomButton(context) : null;
        if (device.ios()) setPointerIcon(android.view.PointerIcon.getSystemIcon(context, android.view.PointerIcon.TYPE_NULL));
        if (padZoomPrefs != null)
            zoomTakes = padZoomPrefs.getBoolean(PAD_ZOOM, true);
        if (zoomButton != null && !zoomTakes)
            zoomButton.setContentDescription(context.getString(R.string.pad_zoom_panel));
        getHolder().addCallback(this);
        textPaint.setColor(Color.LTGRAY);
        textPaint.setTextAlign(Paint.Align.CENTER);
        java.util.Arrays.fill(pointerOfFinger, -1);
        touchMode = currentTouchMode();
    }

    @Override
    protected void onAttachedToWindow() {
        super.onAttachedToWindow();
        if (phoneDisplayPrefs != null) {
            phoneDisplayPrefs.registerOnSharedPreferenceChangeListener(phoneDisplayChanged);
            refreshPixelPerfect(phoneDisplayPrefs);
        }
        if (macTouchPrefs != null) {
            macTouchPrefs.registerOnSharedPreferenceChangeListener(macTouchChanged);
            refreshMacTouchMode();
        }
        if (padZoomPrefs != null)
            padZoomPrefs.registerOnSharedPreferenceChangeListener(padZoomChanged);
        if (islandPrefs != null) {
            islandPrefs.registerOnSharedPreferenceChangeListener(islandChanged);
            post(attachCutout);
        }
        getContext().getContentResolver().registerContentObserver(
                Settings.Global.getUriFor("low_power"), false, saverObserver);
        if (requestedHz > 0) applyRateNow();
    }

    @Override
    protected void onDetachedFromWindow() {
        if (mac) cancelContacts(SystemClock.uptimeMillis() * 1000000L);
        if (phoneDisplayPrefs != null) {
            phoneDisplayPrefs.unregisterOnSharedPreferenceChangeListener(phoneDisplayChanged);
        }
        if (macTouchPrefs != null) macTouchPrefs.unregisterOnSharedPreferenceChangeListener(macTouchChanged);
        if (padZoomPrefs != null) padZoomPrefs.unregisterOnSharedPreferenceChangeListener(padZoomChanged);
        if (islandPrefs != null) {
            islandPrefs.unregisterOnSharedPreferenceChangeListener(islandChanged);
            post(detachCutout);
        }
        getContext().getContentResolver().unregisterContentObserver(saverObserver);
        super.onDetachedFromWindow();
    }

    /** What the screen says while there is no picture. */
    void setStatus(String line, String detail) {
        status = line;
        statusDetail = detail;
        draw();
    }

    /** The boot ended before the Home Screen: the reason takes the screen, frames or not. */
    void showFailure(String line, String detail) {
        status = line;
        statusDetail = detail;
        failed = true;  // the layer stays the guest's: failed hides it in draw and placeLayer
        draw();
    }

    /** A reconnect keeps the current frame baseline unless a failure was covering the panel. */
    void clearFailure(boolean reset) {
        if (!reset && !failed) return;
        layerFramesAtBoot = DisplayLink.frames();
        requestedHz = 0;  // the last boot's rate goes with it: the new guest reports its own
        failed = false;
        status = "";
        statusDetail = "";
        draw();
    }

    void setLink(PanelLink link) {
        if (mac && this.link != link) cancelContacts(SystemClock.uptimeMillis() * 1000000L);
        int q;
        synchronized (lock) {
            this.link = link;
            q = quarterTurns;
        }
        if (link != null) link.setDisplayQuarterTurns(q);
        onConnection(link, 0);
    }

    /**
     * Whether SpringBoard has been shown the panel's orientation since its Home Screen came up.
     * It starts upright; any other orientation takes the re-send after the Home Screen
     * appears (orientationResync), which a lock must not come before. Any thread.
     */
    boolean orientationSettled() {
        synchronized (lock) { return quarterTurns == 0 || (orientationSynced && !orientationResyncPosted); }
    }

    /** Told (on the main thread) each time the panel has re-sent its orientation to SpringBoard. */
    void onOrientationResynced(Runnable r) {
        onOrientationResynced = r;
    }

    /**
     * Shows SpringBoard the panel's orientation again (any thread): the resync after the Home
     * Screen appeared went while an orientation lock held it (OrientationLockSync).
     */
    void resyncOrientation() {
        post(() -> {
            PanelLink target;
            synchronized (lock) { target = link; }
            if (target != null) target.resyncOrientation();
        });
    }

    /** Recomputes orientation from Android's Display and syncs layer transform + guest HID orientation. */
    void syncRotation() {
        if (watch || mac) return;
        int w = getWidth(), h = getHeight();
        int q = updateQuarterTurns(w, h);
        if (w > 0 && h > 0) {
            // Apply immediately for the current bounds (handles split-screen/PiP and 180-degree
            // flips where view dimensions stay unchanged). If Android still has a resize pending,
            // schedule a coalesced follow-up pass once layout settles.
            layoutScreen(w, h);
            draw();
            boolean expectLandscape = (q == 1 || q == 3);
            if (w != h && (w > h) != expectLandscape) {
                removeCallbacks(pendingRotationLayout);
                post(pendingRotationLayout);
            }
        }
    }

    // Large displays can ignore the activity orientation request. Keep frames, touch
    // coordinates and sensor reports in the same orientation even in a wide window.
    void setPortraitLocked(boolean locked) {
        if (portraitLocked == locked) return;
        cancelTouches();
        portraitLocked = locked;
        syncRotation();
    }

    private int updateQuarterTurns(int width, int height) {
        int q = 0;
        if (!watch && !mac && !portraitLocked) {
            Display d = getDisplay();
            int rot = d != null ? d.getRotation() : Surface.ROTATION_0;
            q = rot & 3;
            boolean naturalLandscape = false;
            if (d != null) {
                Display.Mode mode = d.getMode();
                if (mode != null && mode.getPhysicalWidth() > 0 && mode.getPhysicalHeight() > 0) {
                    naturalLandscape = mode.getPhysicalWidth() > mode.getPhysicalHeight();
                } else if (width > 0 && height > 0) {
                    naturalLandscape = (q == Surface.ROTATION_0 || q == Surface.ROTATION_180)
                            ? (width > height)
                            : (height > width);
                }
            }
            if (naturalLandscape) q = (q + 1) & 3;
        }
        PanelLink target;
        synchronized (lock) {
            quarterTurns = q;
            target = link;
        }
        if (target != null) target.setDisplayQuarterTurns(q);
        return q;
    }

    // ---- drawing ----

    @Override
    protected void onLayout(boolean changed, int left, int top, int right, int bottom) {
        super.onLayout(changed, left, top, right, bottom);
        if (cutoutView != null) cutoutView.invalidate();
        if (Build.VERSION.SDK_INT >= 29) updateGestureExclusion(right - left, bottom - top);
    }

    void onDensityChanged() {
        if (zoomButton != null) {
            float d = getResources().getDisplayMetrics().density;
            int size = Math.round(ZOOM_BUTTON_DP * d);
            int margin = Math.round(ZOOM_BUTTON_MARGIN_DP * d);
            android.view.ViewGroup.LayoutParams raw = zoomButton.getLayoutParams();
            if (raw instanceof FrameLayout.LayoutParams) {
                FrameLayout.LayoutParams lp = (FrameLayout.LayoutParams) raw;
                lp.width = size;
                lp.height = size;
                lp.leftMargin = margin;
                lp.bottomMargin = margin;
                zoomButton.setLayoutParams(lp);
            }
            zoomButton.invalidate();
        }
        synchronized (lock) {
            trackpadDrawn = false;
        }
        if (Build.VERSION.SDK_INT >= 29) updateGestureExclusion(getWidth(), getHeight());
        draw();
    }

    private void updateControls() {
        if (zoomButton != null) zoomButton.setVisibility(!failed && showsIos() ? VISIBLE : INVISIBLE);
        if (Build.VERSION.SDK_INT >= 29) updateGestureExclusion(getWidth(), getHeight());
    }

    /** Both the zoom button and the gesture exclusion area follow panel visibility on the main thread. */
    private void refreshControls() {
        if (zoomButton == null && Build.VERSION.SDK_INT < 29) return;
        if (Looper.myLooper() == Looper.getMainLooper()) {
            updateControls();
        } else if (controlsRefreshQueued.compareAndSet(false, true)) {
            post(controlsRefresh);
        }
    }

    /**
     * Excludes the middle 200 dp of the left edge (Android's per-edge cap) from system Back
     * gestures while iOS is showing, and clears exclusions while iOS is unavailable so Android
     * Back still exits the task during boot, sleep, or disconnect. The right edge is left to
     * Android along its whole length: a back from it is iOS's Home (MainActivity), which a strip
     * of the edge where it did nothing would make hard to find. That costs the few swipes iOS
     * apps take from the right edge (Safari's forward): they reached iOS in that strip alone
     * before, and reach it nowhere on the edge now.
     */
    @android.annotation.TargetApi(29)
    private void updateGestureExclusion(int width, int height) {
        if (!showsIos()) {
            if (exclusionActive || exclusionWidth != 0) {
                exclusionActive = false;
                exclusionWidth = exclusionHeight = 0;
                setSystemGestureExclusionRects(Collections.emptyList());
            }
            return;
        }
        if (width <= 0 || height <= 0) return;
        float density = getResources().getDisplayMetrics().density;
        if (exclusionActive && width == exclusionWidth && height == exclusionHeight
                && density == exclusionDensity) return;
        int exclW = Math.min(width / 2, (int) Math.ceil(GESTURE_EXCLUSION_WIDTH_DP * density));
        int exclH = Math.min(height, (int) (GESTURE_EXCLUSION_HEIGHT_DP * density));
        if (exclW <= 0 || exclH <= 0) return;
        exclusionActive = true;
        exclusionWidth = width;
        exclusionHeight = height;
        exclusionDensity = density;
        int exclTop = (height - exclH) / 2;
        setSystemGestureExclusionRects(Collections.singletonList(
                new Rect(0, exclTop, exclW, exclTop + exclH)));
    }

    @Override
    public void surfaceCreated(SurfaceHolder holder) {
        boolean hasExternal;
        synchronized (lock) {
            surfaceReady = true;
            surfaceCleared = false;
            trackpadDrawn = false;
            downSince = SystemClock.uptimeMillis();  // nobody saw how long it has been down
            hasExternal = externalHolder != null;
        }
        if (!hasExternal) {
            DisplayLink.surface(this, holder.getSurface());
            syncCursorLayer();
            placeLayer();
            applyRateNow();
        }
        draw();
        keepMoving();
    }

    @Override
    public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
        boolean hasExternal;
        synchronized (lock) {
            hasExternal = externalHolder != null;
            surfaceCleared = false;
            if (hasExternal) trackpadDrawn = false;
        }
        if (!hasExternal) layoutScreen(width, height);
        draw();
    }

    @Override
    public void surfaceDestroyed(SurfaceHolder holder) {
        endFling();
        if (ticking) {
            ticking = false;
            Choreographer.getInstance().removeFrameCallback(tick);
        }
        boolean hasExternal;
        synchronized (drawLock) {
            synchronized (lock) {
                surfaceReady = false;
                surfaceCleared = false;
                trackpadDrawn = false;
                hasExternal = externalHolder != null;
            }
            if (!hasExternal) DisplayLink.surface(this, null);
        }
    }

    /**
     * Routes rendering to an external display's SurfaceView, or back to the phone view when
     * null. The GPU layer is parented to the view that draws, so it follows onto that display.
     */
    void setExternalSurface(SurfaceView view, int width, int height) {
        SurfaceHolder holder = view != null ? view.getHolder() : null;
        SurfaceView activeView;
        android.view.Surface activeSurface;
        int layoutW, layoutH;
        boolean targetChanged, routingChanged;
        synchronized (drawLock) {
            synchronized (lock) {
                if (holder == externalHolder && width == externalWidth && height == externalHeight) return;
                targetChanged = holder != externalHolder;
                routingChanged = (holder != null) != (externalHolder != null);
                externalHolder = holder;
                externalWidth = width;
                externalHeight = height;
                if (targetChanged) surfaceCleared = false;
                if (holder != null) {
                    trackpadDrawn = false;
                    activeView = view;
                    activeSurface = holder.getSurface();
                    layoutW = width > 0 ? width : getWidth();
                    layoutH = height > 0 ? height : getHeight();
                } else {
                    activeView = this;
                    activeSurface = surfaceReady ? getHolder().getSurface() : null;
                    layoutW = getWidth();
                    layoutH = getHeight();
                }
            }
            if (routingChanged) {
                cancelTouches();
                touchMode = currentTouchMode();
            }
            if (targetChanged) {
                DisplayLink.surface(this, activeView, activeSurface);
                if (activeSurface != null) syncCursorLayer();
            }
        }
        if (layoutW > 0 && layoutH > 0) layoutScreen(layoutW, layoutH);
        placeLayer();
        if (targetChanged) applyRateNow();
        draw();
        keepMoving();
    }

    private void refreshPixelPerfect(SharedPreferences prefs) {
        boolean enabled = prefs.getBoolean(PhoneDisplay.PIXEL_PERFECT, false);
        if (enabled == pixelPerfect) return;
        cancelTouches();
        pixelPerfect = enabled;
        syncRotation();
    }

    /** The cutout the preferences choose (CUTOUT_*); the older Dynamic Island switch when the style is unset. */
    static int cutoutStyle(SharedPreferences prefs) {
        String style = prefs.getString(NOTCH_STYLE, null);
        return "island".equals(style) ? CUTOUT_ISLAND : "notch".equals(style) ? CUTOUT_NOTCH : CUTOUT_OFF;
    }

    private void refreshDynamicIsland(SharedPreferences prefs) {
        int style = cutoutStyle(prefs);
        if (style == cutout) return;
        cancelTouches();
        cutout = style;
        if (cutoutView != null) cutoutView.setVisibility(style == CUTOUT_OFF ? INVISIBLE : VISIBLE);
        syncRotation();
    }

    /** Puts the cutout overlay above the panel in its parent, once the panel has one. */
    private final Runnable attachCutout = () -> {
        ViewGroup parent = getParent() instanceof ViewGroup ? (ViewGroup) getParent() : null;
        if (cutoutView == null || parent == null || cutoutView.getParent() != null || !isAttachedToWindow()) return;
        parent.addView(cutoutView, parent.indexOfChild(this) + 1,
                new ViewGroup.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        cutoutView.setVisibility(cutout == CUTOUT_OFF ? INVISIBLE : VISIBLE);
        cutoutView.invalidate();
    };

    /** Takes the overlay out again when the panel leaves its window, after the parent's traversal. */
    private final Runnable detachCutout = () -> {
        if (cutoutView == null || isAttachedToWindow() || !(cutoutView.getParent() instanceof ViewGroup)) return;
        ((ViewGroup) cutoutView.getParent()).removeView(cutoutView);
    };

    /**
     * The centre of the camera hole in this view's coordinates, when the window reports a cutout
     * in its top eighth; null otherwise (no cutout, or before the window has insets).
     */
    private float[] punchHole() {
        // layoutScreen runs on the panel-link reader thread too, where getRootWindowInsets is not
        // safe to query repeatedly; use the hole the UI thread last cached, refreshing only on it.
        if (android.os.Looper.myLooper() == android.os.Looper.getMainLooper()) {
            float[] found = findPunchHole();
            cachedHole = found;
            return found;
        }
        return cachedHole;
    }

    /** The camera hole in view coordinates {centerX, centerY, width, height}, null if none. */
    private float[] findPunchHole() {
        if (Build.VERSION.SDK_INT < 28) return null;
        android.view.WindowInsets insets = getRootWindowInsets();
        android.view.DisplayCutout dc = insets != null ? insets.getDisplayCutout() : null;
        if (dc == null) return null;
        int windowH = getRootView().getHeight(), windowW = getRootView().getWidth();
        int[] at = new int[2];
        getLocationInWindow(at);
        for (Rect r : dc.getBoundingRects()) {
            // Accept the cutout on whichever edge Android reports it: top band in portrait, a side
            // band in landscape (the phone turned), or the bottom band upside-down.
            boolean inTop = r.centerY() < windowH / 8f;
            boolean inBottom = r.centerY() > windowH * 7 / 8f;
            boolean inSide = r.centerX() < windowW / 8f || r.centerX() > windowW * 7 / 8f;
            if (inTop || inBottom || inSide)
                return new float[] {r.centerX() - at[0], r.centerY() - at[1], r.width(), r.height()};
        }
        return null;
    }

    /** The panel's rectangle, centered in the view. */
    private void layoutScreen(int width, int height) {
        int q = updateQuarterTurns(width, height);
        float aspect = defaultAspect;
        int panelWidth = 0, panelHeight = 0;
        long hostSize = 0;  // the host's, where the layout is made for it
        synchronized (lock) {
            if (frame != null) {
                aspect = (float) frame.getWidth() / frame.getHeight();
                panelWidth = frame.getWidth();
                panelHeight = frame.getHeight();
            }
        }
        if (panelWidth == 0 && !watch) {
            // Hardware rendering: the pictures go to the layer, not through the link's frames, so
            // the shape is the one the host's pictures carry, which is the guest's panel. Without
            // it the panel keeps the shape Device gives: the iPhone's, however the guest draws.
            // A watch keeps Device's: the GPU's host draws the iPhone's panel there too, and the
            // case around the panel is sized from the watch's own (WatchCase).
            hostSize = DisplayLink.frameSize();
            int w = (int) (hostSize >>> 32), h = (int) hostSize;
            if (w > 0 && h > 0) {
                aspect = (float) w / h;
                panelWidth = w;
                panelHeight = h;
            } else {
                hostSize = 0;
            }
        }
        boolean rotated = (q & 1) != 0;
        int frameWidth = rotated ? panelHeight : panelWidth;
        int frameHeight = rotated ? panelWidth : panelHeight;
        float displayAspect = rotated && aspect > 0f ? 1f / aspect : aspect;
        float w = Math.min(width, height * displayAspect), h;
        if (watch) {
            w *= WATCH_FILL;
            if (panelWidth == 0) panelWidth = Device.WATCH.panelWidth;
            // Whole pixels where there is room for two or more of them; a small window takes what fits.
            if (w >= 2 * panelWidth) w = (float) Math.floor(w / panelWidth) * panelWidth;
        }
        h = w / displayAspect;
        boolean nativeSize = pixelPerfect && frameWidth > 0 && frameHeight > 0
                && frameWidth <= width && frameHeight <= height;
        if (nativeSize) {
            w = frameWidth;
            h = frameHeight;
        } else if (!watch && !mac && zoomButton == null && Math.abs(width / displayAspect - height) <= width / 320f) {
            // A guest height rounded to an even point can leave a hairline at either edge.
            w = width;
            h = height;
        }
        laidOutSize = hostSize;  // 0 where the rectangle is not made for the host's pictures
        float left = (width - w) / 2, top = (height - h) / 2, bottom = top + h;
        int l, t, r, b;
        synchronized (lock) {
            if (zoomButton != null && zoom > 1f) {
                // Larger, about the point the fingers left in the middle; never further than
                // its own edge, so no side of the view is empty that the panel could fill.
                w *= zoom;
                h *= zoom;
                left = w <= width ? (width - w) / 2 : Math.max(width - w, Math.min(0, width / 2f - zoomX * w));
                top = h <= height ? (height - h) / 2 : Math.max(height - h, Math.min(0, height / 2f - zoomY * h));
                zoomX = (width / 2f - left) / w;
                zoomY = (height / 2f - top) / h;
            }
            // Top cutout (phone): the overlay's pill, in this view's coordinates. It is not drawn
            // with the picture, so it does not depend on the frame or the GPU layer. The notch is
            // portrait-only (a real iPhone de-emphasizes it in landscape); the Dynamic Island stays,
            // turning to the camera's side in landscape as the real one does.
            islandPill.setEmpty();
            if (cutout != CUTOUT_OFF) {
                boolean notch = cutout == CUTOUT_NOTCH;
                float[] hole = punchHole();  // {centerX, centerY, width, height} in view coords, or null
                if (q == 0 || q == 2) {
                    // Portrait or upside-down: the cutout is on the guest's top/bottom edge, over the
                    // camera hole, sized off the panel width. The island floats below the status bar;
                    // the notch hugs the edge.
                    float pw = w * (notch ? NOTCH_WIDTH_FRAC : ISLAND_WIDTH_FRAC);
                    float ph = w * (notch ? NOTCH_HEIGHT_FRAC : ISLAND_HEIGHT_FRAC);
                    // Use the camera only when the hole rect actually overlaps the panel on the
                    // expected edge; a side-edge or off-panel camera falls back to the centred
                    // margin placement so the cutout is not dragged into the guest's middle or a
                    // corner.
                    boolean topEdge = hole != null && hole[1] - hole[3] / 2f < top + h * 0.25f
                            && hole[1] + hole[3] / 2f > top;
                    boolean bottomEdge = hole != null && hole[1] + hole[3] / 2f > bottom - h * 0.25f
                            && hole[1] - hole[3] / 2f < bottom;
                    boolean overlapsX = hole != null && hole[0] + hole[2] / 2f > left
                            && hole[0] - hole[2] / 2f < left + w;
                    boolean useHole = (q == 2 ? bottomEdge : topEdge) && overlapsX;
                    float cx = useHole ? hole[0] : left + w / 2f;
                    float pillLeft = Math.max(left, Math.min(left + w - pw, cx - pw / 2f));
                    if (q == 2) {  // upside-down: the camera is at the bottom
                        float pillBottom = bottom - w * ISLAND_MARGIN_FRAC;
                        if (!notch && useHole) {
                            // Centre the pill on the hole so both its edges are covered.
                            pillBottom = hole[1] + ph / 2f;
                            pillBottom = Math.min(bottom, Math.max(top + ph, pillBottom));
                        }
                        islandPill.set(pillLeft, notch ? bottom - ph : pillBottom - ph, pillLeft + pw, notch ? bottom : pillBottom);
                    } else {
                        float pillTop = top + w * ISLAND_MARGIN_FRAC;
                        if (!notch && useHole) {
                            // Centre the pill on the hole so both its edges are covered.
                            pillTop = hole[1] - ph / 2f;
                            pillTop = Math.max(top, Math.min(top + h - ph, pillTop));
                        }
                        islandPill.set(pillLeft, notch ? top : pillTop, pillLeft + pw, (notch ? top : pillTop) + ph);
                    }
                    cutoutQuadrant = q;
                } else {
                    // Landscape: the island rotates to the guest's top edge (centred on the panel,
                    // portrait pill size); the notch is a HARDWARE cutout at the camera's side edge —
                    // it stays over the physical hole, which Android now reports on a side edge.
                    if (notch) {
                        float pw = h * NOTCH_HEIGHT_FRAC, ph = h * NOTCH_WIDTH_FRAC;  // rotated 90°
                        float cy = hole != null ? hole[1] : top + h / 2f;  // centre on the hole vertically
                        boolean leftEdge = q == 1;  // camera side
                        float sideX = leftEdge ? left : left + w - pw;
                        if (hole != null) {
                            // The hole's centre along the panel's vertical axis, mapped from the
                            // window's side-edge cutout. Left edge in landscape = top in portrait.
                            float along = leftEdge ? hole[1] : hole[1];
                            cy = Math.max(top + ph / 2f, Math.min(top + h - ph / 2f, along));
                        }
                        float pillTop = Math.max(top, Math.min(top + h - ph, cy - ph / 2f));
                        islandPill.set(sideX, pillTop, sideX + pw, pillTop + ph);
                    } else {
                        // Island: top-centre of the panel, portrait pill size (sized off the height).
                        float pw = h * ISLAND_WIDTH_FRAC, ph = h * ISLAND_HEIGHT_FRAC;
                        float pillLeft = left + (w - pw) / 2f;
                        islandPill.set(pillLeft, top + h * ISLAND_MARGIN_FRAC, pillLeft + pw,
                                top + h * ISLAND_MARGIN_FRAC + ph);
                    }
                    cutoutQuadrant = q;
                }
            }
            l = Math.round(left);
            t = Math.round(top);
            r = Math.round(left + w);
            b = Math.round(top + h);
            if (w <= width) {
                l = Math.max(0, l);
                r = Math.min(width, r);
            }
            if (h <= height) {
                t = Math.max(0, t);
                b = Math.min(height, b);
            }
            screen.set(l, t, r, b);
            nativeSizeLayout = nativeSize;
            outline.rewind();
            if (watch) outline.addRoundRect(screen, (r - l) * WATCH_CORNER, (r - l) * WATCH_CORNER, android.graphics.Path.Direction.CW);
        }
        if (cutoutView != null) cutoutView.postInvalidate();
        pixelScale = panelWidth > 0 ? (r - l) / (float) panelWidth : 0;
        placeLayer();
        Runnable told = onLayout;
        if (told != null) post(told);
    }

    /**
     * How the panel is seen (null: from the front), as WatchCase sees its case; `away` where
     * the watch has its back to the eye (or its edge): nothing of the panel shows then, and
     * no touch reaches it.
     */
    void pose(android.graphics.Matrix m, boolean away) {
        if (!hasPoseSource) hasPoseSource = true;
        boolean hidden;
        synchronized (lock) {
            boolean was = this.away;
            posed = m != null && m.invert(poseBack);
            if (posed) pose.set(m);
            this.away = away || (m != null && !posed);
            hidden = this.away && !was;
        }
        if (hidden) cancelTouches();  // no later event of theirs reaches iOS: they end here
        draw();
    }

    /**
     * Whether the panel can be seen from an angle: what the link brings is drawn here and can;
     * the GPU's layer is the system's, which lays it flat. A layer that starts to show after
     * the watch was turned lies flat at once all the same: draw and onTouchEvent ask this for
     * themselves, and WatchCase, which looks again while it is turned, straightens its case.
     */
    boolean canPose() {
        return DisplayLink.frames() == layerFramesAtBoot;
    }

    private MacTouchMode currentTouchMode() {
        if (!mac) return MacTouchMode.TOUCHSCREEN;
        return externalHolder != null ? MacTouchMode.TRACKPAD : MacTouchMode.get(macTouchPrefs);
    }

    private void refreshMacTouchMode() {
        MacTouchMode mode = currentTouchMode();
        if (mode == touchMode) return;
        cancelContacts(SystemClock.uptimeMillis() * 1000000L);
        touchMode = mode;
    }

    /** Cancel contacts in the mode in which they began. Leave an independent mouse drag alone. */
    private void cancelContacts(long now) {
        endFling();
        if (menuBar != null) menuBar.cancel();
        if (touchMouse != null) touchMouse.cancel(now);
        if (link == null) return;
        for (int f = 0; f < MAX_FINGERS; f++) {
            if (pointerOfFinger[f] == -1 || pointerOfFinger[f] == SYNTHETIC) continue;
            link.touch(now, f, PanelLink.CANCEL, fingerX[f], fingerY[f], touchMode != MacTouchMode.TOUCHSCREEN);
            pointerOfFinger[f] = -1;
        }
        if (stylusPointerId >= 0) {
            link.stylus(now, PanelLink.STYLUS_CANCEL, 0, stylusX, stylusY, 0f, 0f, 0f);
            stylusPointerId = -1;
        }
        if (waking) {
            waking = false;
            refreshControls();
            link.key(PanelLink.USAGE_POWER, false);
        }
    }

    void cancelTouches() {
        long now = SystemClock.uptimeMillis() * 1000000L;
        cancelContacts(now);
        if (link == null) return;
        mouseHasLast = false;
        mouseSplashPress = false;
        if (mouseButtons != 0) {
            mouseButtons = 0;
            link.pointer(now, 0, 0, 0f, 0f);
        }
    }

    static final class PerformanceSnapshot {
        final long linkFrames;
        final boolean connected, panelOn;
        final int requestedHz;

        private PerformanceSnapshot(long linkFrames, boolean connected, boolean panelOn, int requestedHz) {
            this.linkFrames = linkFrames;
            this.connected = connected;
            this.panelOn = panelOn;
            this.requestedHz = requestedHz;
        }
    }

    PerformanceSnapshot performanceSnapshot() {
        synchronized (lock) {
            return new PerformanceSnapshot(linkFrames, connected, panelOn, requestedHz);
        }
    }

    /** The panel's rectangle in this view, and how many of this screen's pixels one of its own is. */
    void screen(RectF out) {
        synchronized (lock) { out.set(screen); }
    }

    float pixelScale() {
        return pixelScale;
    }

    /** Told (on the main thread) when the panel's rectangle changes. */
    void onLayout(Runnable r) {
        onLayout = r;
    }

    /** Where the GPU's own pictures go, when the host sends those (DisplayLink), and how much they show. */
    private void placeLayer() {
        int l, t, w, h, q;
        float alpha;
        synchronized (lock) {
            l = Math.round(screen.left);
            t = Math.round(screen.top);
            w = Math.round(screen.right) - l;
            h = Math.round(screen.bottom) - t;
            q = quarterTurns;
            alpha = shown(SystemClock.uptimeMillis());
        }
        // A failure keeps the layer hidden here too: a relayout or a power update must not
        // bring it back over the reason.
        DisplayLink.alpha(this, failed ? 0 : alpha);
        DisplayLink.panel(this, l, t, w, h, q, panelOn);
    }

    private void draw() {
        synchronized (drawLock) {  // the link's thread, the main one and a boot's all draw
            float alpha;
            boolean byFrame;
            boolean triggerOrientationResync = false;
            SurfaceHolder target;
            boolean showTrackpad;
            boolean layerOnScreen = DisplayLink.onScreen(this);
            synchronized (lock) {
                target = externalHolder != null ? externalHolder : (surfaceReady ? getHolder() : null);
                if (target == null) return;
                if (layerOnScreen) frame = null;
                showTrackpad = externalHolder != null && surfaceReady;
                byFrame = frame == null;  // the link's pictures, not the GPU's, are the panel here
            }
            // The link's frames give the shape once they come; under hardware rendering none do,
            // so the shape is the size its pictures carry, and a size that is not the one the
            // rectangle was made for makes it again (the first picture comes after the surface's
            // first layout; the app coming back to the front makes one too).
            if (byFrame) layoutByFrameSize();
            boolean needCanvas;
            long now;
            float shown;
            synchronized (lock) {
                target = externalHolder != null ? externalHolder : (surfaceReady ? getHolder() : null);
                if (target == null) return;
                showTrackpad = externalHolder != null && surfaceReady && !trackpadDrawn;
                now = SystemClock.uptimeMillis();
                shown = iosShown(now);
                boolean empty = !failed && frame == null && splashStart == 0;
                needCanvas = !empty || !surfaceCleared;
                alpha = shown(now);
                if (!failed && alpha > 0f && !orientationSynced) {
                    orientationSynced = true;
                    orientationResyncPosted = true;
                    if (stats != null) orientationSyncedBoot = stats;
                    triggerOrientationResync = true;
                }
            }
            if (needCanvas) {
                Canvas c = null;
                try {
                    c = target.lockHardwareCanvas();
                } catch (IllegalStateException | IllegalArgumentException ignored) {
                    // Surface torn down concurrently.
                }
                if (c != null) {
                    try {
                        synchronized (lock) {
                            c.drawColor(Color.BLACK);
                            c.save();
                            boolean turned = canPose();  // under the GPU's layer the panel lies flat
                            if (posed && turned) c.concat(pose);
                            if (away && turned) c.clipRect(0, 0, 0, 0);
                            else if (watch) c.clipPath(outline); else c.clipRect(screen);
                            if (failed) {
                                // The boot ended and the Home Screen never came: the reason is the screen,
                                // whatever the link still sends from a panel that answers but went nowhere.
                                drawFailure(c);
                            } else {
                                // The frames the link brings are under the animation, which fades off them;
                                // the GPU's layer is over it and fades in instead (placeLayer), the animation
                                // whole under it.
                                if (frame != null && panelOn && shown > 0) {
                                    if (quarterTurns == 0) {
                                        c.drawBitmap(frame, null, screen, bitmapPaint);
                                    } else {
                                        frameMatrix.reset();
                                        frameMatrix.postTranslate(-frame.getWidth() / 2f, -frame.getHeight() / 2f);
                                        frameMatrix.postRotate(quarterTurns == 1 ? 270f : (quarterTurns == 2 ? 180f : 90f));
                                        float rw = (quarterTurns & 1) != 0 ? frame.getHeight() : frame.getWidth();
                                        float rh = (quarterTurns & 1) != 0 ? frame.getWidth() : frame.getHeight();
                                        frameMatrix.postScale(screen.width() / rw, screen.height() / rh);
                                        frameMatrix.postTranslate(screen.centerX(), screen.centerY());
                                        c.drawBitmap(frame, frameMatrix, bitmapPaint);
                                    }
                                }
                                if (frame != null && panelOn && shown > 0 && canPose() && cursorVisible && cursorBitmap != null
                                        && cursorPanelW > 0 && cursorPanelH > 0 && cursorW > 0 && cursorH > 0) {
                                    float sx = screen.width() / cursorPanelW;
                                    float sy = screen.height() / cursorPanelH;
                                    RectF dst = new RectF(
                                            screen.left + cursorX * sx,
                                            screen.top + cursorY * sy,
                                            screen.left + (cursorX + cursorW) * sx,
                                            screen.top + (cursorY + cursorH) * sy);
                                    if (shown < 1f) {
                                        Paint cp = new Paint(bitmapPaint);
                                        cp.setAlpha((int) (255 * shown));
                                        c.drawBitmap(cursorBitmap, null, dst, cp);
                                    } else {
                                        c.drawBitmap(cursorBitmap, null, dst, bitmapPaint);
                                    }
                                }
                                if (splashStart != 0) drawSplash(c, splashTime(now), frame != null ? 1 - shown : 1);
                            }
                            c.restore();
                            surfaceCleared = !failed && frame == null && splashStart == 0;
                        }
                    } finally {
                        try { target.unlockCanvasAndPost(c); } catch (IllegalStateException | IllegalArgumentException ignored) { }
                    }
                }
            }
            if (triggerOrientationResync) {
                removeCallbacks(orientationResync);
                postDelayed(orientationResync, 300);
            }
            if (showTrackpad && drawTrackpad()) {
                synchronized (lock) { trackpadDrawn = true; }
            }
            // A failure shows nothing of the GPU's own layer, whatever the link says it has
            // ready: the reason is the screen.
            DisplayLink.alpha(this, failed ? 0 : alpha);
            refreshControls();
        }
    }

    private boolean drawTrackpad() {
        SurfaceHolder phone = getHolder();
        Canvas c = null;
        try {
            c = phone.lockHardwareCanvas();
        } catch (IllegalStateException | IllegalArgumentException ignored) {
            return false;
        }
        if (c == null) return false;
        try {
            int w = c.getWidth(), h = c.getHeight();
            float d = getResources().getDisplayMetrics().density;
            c.drawColor(0xFF0A0A0C);
            float pad = 16f * d, radius = 24f * d;
            RectF box = new RectF(pad, pad, Math.max(pad + 1, w - pad), Math.max(pad + 1, h - pad));
            Paint p = new Paint(Paint.ANTI_ALIAS_FLAG);
            p.setStyle(Paint.Style.FILL);
            p.setColor(0xFF111115);
            c.drawRoundRect(box, radius, radius, p);
            p.setStyle(Paint.Style.STROKE);
            p.setStrokeWidth(Math.max(1f, d));
            p.setColor(0xFF242429);
            c.drawRoundRect(box, radius, radius, p);

            p.setStyle(Paint.Style.FILL);
            p.setTextAlign(Paint.Align.CENTER);
            p.setColor(0xFFAEAEB2);
            p.setTextSize(16f * d);
            c.drawText("Trackpad", w / 2f, h * 0.48f, p);
            p.setColor(0xFF6E6E73);
            p.setTextSize(12f * d);
            c.drawText("1 finger move \u00b7 Tap click \u00b7 2 fingers right-click & scroll",
                    w / 2f, h * 0.48f + 24f * d, p);
            return true;
        } finally {
            try { phone.unlockCanvasAndPost(c); } catch (IllegalStateException | IllegalArgumentException ignored) { }
        }
    }

    /** The GPU draws above the SurfaceView canvas. Keep the button in the window above both. */
    View withZoomButton() {
        FrameLayout all = new FrameLayout(getContext());
        // The view that got the first finger keeps the whole gesture, even over the button.
        all.setMotionEventSplittingEnabled(false);
        all.addView(this);
        float d = getResources().getDisplayMetrics().density;
        int size = Math.round(ZOOM_BUTTON_DP * d);
        FrameLayout.LayoutParams layout = new FrameLayout.LayoutParams(size, size, Gravity.BOTTOM | Gravity.LEFT);
        layout.leftMargin = layout.bottomMargin = Math.round(ZOOM_BUTTON_MARGIN_DP * d);
        all.addView(zoomButton, layout);
        return all;
    }

    /**
     * The phone's cutout, drawn above the panel by its parent (the window), not by the panel: it is
     * always there while the style is on, whatever the frame or GPU layer draws, and it takes no touches.
     */
    private final class CutoutView extends View {
        private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final RectF pill = new RectF();

        CutoutView(Context context) {
            super(context);
            setClickable(false);
            setFocusable(false);
            setVisibility(INVISIBLE);
        }

        @Override
        protected void onDraw(Canvas c) {
            synchronized (lock) {
                if (islandPill.isEmpty()) return;
                pill.set(islandPill);
            }
            // The pill is in the panel's coordinates; the panel and this view share the parent's origin.
            c.translate(PanelView.this.getLeft() - getLeft(), PanelView.this.getTop() - getTop());
            float r = pill.height() / 2f;
            if (cutout == CUTOUT_NOTCH) {
                boolean landscape = (cutoutQuadrant & 1) != 0;
                r = (landscape ? pill.width() : pill.height()) * NOTCH_CORNER;
                c.drawRoundRect(pill, r, r, islandPaint);
                if (landscape) {
                    // On the camera's side edge: the corner toward the screen's bezel is square; the
                    // outward-facing side is rounded, matching the portrait notch's bottom corners.
                    if ((cutoutQuadrant & 1) != 0 && cutoutQuadrant == 1) c.drawRect(pill.left, pill.top, pill.left + r, pill.bottom, islandPaint);
                    else c.drawRect(pill.right - r, pill.top, pill.right, pill.bottom, islandPaint);
                } else if (cutoutQuadrant == 2) {
                    // Upside-down: the notch sits at the bottom edge, so square the BOTTOM corners.
                    c.drawRect(pill.left, pill.bottom - r, pill.right, pill.bottom, islandPaint);
                } else {
                    // Portrait: the notch sits at the top edge, so square the TOP corners.
                    c.drawRect(pill.left, pill.top, pill.right, pill.top + r, islandPaint);
                }
            } else {
                c.drawRoundRect(pill, r, r, islandPaint);
            }
        }
    }

    private final class ZoomButton extends View {
        private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);

        ZoomButton(Context context) {
            super(context);
            setVisibility(INVISIBLE);
            setContentDescription(context.getString(R.string.pad_zoom_guest));
            setOnClickListener(v -> setZoomTakes(!zoomTakes));
        }

        @Override
        protected void drawableStateChanged() {
            super.drawableStateChanged();
            invalidate();
        }

        @Override
        protected void onDraw(Canvas c) {
            float d = getResources().getDisplayMetrics().density;
            float x = getWidth() / 2f, y = getHeight() / 2f, r = Math.min(x, y);
            paint.setStyle(Paint.Style.FILL);
            paint.setColor(isPressed() ? 0xCC3A3A3C : 0xAA1C1C1E);
            c.drawCircle(x, y, r, paint);
            paint.setStyle(Paint.Style.STROKE);
            paint.setStrokeWidth(1.8f * d);
            paint.setStrokeCap(Paint.Cap.ROUND);
            paint.setColor(zoomTakes ? 0xFFFFFFFF : 0xFF8E8E93);
            float lens = r * 0.34f, cx = x - r * 0.08f, cy = y - r * 0.08f;
            c.drawCircle(cx, cy, lens, paint);
            float k = 0.7071f;
            c.drawLine(cx + lens * k, cy + lens * k, cx + lens * k + r * 0.3f, cy + lens * k + r * 0.3f, paint);
            c.drawLine(cx - lens * 0.5f, cy, cx + lens * 0.5f, cy, paint);
            if (zoomTakes) c.drawLine(cx, cy - lens * 0.5f, cx, cy + lens * 0.5f, paint);
        }
    }

    /** Whether two fingers zoom the view (true) or reach iPadOS as a pinch (false). Persisted. */
    private void setZoomTakes(boolean takes) {
        if (padZoomPrefs != null) padZoomPrefs.edit().putBoolean(PAD_ZOOM, takes).apply();
        // The preference listener applies the change (and keeps a second live view in step);
        // with no prefs it is applied here at once.
        if (padZoomPrefs == null) applyZoomTakes(takes);
    }

    /** Applies the zoom routing on the main thread: the gesture reads zoomTakes there. */
    private void applyZoomTakes(boolean takes) {
        if (zoomTakes == takes) return;
        zoomTakes = takes;
        if (!takes) zooming = false;  // a gesture the view held ends: the next is iPadOS's
        if (zoomButton != null) {
            zoomButton.setContentDescription(getContext().getString(takes ? R.string.pad_zoom_guest : R.string.pad_zoom_panel));
            zoomButton.invalidate();
        }
    }

    /**
     * Two fingers that are the view's: the panel grows by how far
     * they part and goes where they go, the point of it that was between them staying between
     * them. True while the gesture is the view's: iOS sees none of it.
     */
    private boolean zoomTouch(MotionEvent e) {
        int action = e.getActionMasked();
        if (!zoomTakes) return false;
        if (!zooming) {
            if (action != MotionEvent.ACTION_POINTER_DOWN || e.getPointerCount() != 2) return false;
            cancelTouches();  // the first finger's touch was iOS's until now: it ends there
            zooming = true;
            zoomSpan = 0;  // measured at the first move
        }
        if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) {
            zooming = false;
            return true;
        }
        if (action == MotionEvent.ACTION_POINTER_UP || action == MotionEvent.ACTION_POINTER_DOWN) {
            zoomSpan = 0;  // other fingers: the gesture goes on from where they are
            return true;
        }
        if (action != MotionEvent.ACTION_MOVE || e.getPointerCount() < 2) return true;
        float x0 = e.getX(0), y0 = e.getY(0), x1 = e.getX(1), y1 = e.getY(1);
        float span = (float) Math.hypot(x1 - x0, y1 - y0), mx = (x0 + x1) / 2, my = (y0 + y1) / 2;
        int width = getWidth(), height = getHeight();
        boolean reset = false;
        synchronized (lock) {
            if (zoomSpan <= 0 || screen.isEmpty()) {
                zoomSpan = Math.max(1f, span);
                zoomFrom = zoom;
                zoomAtX = (mx - screen.left) / Math.max(1f, screen.width());
                zoomAtY = (my - screen.top) / Math.max(1f, screen.height());
                return true;
            }
            float to = Math.max(1f, Math.min(ZOOM_MOST, zoomFrom * span / zoomSpan));
            float w = screen.width() / zoom * to, h = screen.height() / zoom * to;
            zoom = to;
            // The point that was between the fingers is between them still: the midpoint's travel pans.
            zoomX = (width / 2f - (mx - zoomAtX * w)) / w;
            zoomY = (height / 2f - (my - zoomAtY * h)) / h;
            // No side of the view goes empty that the panel could fill: the pan is bounded as
            // layoutScreen bounds it, so a fling cannot push the panel's edge past the view's.
            zoomX = w <= width ? 0.5f : Math.max(width / (2f * w), Math.min(1f - width / (2f * w), zoomX));
            zoomY = h <= height ? 0.5f : Math.max(height / (2f * h), Math.min(1f - height / (2f * h), zoomY));
            // Anchor on the view as clamped, so the next move pans from where the panel stands:
            // a drag back from past the edge is not held by the overshoot.
            zoomAtX = (mx - (width / 2f - zoomX * w)) / w;
            zoomAtY = (my - (height / 2f - zoomY * h)) / h;
            if (to <= 1f) {  // back to whole: centre it again so no pan strands it off-screen
                zoomX = zoomY = 0.5f;
                reset = true;
            }
        }
        if (reset) cancelTouches();  // a settled view is a fresh surface for the next touch
        layoutScreen(width, height);
        draw();
        return true;
    }

    /**
     * The boot ended before the Home Screen: what failed, and the log's word on it, where the
     * picture would be. The link can still answer (a panel that never reached SpringBoard):
     * frames do not take this away.
     */
    private void drawFailure(Canvas c) {
        textPaint.setAlpha(230);
        textPaint.setTextAlign(Paint.Align.CENTER);
        textPaint.setTextSize(screen.width() * 0.045f);
        c.drawText(status, screen.centerX(), screen.centerY() - screen.width() * 0.03f, textPaint);
        textPaint.setTextSize(screen.width() * 0.03f);
        float room = screen.width() * 0.92f;
        String said = statusDetail;  // one read: a boot's word can land meanwhile
        android.text.TextPaint line = new android.text.TextPaint(textPaint);
        line.setTextAlign(Paint.Align.LEFT);
        android.text.StaticLayout detail = android.text.StaticLayout.Builder
                .obtain(said, 0, said.length(), line, (int) room)
                .setAlignment(android.text.Layout.Alignment.ALIGN_CENTER)
                .setMaxLines(3)
                .setEllipsize(android.text.TextUtils.TruncateAt.END)
                .build();
        c.save();
        c.translate(screen.centerX() - room / 2, screen.centerY());
        detail.draw(c);
        c.restore();
    }

    /**
     * Lays the panel out again where the host's pictures are a size the rectangle was not made
     * for. The main thread's: the link calls it through DisplayLink.onFrameSize, and a draw does
     * it too, for a picture that came while the view was drawing.
     */
    void layoutByFrameSize() {
        long size = DisplayLink.frameSize();
        if (size == 0 || size == laidOutSize || watch) return;
        int w, h;
        synchronized (lock) {
            w = externalHolder != null && externalWidth > 0 ? externalWidth : getWidth();
            h = externalHolder != null && externalHeight > 0 ? externalHeight : getHeight();
        }
        if (w <= 0 || h <= 0) return;
        layoutScreen(w, h);
    }

    /** Clears the CPU fallback bitmap and its staging buffer once the GPU layer has completed on screen. */
    void onLayerShown() {
        if (!DisplayLink.onScreen(this)) return;
        boolean hadFrame;
        synchronized (lock) {
            if (link != null) link.releaseFrameBuffer();
            hadFrame = frame != null;
            frame = null;
        }
        if (hadFrame) draw();
    }

    /** Keeps the picture moving while the animation tells its story or fades, or may soon start. */
    private void keepMoving() {
        boolean moving;
        synchronized (lock) {
            long now = SystemClock.uptimeMillis();
            boolean up = up(now);
            moving = (surfaceReady || externalHolder != null) && (splashStart == 0 ? !up
                    : splashFade != 0 || up || now - splashStart < (long) (BootAnimation.INTRO * 1000));
        }
        if (moving && !ticking) {
            ticking = true;
            Choreographer.getInstance().postFrameCallback(tick);
        }
    }

    /** How far into its story the animation is at `now`, in seconds: it holds still at the end. Holds lock. */
    private float splashTime(long now) {
        return Math.min(BootAnimation.INTRO, (now - splashStart) / 1000f);
    }

    /**
     * How much of iOS shows at `now`, from 0 (the animation alone) to 1 (iOS alone), and
     * the animation's state moved on to then. Holds lock.
     */
    private float iosShown(long now) {
        if (!up(now)) {
            splashFade = 0;
            if (splashStart == 0 && now - downSince >= SPLASH_AFTER_MS) splashStart = now;
        } else if (splashStart != 0) {
            if (splashFade == 0 && homeShown(now) && now - splashStart >= (long) (BootAnimation.INTRO * 1000))
                splashFade = now;
            if (splashFade != 0 && now - splashFade >= SPLASH_FADE_MS) splashStart = splashFade = 0;
        }
        return shown(now);
    }

    /** The Apple logo is gone from iOS's screen, the Home Screen there (class comment). Holds lock. */
    private boolean homeShown(long now) {
        if (!ready) return true;  // up without a word (READY_AT_LATEST_MS): no telling
        long frames = DisplayLink.frames() + linkFrames;
        if (frames != framesSeen) {
            framesSeen = frames;
            lastFrameAt = now;
            if (firstFrameAt == 0 && frames != framesAtReady) firstFrameAt = now;
        }
        if (firstFrameAt == 0) return now - readyAt >= NO_FRAMES_MS;
        return now - lastFrameAt >= QUIET_MS || now - firstFrameAt >= MOVING_MS;
    }

    /** iOS is there with its Home Screen (or should be by now). Holds lock. */
    private boolean up(long now) {
        if (mac) return connected && (DisplayLink.frames() + linkFrames > 0 || now - connectedAt >= readyAtLatest);
        return connected && (ready || now - connectedAt >= readyAtLatest);
    }

    /** iosShown without moving anything on. Holds lock. */
    private float shown(long now) {
        if (splashStart == 0) return up(now) ? 1 : 0;  // not yet started: black
        return splashFade == 0 ? 0 : Math.min(1, (float) (now - splashFade) / SPLASH_FADE_MS);
    }

    /** The animation `t` seconds in, over the panel; under it, once its story is told, the status. */
    private void drawSplash(Canvas c, float t, float opacity) {
        int saved = opacity < 1 ? c.saveLayerAlpha(screen, (int) (255 * opacity)) : c.save();
        c.drawColor(Color.BLACK);
        float scale = Math.min(screen.width(), screen.height());
        float unit = scale * SPLASH_WIDTH / BootAnimation.WIDTH;
        float cy = screen.centerY() - (BootAnimation.TOP + BootAnimation.BOTTOM) / 2 * unit;
        animation.draw(c, screen.centerX(), cy, unit, t);
        float told = Math.max(0, Math.min(1, (t - BootAnimation.INTRO + 0.6f) / 0.6f));
        if (told > 0) {
            float y = cy + BootAnimation.BOTTOM * unit + scale * 0.14f;
            textPaint.setAlpha((int) (200 * told));
            textPaint.setTextSize(scale * 0.045f);
            c.drawText(status, screen.centerX(), y, textPaint);
            textPaint.setTextSize(scale * 0.03f);
            // The detail is a line of the log: a boot's failure can be longer than the panel is
            // wide, and its start - the process and its signal - is what is looked for. Two
            // lines, the second cut short, rather than one that loses both ends.
            float room = screen.width() * 0.92f;
            String said = statusDetail;  // one read: a boot's word can land meanwhile
            android.text.TextPaint line = new android.text.TextPaint(textPaint);
            line.setTextAlign(Paint.Align.LEFT);
            android.text.StaticLayout detail = android.text.StaticLayout.Builder
                    .obtain(said, 0, said.length(), line, (int) room)
                    .setAlignment(android.text.Layout.Alignment.ALIGN_CENTER)
                    .setMaxLines(2)
                    .setEllipsize(android.text.TextUtils.TruncateAt.END)
                    .build();
            c.save();
            c.translate(screen.centerX() - room / 2, y + scale * 0.07f - line.getTextSize());
            detail.draw(c);
            c.restore();
        }
        c.restoreToCount(saved);
    }

    // ---- the link (its reader thread) ----

    private boolean skipLinkFrame() {
        if (!DisplayLink.onScreen(this)) return false;
        boolean hadFrame;
        synchronized (lock) {
            hadFrame = frame != null;
            frame = null;
            ++linkFrames;
        }
        if (hadFrame) draw();
        return true;
    }

    @Override
    public boolean onFrame(int width, int height, ByteBuffer pixels) {
        if (skipLinkFrame()) return false;
        boolean resized = false;
        // Keep a bitmap immutable until the canvas that references it is posted.
        synchronized (drawLock) {
            if (skipLinkFrame()) return false; // GPU may have taken over while waiting
            synchronized (lock) {
                if (frame == null || frame.getWidth() != width || frame.getHeight() != height) {
                    frame = Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888);
                    resized = true;
                }
                frame.copyPixelsFromBuffer(pixels);
                ++linkFrames;
            }
        }
        if (resized) {
            int lw, lh;
            synchronized (lock) {
                lw = externalHolder != null && externalWidth > 0 ? externalWidth : getWidth();
                lh = externalHolder != null && externalHeight > 0 ? externalHeight : getHeight();
            }
            if (lw > 0 && lh > 0) layoutScreen(lw, lh);
        }
        draw();
        return true;
    }

    private void syncCursorLayer() {
        byte[] rgba;
        int imgW, imgH, x, y, w, h, pw, ph;
        boolean vis;
        synchronized (lock) {
            rgba = cursorRgba;
            imgW = cursorImgW;
            imgH = cursorImgH;
            x = cursorX;
            y = cursorY;
            w = cursorW;
            h = cursorH;
            pw = cursorPanelW;
            ph = cursorPanelH;
            vis = cursorVisible;
        }
        if (rgba != null && imgW > 0 && imgH > 0) {
            DisplayLink.cursorImage(this, imgW, imgH, rgba);
        }
        DisplayLink.cursorPos(this, x, y, w, h, pw, ph, vis);
    }

    @Override
    public void onCursorImage(int width, int height, ByteBuffer pixels) {
        byte[] rgba = java.util.Arrays.copyOf(pixels.array(), width * height * 4);
        boolean cpu;
        synchronized (lock) {
            cursorRgba = rgba;
            cursorImgW = width;
            cursorImgH = height;
            if (cursorBitmap == null || cursorBitmap.getWidth() != width || cursorBitmap.getHeight() != height) {
                cursorBitmap = Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888);
            }
            pixels.rewind();
            cursorBitmap.copyPixelsFromBuffer(pixels);
            cpu = frame != null && canPose();
        }
        DisplayLink.cursorImage(this, width, height, rgba);
        if (cpu) draw();
    }

    @Override
    public void onCursorPos(int x, int y, int w, int h, int panelW, int panelH, boolean visible) {
        boolean cpu;
        synchronized (lock) {
            cursorX = x;
            cursorY = y;
            cursorW = w;
            cursorH = h;
            cursorPanelW = panelW;
            cursorPanelH = panelH;
            cursorVisible = visible;
            cpu = frame != null && canPose();
        }
        DisplayLink.cursorPos(this, x, y, w, h, panelW, panelH, visible);
        if (cpu) draw();
    }

    private int guestBrightness = -1;  // main thread
    private BootStats guestBrightnessBoot;  // boot that supplied guestBrightness; main thread

    void applyBrightness(Activity a) {
        WindowBrightness.apply(a, guestBrightness);
    }

    @Override
    public void onBrightness(PanelLink source, int percent) {
        post(() -> {
            BootStats boot;
            synchronized (lock) {
                if (link != source) return;
                boot = stats;
            }
            guestBrightnessBoot = boot;
            guestBrightness = percent;
            if (getContext() instanceof Activity) applyBrightness((Activity) getContext());
        });
    }

    @Override
    public void onPower(PanelLink source, boolean on, int hz) {
        // A stopped reader may finish a packet after the replacement has sent its state.
        synchronized (lock) {
            if (source != link) return;
            panelOn = on;
            // Keep the maximum reported rate until clearFailure resets it.
            if (hz > requestedHz) requestedHz = hz;
        }
        if (hz > 0) applyRateNow();
        placeLayer();
        draw();
        refreshControls();
        post(() -> {
            if (source == link) keepScreenOn(panelOn);
        });
    }

    /** Whether iOS's screen is on (its side button, Auto-Lock). */
    boolean isPanelOn() {
        return panelOn;
    }

    /**
     * While iOS's screen is on, Android's stays on; when iOS turns its screen off (Auto-Lock,
     * the side button), Android's own screen timeout applies again, so the phone does not light
     * a black screen until its battery runs out.
     */
    private void keepScreenOn(boolean on) {
        if (!(getContext() instanceof Activity)) return;
        Activity a = (Activity) getContext();
        Window w = a.getWindow();
        if (on && !a.isInPictureInPictureMode()) {  // (in picture-in-picture it is off)
            w.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        } else {
            w.clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        }
    }

    /** Whether battery saver is on now. */
    private boolean saverOnNow() {
        PowerManager pm = getContext().getSystemService(PowerManager.class);
        return pm != null && pm.isPowerSaveMode();
    }

    /** The rate to ask for now: `requestedHz`, capped at the saver rate (60 Hz) under saver. */
    private int effectiveHz(boolean saver) {
        if (!saver) return requestedHz;
        int hz = Math.round(Gpu.allowedRate(getContext(), true));
        if (hz < 10) hz = 60;
        return requestedHz > 0 ? Math.min(hz, requestedHz) : hz;
    }

    /**
     * iOS draws `hz` times a second at most: this window asks for the mode of the screen that
     * refreshes so (the slowest that is fast enough, of those as large as the one it is in),
     * and the layer of the GPU's pictures for that rate. What the system gives is its to say.
     * Battery saver caps those requests at 60 Hz while it is on and lets them back to
     * the guest's own rate when it goes off (saverObserver); the guest's own beat,
     * set at boot to the capped peak, does not move.
     */
    private void applyRateNow() {
        boolean saver = saverOnNow();
        saverOn = saver;
        applyRate(effectiveHz(saver));
    }

    /** Asks for `hz`: the layer's rate at once, the window's mode on the main thread. */
    private void applyRate(int hz) {
        if (hz <= 0) return;
        DisplayLink.frameRate(this, hz);
        post(() -> {
            Display display = getDisplay();
            if (display == null || !(getContext() instanceof Activity)) return;
            Display.Mode now = display.getMode(), best = null;
            for (Display.Mode m : display.getSupportedModes()) {
                if (m.getPhysicalWidth() != now.getPhysicalWidth() || m.getPhysicalHeight() != now.getPhysicalHeight())
                    continue;
                boolean enough = m.getRefreshRate() > hz - 1, bestEnough = best != null && best.getRefreshRate() > hz - 1;
                if (best == null || (enough && !bestEnough)
                        || (enough == bestEnough && (enough ? m.getRefreshRate() < best.getRefreshRate()
                                                            : m.getRefreshRate() > best.getRefreshRate())))
                    best = m;
            }
            if (best == null) return;
            Window window = ((Activity) getContext()).getWindow();
            WindowManager.LayoutParams attrs = window.getAttributes();
            float rate = best.getRefreshRate();
            if (attrs.preferredDisplayModeId == best.getModeId() && attrs.preferredRefreshRate == rate) return;
            attrs.preferredDisplayModeId = best.getModeId();
            attrs.preferredRefreshRate = rate;
            window.setAttributes(attrs);
        });
    }

    // A disconnect can race the reader's postDelayed, or the view can detach before
    // removeCallbacks. Don't retain the panel; check the connection again on delivery.
    private static final class ReadyRedraw extends WeakReference<PanelView> implements Runnable {
        ReadyRedraw(PanelView panel) { super(panel); }

        @Override
        public void run() {
            PanelView panel = get();
            if (panel == null) return;
            synchronized (panel.lock) {
                if (panel.readyRedraw != this) return;
                panel.readyRedraw = null;
            }
            panel.draw();
            panel.keepMoving();
        }
    }

    @Override
    public void onConnection(PanelLink source, int connection) {
        boolean isConnected = connection != 0;
        ReadyRedraw previous, next;
        synchronized (lock) {
            if (link != source) return;
            previous = readyRedraw;
            next = isConnected ? new ReadyRedraw(this) : null;
            readyRedraw = next;
            long now = SystemClock.uptimeMillis();
            boolean wasUp = up(now);
            if (isConnected && stats != null) stats.connection(android.os.SystemClock.elapsedRealtime());
            connected = isConnected;
            connectedAt = now;
            if (!isConnected) cursorVisible = false;
            if (wasUp) downSince = now;
        }
        // Keep the last guest level across brief panel reconnects; a fresh IDPW updates it.
        // Clearing to -1 here forced Settings prefs / window back to a stale KEY mid-boot.
        if (previous != null) removeCallbacks(previous);
        if (isConnected) {
            int q;
            synchronized (lock) { q = quarterTurns; }
            source.setDisplayQuarterTurns(q);
            postDelayed(next, readyAtLatest);
        }
        if (!isConnected) {
            DisplayLink.cursorPos(this, 0, 0, 0, 0, 0, 0, false);
            // A deferred tap belongs to this connection. Don't complete
            // it on the next desktop if the finger is still down.
            if (mac) post(() -> {
                synchronized (lock) {
                    if (source != link || connected) return;
                }
                cancelContacts(SystemClock.uptimeMillis() * 1000000L);
            });
        }
        // Finger allocation and mouse button state both belong
        // to the UI thread. Don't let a delayed callback reopen input on another link.
        if (Looper.myLooper() == Looper.getMainLooper()) inputConnection(source, connection);
        else post(() -> inputConnection(source, connection));
        draw();
        post(this::keepMoving);
        refreshControls();
    }

    /** Whether iOS's Home Screen is up, its boot screen gone (HomeReady). Any thread. */
    void onReady(boolean isReady, long markerStamp) {
        boolean respringResync = false;
        synchronized (lock) {
            long now = SystemClock.uptimeMillis();
            boolean wasUp = up(now);
            if (isReady && stats != null) stats.home(android.os.SystemClock.elapsedRealtime());
            if (isReady && !ready) {
                readyAt = now;
                framesAtReady = framesSeen = DisplayLink.frames() + linkFrames;
                firstFrameAt = 0;
            } else if (isReady && ready && markerStamp != 0 && markerStamp != readyStamp) {
                // idroid-installd atomically rewrites home-ready on every
                // com.apple.springboard.finishedstartup (respring). SpringBoard starts in
                // portrait until it sees an orientation transition, so re-pulse the
                // tablet's current orientation only when the marker was actually replaced.
                respringResync = true;
                orientationResyncPosted = true;
            }
            if (!isReady) {
                orientationSynced = false;
                orientationSyncedBoot = null;
                readyStamp = 0;
            } else if (markerStamp != 0) {
                readyStamp = markerStamp;
            }
            ready = isReady;
            if (wasUp && !up(now)) downSince = now;
        }
        if (respringResync) {
            removeCallbacks(orientationResync);
            postDelayed(orientationResync, 600);
        }
        draw();
        post(this::keepMoving);
        refreshControls();
    }

    private void inputConnection(PanelLink source, int connection) {
        if (link != source) return;
        if (connection != 0 && !source.beginInput(connection)) return;
        mouseHasLast = false;
        mouseButtons = 0;
        // A press that began on the splash stays suppressed when the connection opens.
        if (connection == 0) mouseSplashPress = false;
        stylusPointerId = -1;
        java.util.Arrays.fill(pointerOfFinger, -1);
        backFinger = -1;
        waking = backEnding = false;
        if (!watch && !mac) {
            mice.connect(connection != 0);
            updateMouseCapture();
        }
    }

    // ---- touches ----

    private final ScrollPacing scroll = new ScrollPacing();
    private VelocityTracker velocity;

    private void endFling() {
        DisplayLink.fling(this, false);
        if (velocity != null) velocity.recycle();
        velocity = null;
    }

    // Pace single-finger scrolling past touch slop. Drag pacing expires when the
    // finger stops moving. Never delay a new touch behind a previous fling.
    private void trackScroll(MotionEvent e) {
        if (mac || watch || !DisplayLink.LOADED || Build.VERSION.SDK_INT < 31) return;
        int action = e.getActionMasked();
        if (action == MotionEvent.ACTION_DOWN) {
            endFling();
            velocity = VelocityTracker.obtain();
            scroll.down(e.getX(), e.getY(), ViewConfiguration.get(getContext()).getScaledTouchSlop());
        } else if (action == MotionEvent.ACTION_CANCEL || action == MotionEvent.ACTION_POINTER_DOWN) {
            endFling();
        }
        if (velocity == null) return;
        velocity.addMovement(e);
        if (action == MotionEvent.ACTION_MOVE) {
            if (scroll.move(e.getX(), e.getY(), e.getEventTime())
                    && !saverOn && requestedHz >= 90 && hasWindowFocus())
                DisplayLink.drag(this, requestedHz);
        } else if (action == MotionEvent.ACTION_UP) {
            ViewConfiguration config = ViewConfiguration.get(getContext());
            velocity.computeCurrentVelocity(1000);
            double speed = Math.hypot(velocity.getXVelocity(), velocity.getYVelocity());
            DisplayLink.fling(this, scroll.fling(e.getX(), e.getY(), e.getEventTime(), speed,
                    config.getScaledMinimumFlingVelocity()));
            velocity.recycle();
            velocity = null;
        }
    }

    private int fingerOf(int pointerId, boolean assign) {
        for (int f = 0; f < MAX_FINGERS; ++f)
            if (pointerOfFinger[f] == pointerId) return f;
        if (assign)
            for (int f = 0; f < MAX_FINGERS; ++f)
                if (pointerOfFinger[f] == -1) {
                    pointerOfFinger[f] = pointerId;
                    return f;
                }
        return -1;
    }

    /** When a touch sample was taken, on the monotonic clock: what iOS takes a finger's speed from. */
    static long timeOf(MotionEvent e) {
        return android.os.Build.VERSION.SDK_INT >= 34 ? e.getEventTimeNanos() : e.getEventTime() * 1000000L;
    }

    static long timeOf(MotionEvent e, int h) {
        return android.os.Build.VERSION.SDK_INT >= 34 ? e.getHistoricalEventTimeNanos(h) : e.getHistoricalEventTime(h) * 1000000L;
    }

    /**
     * Of a finger's first sample: the top or bottom edge where it came down this close to it.
     * iOS goes Home, opens Control Center and so on only for a finger that comes in over the
     * edge, as an iPhone's glass reports one: at its rim (ikernel takes 2 mm of the panel for
     * that). Android's screens report a finger's first contact further in: an S25 Ultra 50 to
     * 65 px of 3120 above the bottom, 3 mm, and iOS took the swipe Home that began there for
     * one on the content. How far in depends on the glass, not on iOS's panel, so the band is
     * in mm of this screen. 5 mm of it are within the safe areas iOS keeps clear of controls
     * (the Home indicator's, the status bar's) on any phone's screen.
     */
    private float atRim(float py) {
        if (mac) return py;
        android.util.DisplayMetrics m = getResources().getDisplayMetrics();
        float dpi = m.ydpi >= 100 && m.ydpi <= 1000 ? m.ydpi : m.densityDpi;  // some report no ydpi
        float band = RIM_MM / 25.4f * dpi;
        synchronized (lock) {
            if (nativeSizeLayout) {
                return PhoneDisplay.snapToHostRim(py, getHeight(), screen.top, screen.bottom, band);
            }
            // An iPad's panel ends in the middle of this screen, with nothing of the glass's
            // edge about it: a finger comes down there where it is, on the Dock, and only an
            // edge of the panel that is this screen's own (the panel made larger) is a rim.
            boolean bottomRim = zoomButton == null || screen.bottom >= getHeight() - band;
            boolean topRim = zoomButton == null || screen.top <= band;
            if (bottomRim && py >= screen.bottom - band) return screen.bottom;
            if (topRim && py <= screen.top + band) return screen.top;
            return py;
        }
    }

    /** Maps each sample directly into this finger's portrait panel coordinates. */
    private void send(long nanos, int finger, int phase, float px, float py) {
        float u, v;
        int q;
        synchronized (lock) {
            if (mac && externalHolder != null) {
                int vw = getWidth(), vh = getHeight();
                if (vw <= 0 || vh <= 0) return;
                float panelAspect = screen.width() > 0 && screen.height() > 0
                        ? screen.width() / screen.height() : defaultAspect;
                u = clamp01(ExternalTrackpad.normalizeX(px, vw, vh, panelAspect));
                v = clamp01(ExternalTrackpad.normalizeY(py, vw, vh, panelAspect));
                q = 0;
            } else {
                float sw = screen.width(), sh = screen.height();
                u = sw > 0f ? clamp01((px - screen.left) / sw) : 0.5f;
                v = sh > 0f ? clamp01((py - screen.top) / sh) : 0.5f;
                q = quarterTurns;
            }
        }
        switch (q & 3) {
            case 1:  fingerX[finger] = 1f - v; fingerY[finger] = u;      break;
            case 2:  fingerX[finger] = 1f - u; fingerY[finger] = 1f - v; break;
            case 3:  fingerX[finger] = v;      fingerY[finger] = 1f - u; break;
            default: fingerX[finger] = u;      fingerY[finger] = v;      break;
        }
        link.touch(nanos, finger, phase, fingerX[finger], fingerY[finger], touchMode != MacTouchMode.TOUCHSCREEN);
    }

    // ---- Android's back ----
    //
    // iOS has no back key: its back is the swipe in from the left edge (a navigation stack
    // pops, Safari goes back a page). Android's back gesture from the left edge becomes that
    // swipe as it happens (MainActivity passes on the system's progress), so the page follows
    // the finger. A back with no gesture to follow (the button) does nothing.

    /** A finger slot held by the back swipe, not by a pointer. */
    private static final int SYNTHETIC = -2;
    /** Where a committed back's finger leaves the glass, at least: past iOS's halfway. */
    private static final float BACK_COMMIT_X = 0.6f;
    private static final int BACK_END_STEPS = 4;
    private static final long BACK_END_STEP_MS = 12;
    private int backFinger = -1;       // main thread: the slot of the swipe under way
    private boolean backEnding;        // main thread: it is moving to its end
    private float backX, backY;        // where it is on the panel, 0..1

    /**
     * A back gesture begins from the left or the right edge, the finger at (touchX, touchY)
     * on this view. False if there is no iOS on the panel to take it.
     */
    boolean backStart(float touchX, float touchY) {
        if (!showsIos()) return false;
        if (backFinger >= 0) return true;  // the last one is still ending
        endFling();
        int f = fingerOf(SYNTHETIC, true);
        if (f < 0) return true;  // every finger down
        backFinger = f;
        backEnding = false;
        backX = 0f;
        backY = panelY(touchY);
        sendBackTouch(f, PanelLink.DOWN, 0f, backY);  // at the rim: iOS sees a finger come in over the edge
        backMove(touchX, touchY);
        return true;
    }

    private void sendBackTouch(int finger, int phase, float u, float v) {
        int q;
        synchronized (lock) { q = quarterTurns; }
        float px, py;
        switch (q & 3) {
            case 1:  px = 1f - v; py = u;      break;
            case 2:  px = 1f - u; py = 1f - v; break;
            case 3:  px = v;      py = 1f - u; break;
            default: px = u;      py = v;      break;
        }
        link.touch(0, finger, phase, px, py, false);
    }

    /** The finger moved: as far from the panel's left edge as it is from the edge it came in at. */
    void backMove(float touchX, float touchY) {
        if (!backHeld() || backEnding) return;
        float x;
        synchronized (lock) {
            x = (touchX - screen.left) / screen.width();
        }
        backX = Math.max(0f, Math.min(1f, x));
        backY = panelY(touchY);
        sendBackTouch(backFinger, PanelLink.MOVE, backX, backY);
    }

    /**
     * The gesture ends: committed, the finger flicks on past halfway (whatever Android
     * decided, iOS decides again from where the finger leaves and how fast); cancelled, it
     * goes back to the edge, and the page with it.
     */
    void backEnd(boolean commit) {
        if (!backHeld() || backEnding) return;
        backEnding = true;
        final int f = backFinger;
        final float from = backX, to = commit ? Math.max(backX, BACK_COMMIT_X) : 0f;
        for (int s = 1; s <= BACK_END_STEPS; ++s) {
            final int step = s;
            postDelayed(() -> {
                if (backFinger != f || !backHeld()) return;
                backX = from + (to - from) * step / BACK_END_STEPS;
                sendBackTouch(f, PanelLink.MOVE, backX, backY);
                if (step == BACK_END_STEPS) {
                    sendBackTouch(f, PanelLink.UP, backX, backY);
                    pointerOfFinger[f] = -1;
                    backFinger = -1;
                }
            }, s * BACK_END_STEP_MS);
        }
    }

    // Use a pointer outside Android's ID range so cancelTouches() also releases this swipe.
    private int switcherPointer = 32;

    void appSwitcher() {
        if (!showsIos()) return;
        for (int pointer : pointerOfFinger) if (pointer != -1) return;
        endFling();
        final int id = ++switcherPointer;
        final int f = fingerOf(id, true);
        if (f < 0) return;
        fingerX[f] = 0.5f;
        fingerY[f] = 1f;
        link.touch(System.nanoTime(), f, PanelLink.DOWN, fingerX[f], fingerY[f], false);
        for (int i = 1; i <= 28; i++) {
            float remaining = 1f - i / 28f;
            final float y = 0.62f + 0.38f * remaining * remaining;
            postDelayed(() -> {
                if (pointerOfFinger[f] != id) return;
                fingerY[f] = y;
                link.touch(System.nanoTime(), f, PanelLink.MOVE, fingerX[f], y, false);
            }, i * 16L);
        }
        postDelayed(() -> {
            if (pointerOfFinger[f] != id) return;
            link.touch(System.nanoTime(), f, PanelLink.UP, fingerX[f], fingerY[f], false);
            pointerOfFinger[f] = -1;
        }, 28 * 16L + 300);
    }

    void home() {
        if (!showsIos()) return;
        link.key(PanelLink.USAGE_HOME, true);
        link.key(PanelLink.USAGE_HOME, false);
    }

    /** iOS is on the panel, to take a back gesture. */
    boolean showsIos() {
        if (link == null || !panelOn || waking) return false;
        synchronized (lock) {
            return connected && splashStart == 0;
        }
    }

    /** The back swipe holds its slot still (a lost link frees every slot). */
    private boolean backHeld() {
        if (backFinger >= 0 && pointerOfFinger[backFinger] != SYNTHETIC) backFinger = -1;
        return backFinger >= 0;
    }

    private float panelY(float py) {
        synchronized (lock) {
            return Math.max(0f, Math.min(1f, (py - screen.top) / screen.height()));
        }
    }

    static final int EDGE_NONE = 0, EDGE_LEFT = 1, EDGE_RIGHT = 2;
    /** How far from a side edge a finger comes down for Android's back gesture, at most. */
    private static final float BACK_EDGE_DP = 64f;
    private float downX = -1;  // main thread: where the touch under way came down, -1: none
    private int takenEdge;     // main thread: see takenEdge()

    /**
     * Before Android 14 a back says nothing of its gesture. But the gesture begins as a touch
     * of this view's, which Android takes away (ACTION_CANCEL) once it sees a back in it: where
     * that touch came down says the edge.
     */
    private void noteEdge(MotionEvent e) {
        int action = e.getActionMasked();
        if (action == MotionEvent.ACTION_DOWN) {
            downX = e.getX();
            takenEdge = EDGE_NONE;
        } else if (action == MotionEvent.ACTION_UP) {
            downX = -1;
        } else if (action == MotionEvent.ACTION_CANCEL && downX >= 0) {
            float edge = Math.min(getWidth() / 4f, BACK_EDGE_DP * getResources().getDisplayMetrics().density);
            takenEdge = downX <= edge ? EDGE_LEFT : downX >= getWidth() - edge ? EDGE_RIGHT : EDGE_NONE;
            downX = -1;
        }
    }

    /**
     * The side edge at which the last touch came down, if Android took that touch away and none
     * has come down since (EDGE_NONE otherwise): the edge of the back gesture that ends now.
     * Asked once: the answer is forgotten.
     */
    int takenEdge() {
        int edge = takenEdge;
        takenEdge = EDGE_NONE;
        return edge;
    }

    void reloadMacPrefs() {
        if (mac) naturalScroll = MacDesktop.effectiveNaturalScroll(MacDesktopPrefs.load(getContext()));
    }

    static boolean isMouseEvent(MotionEvent e) {
        if (e.isFromSource(InputDevice.SOURCE_MOUSE)
                || e.isFromSource(InputDevice.SOURCE_TOUCHPAD)) return true;
        return e.getPointerCount() > 0 && e.getToolType(0) == MotionEvent.TOOL_TYPE_MOUSE;
    }

    private static int mouseButtonMask(MotionEvent e) {
        int s = e.getButtonState();
        int mask = 0;
        if ((s & MotionEvent.BUTTON_PRIMARY) != 0) mask |= 1;
        if ((s & MotionEvent.BUTTON_SECONDARY) != 0) mask |= 2;
        if ((s & MotionEvent.BUTTON_TERTIARY) != 0) mask |= 4;
        if ((s & MotionEvent.BUTTON_BACK) != 0) mask |= 8;
        if ((s & MotionEvent.BUTTON_FORWARD) != 0) mask |= 16;
        return mask;
    }

    /** Routes physical mouse and PC trackpad MotionEvents in macOS mode to host pointer/scroll packets. */
    boolean handleMouseEvent(MotionEvent e, int viewW, int viewH, boolean fromExternal) {
        if (!mac || link == null || !isMouseEvent(e)) return false;
        int action = e.getActionMasked();
        if (touchMode == MacTouchMode.MOUSE) {
            if (action != MotionEvent.ACTION_HOVER_EXIT) {
                menuBar.cancel();
                if (touchMouse.active()) cancelContacts(timeOf(e));
            }
        } else menuBar.restore();
        synchronized (lock) {
            if (splashStart != 0) {
                if (up(SystemClock.uptimeMillis()) && splashFade == 0 && action == MotionEvent.ACTION_DOWN) {
                    splashFade = SystemClock.uptimeMillis();
                    post(this::keepMoving);
                }
                // A press that ends while the splash still shows is over: the desktop's next
                // press is its own, even with no hover between them.
                if (action == MotionEvent.ACTION_DOWN) mouseSplashPress = true;
                else if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) mouseSplashPress = false;
                return true;
            }
        }
        if (mouseSplashPress) {
            // The press began on the splash: held through the fade, its moves and release are
            // not the desktop's (a click or drag there nobody aimed). Hover means it has ended.
            if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) {
                mouseSplashPress = false;
                return true;
            }
            if (action == MotionEvent.ACTION_HOVER_ENTER || action == MotionEvent.ACTION_HOVER_MOVE
                    || action == MotionEvent.ACTION_HOVER_EXIT) {
                mouseSplashPress = false;
            } else if (action != MotionEvent.ACTION_SCROLL) {
                return true;
            }
        }
        if (action == MotionEvent.ACTION_SCROLL) {
            float vy = e.getAxisValue(MotionEvent.AXIS_VSCROLL);
            float hx = e.getAxisValue(MotionEvent.AXIS_HSCROLL);
            if (vy != 0f || hx != 0f) {
                // A wheel may arrive before the first hover, or after a
                // trackpad moved the guest cursor. The wheel packet itself
                // has no position. Do not turn a relative pad into a mouse
                // or release a held button on a buttonless scroll event.
                if (e.isFromSource(InputDevice.SOURCE_MOUSE)
                        && e.getToolType(0) == MotionEvent.TOOL_TYPE_MOUSE) {
                    // A relative device or a different panel can move the
                    // guest cursor without changing our last mouse position.
                    mouseHasLast = false;
                    updateMousePointer(e, viewW, viewH, fromExternal, mouseButtons);
                }
                // Android reports positive up/right. On the Mac pointer service
                // positive wheel events advance the document down/right.
                float sign = naturalScroll ? 1f : -1f;
                link.wheel(vy * 3.0f * sign, -hx * 3.0f * sign);
            }
            return true;
        }
        if (action == MotionEvent.ACTION_HOVER_EXIT) {
            mouseHasLast = false;
            return true;
        }
        if (action == MotionEvent.ACTION_CANCEL) {
            mouseHasLast = false;
            if (mouseButtons != 0) {
                mouseButtons = 0;
                link.pointer(timeOf(e), 0, 0, 0f, 0f);
            }
            return true;
        }
        updateMousePointer(e, viewW, viewH, fromExternal, mouseButtonMask(e));
        return true;
    }

    private void updateMousePointer(MotionEvent e, int viewW, int viewH, boolean fromExternal, int buttons) {
        float x = e.getX(), y = e.getY();
        if (!Float.isFinite(x) || !Float.isFinite(y)) return;
        float nx, ny;
        synchronized (lock) {
            if (!ExternalTrackpad.normalizeMouse(x, y, viewW, viewH,
                    externalHolder != null, fromExternal,
                    screen.left, screen.top, screen.width(), screen.height(), mousePosition)) return;
            nx = mousePosition[0];
            ny = mousePosition[1];
        }
        if (!mouseHasLast || nx != mouseLastX || ny != mouseLastY || buttons != mouseButtons) {
            mouseLastX = nx;
            mouseLastY = ny;
            mouseHasLast = true;
            mouseButtons = buttons;
            link.pointer(timeOf(e), buttons, PanelLink.POINTER_ABSOLUTE, nx, ny);
        }
    }

    @Override
    public boolean onGenericMotionEvent(MotionEvent e) {
        if (!watch && !mac && Mouse.motion(e)) return mouseEvent(e, false);
        int action = e.getActionMasked();
        if (action == MotionEvent.ACTION_SCROLL
                || action == MotionEvent.ACTION_HOVER_ENTER
                || action == MotionEvent.ACTION_HOVER_MOVE
                || action == MotionEvent.ACTION_HOVER_EXIT
                || action == MotionEvent.ACTION_BUTTON_PRESS
                || action == MotionEvent.ACTION_BUTTON_RELEASE) {
            if (handleMouseEvent(e, getWidth(), getHeight(), false)) return true;
        }
        return super.onGenericMotionEvent(e);
    }

    private static boolean isStylus(MotionEvent e, int pointerIndex) {
        int tt = e.getToolType(pointerIndex);
        return tt == MotionEvent.TOOL_TYPE_STYLUS || tt == MotionEvent.TOOL_TYPE_ERASER;
    }

    private static float clamp01(float v) {
        return v < 0f ? 0f : (v > 1f ? 1f : v);
    }

    private void sendStylusSample(long nanos, int phase, boolean inRange, boolean touching,
                                  MotionEvent e, int i, int historyIndex) {
        float px = historyIndex < 0 ? e.getX(i) : e.getHistoricalX(i, historyIndex);
        float py = historyIndex < 0 ? e.getY(i) : e.getHistoricalY(i, historyIndex);
        float pressure = historyIndex < 0 ? e.getPressure(i) : e.getHistoricalPressure(i, historyIndex);
        float tiltRad = historyIndex < 0
                ? e.getAxisValue(MotionEvent.AXIS_TILT, i)
                : e.getHistoricalAxisValue(MotionEvent.AXIS_TILT, i, historyIndex);
        float orientRad = historyIndex < 0
                ? e.getAxisValue(MotionEvent.AXIS_ORIENTATION, i)
                : e.getHistoricalAxisValue(MotionEvent.AXIS_ORIENTATION, i, historyIndex);
        float u, v;
        int q;
        synchronized (lock) {
            float sw = screen.width(), sh = screen.height();
            u = sw > 0f ? clamp01((px - screen.left) / sw) : 0.5f;
            v = sh > 0f ? clamp01((py - screen.top) / sh) : 0.5f;
            q = quarterTurns & 3;
        }
        float x, y;
        switch (q) {
            case 1:  x = 1f - v; y = u;      break;
            case 2:  x = 1f - u; y = 1f - v; break;
            case 3:  x = v;      y = 1f - u; break;
            default: x = u;      y = v;      break;
        }
        float clampedPressure = clamp01(pressure);
        float halfPi = (float) (Math.PI * 0.5);
        float twoPi = (float) (Math.PI * 2.0);
        float tiltFromVerticalRad = Math.max(0f, Math.min(halfPi, tiltRad));
        float azimuthRad = ((orientRad + (1 + q) * halfPi) % twoPi + twoPi) % twoPi;
        int flags = 0;
        if (inRange) flags |= PanelLink.STYLUS_FLAG_IN_RANGE;
        if (touching) {
            flags |= PanelLink.STYLUS_FLAG_TOUCH;
            stylusX = x;
            stylusY = y;
        }
        if (e.getToolType(i) == MotionEvent.TOOL_TYPE_ERASER) flags |= PanelLink.STYLUS_FLAG_ERASER;
        int buttons = e.getButtonState();
        if ((buttons & (MotionEvent.BUTTON_STYLUS_PRIMARY | MotionEvent.BUTTON_STYLUS_SECONDARY)) != 0) {
            flags |= PanelLink.STYLUS_FLAG_BARREL;
        }
        link.stylus(nanos, phase, flags, x, y, clampedPressure, tiltFromVerticalRad, azimuthRad);
    }

    @Override
    public boolean onHoverEvent(MotionEvent e) {
        if (link == null || mac || !showsIos()) return super.onHoverEvent(e);
        if (e.getPointerCount() <= 0 || !isStylus(e, 0)) return super.onHoverEvent(e);
        android.graphics.Matrix back = null;
        if (hasPoseSource && canPose()) {
            synchronized (lock) {
                if (away) return true;
                if (posed) back = new android.graphics.Matrix(poseBack);
            }
        }
        MotionEvent on = back == null ? e : MotionEvent.obtain(e);
        if (back != null) on.transform(back);
        try {
            switch (on.getActionMasked()) {
                case MotionEvent.ACTION_HOVER_ENTER:
                    sendStylusSample(timeOf(on), PanelLink.STYLUS_HOVER_ENTER, true, false, on, 0, -1);
                    return true;
                case MotionEvent.ACTION_HOVER_MOVE:
                    for (int h = 0; h < on.getHistorySize(); ++h) {
                        sendStylusSample(timeOf(on, h), PanelLink.STYLUS_HOVER_MOVE, true, false, on, 0, h);
                    }
                    sendStylusSample(timeOf(on), PanelLink.STYLUS_HOVER_MOVE, true, false, on, 0, -1);
                    return true;
                case MotionEvent.ACTION_HOVER_EXIT:
                    sendStylusSample(timeOf(on), PanelLink.STYLUS_HOVER_EXIT, false, false, on, 0, -1);
                    return true;
                default:
                    return super.onHoverEvent(e);
            }
        } finally {
            if (on != e) on.recycle();
        }
    }

    @Override
    public boolean onTouchEvent(MotionEvent e) {
        if (!watch && !mac && Mouse.motion(e)) return mouseEvent(e, false);
        // Each sample of a touch as the screen reports it, not gathered into Android's frames:
        // a frame's batch is handed over as the frame begins, so every move waited for the next
        // frame before iOS could have it, up to a whole refresh, and iOS's own beat found the
        // newest sample that much older.
        if (e.getActionMasked() == MotionEvent.ACTION_DOWN) requestUnbufferedDispatch(e);
        if (mac && handleMouseEvent(e, getWidth(), getHeight(), false)) return true;
        if (mac && e.getActionMasked() == MotionEvent.ACTION_DOWN) mouseHasLast = false;
        noteEdge(e);  // before the pose: the edge is this screen's, not the turned panel's
        android.graphics.Matrix back = null;
        if (hasPoseSource && canPose()) {  // the GPU's layer lies flat, whatever the pose was when it came
            synchronized (lock) {
                if (away) return true;
                if (posed) back = new android.graphics.Matrix(poseBack);
            }
        }
        if (back == null) return touch(e);
        MotionEvent on = MotionEvent.obtain(e);  // where the finger is on the panel as it is turned
        on.transform(back);
        try {
            return touch(on);
        } finally {
            on.recycle();
        }
    }

    // ---- mice ----

    private final MouseState mice = new MouseState(this);

    void mouseDevicesChanged() {
        mice.devicesChanged(Mouse.devices());
        updateMouseCapture();
    }

    void mouseFocus(boolean active) {
        mice.focus(active);
        updateMouseCapture();
    }

    private int mouseSlot(int id) {
        int slot = mice.slot(id);
        if (slot >= 0) return slot;
        // The first event may reach the window before the device listener.
        mouseDevicesChanged();
        return mice.slot(id);
    }

    boolean mouseKey(android.view.KeyEvent e) {
        int bit = MouseState.button(e.getSource(), e.getKeyCode(), e.getScanCode());
        if (bit == 0) return false;
        int slot = mouseSlot(e.getDeviceId());
        if (slot < 0) return MouseState.mouseSource(e.getSource());
        if (e.getRepeatCount() == 0 && (e.getAction() == android.view.KeyEvent.ACTION_UP
                || e.getAction() == android.view.KeyEvent.ACTION_DOWN))
            mice.key(e.getEventTime() * 1_000_000L, slot, bit, e.getAction() == android.view.KeyEvent.ACTION_DOWN);
        return true;
    }

    @Override public boolean onCapturedPointerEvent(MotionEvent e) {
        if (watch || mac) return false;
        if (e.isFromSource(android.view.InputDevice.SOURCE_TOUCHPAD) && link.gamepad.touch(e)) return true;
        return Mouse.motion(e) && mouseEvent(e, true);
    }

    private boolean mouseEvent(MotionEvent e, boolean captured) {
        if (!mice.active()) return true;
        int slot = mouseSlot(e.getDeviceId());
        if (slot >= 0) Mouse.samples(mice, slot, e, captured, link.panelOrientation);
        return true;
    }

    @Override public void mouseDevice(int slot, MouseState.Device device) {
        link.mouseDevice(slot, device);
        // A keyboard's first real pointer sample can activate its mouse interface.
        if (device != null && !hasPointerCapture() && mice.shouldCapture()) updateMouseCapture();
    }

    @Override public void mouseReport(long nanos, int slot, int buttons, float dx, float dy, float sx, float sy) {
        link.mouseReport(nanos, slot, buttons, dx, dy, sx, sy);
    }

    private void updateMouseCapture() {
        if (!mice.shouldCapture()) {
            if (hasPointerCapture()) releasePointerCapture();
        } else if (!hasPointerCapture() && hasWindowFocus()) {
            setFocusableInTouchMode(true);
            if (requestFocus()) requestPointerCapture();
        }
    }

    @Override public void onPointerCaptureChange(boolean captured) {
        super.onPointerCaptureChange(captured);
        if (captured) updateMouseCapture();
        else mice.reset();
    }

    private boolean touch(MotionEvent e) {
        if (link == null) return false;
        int action = e.getActionMasked();
        synchronized (lock) {
            if (splashStart != 0) {  // the animation covers the panel: iOS gets no touch it cannot show
                if (up(SystemClock.uptimeMillis()) && splashFade == 0 && action == MotionEvent.ACTION_DOWN) {
                    splashFade = SystemClock.uptimeMillis();  // iOS is up: one cuts the story short
                    post(this::keepMoving);
                }
                return true;
            }
        }
        // A dark panel (a phone left with its lock screen): the touch that finds it so is the
        // side button, held for as long as the finger is down, and iOS sees no touch of it.
        if (action == MotionEvent.ACTION_DOWN && !panelOn) {
            waking = true;
            refreshControls();
            link.key(PanelLink.USAGE_POWER, true);
        }
        if (waking) {
            if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) {
                waking = false;
                refreshControls();
                link.key(PanelLink.USAGE_POWER, false);
            }
            return true;
        }
        if (zoomButton != null && zoomTouch(e)) return true;
        trackScroll(e);
        if (menuBar != null && touchMode != MacTouchMode.TRACKPAD) {
            if (action == MotionEvent.ACTION_DOWN) {
                synchronized (lock) {
                    if (mouseButtons == 0 && menuBar.begin(e, screen, link)) return true;
                }
            } else if (menuBar.follow(e)) return true;
        }
        sendDirect(e);
        return true;
    }

    private void sendDirect(MotionEvent e) {
        if (touchMode != MacTouchMode.MOUSE) {
            sendContacts(e);
        } else if (mouseButtons == 0) {
            if (e.getActionMasked() == MotionEvent.ACTION_DOWN) {
                synchronized (lock) {
                    touchMouse.start(e, screen, link);
                }
            } else touchMouse.follow(e);
        }
    }

    private void sendContacts(MotionEvent e) {
        int action = e.getActionMasked();
        switch (action) {
            case MotionEvent.ACTION_DOWN:
            case MotionEvent.ACTION_POINTER_DOWN: {
                int i = e.getActionIndex();
                if (!mac && isStylus(e, i)) {
                    int pid = e.getPointerId(i);
                    if (stylusPointerId >= 0 && stylusPointerId != pid) {
                        link.stylus(timeOf(e), PanelLink.STYLUS_CANCEL, 0, stylusX, stylusY, 0f, 0f, 0f);
                    }
                    stylusPointerId = pid;
                    sendStylusSample(timeOf(e), PanelLink.STYLUS_DOWN, true, true, e, i, -1);
                } else {
                    int f = fingerOf(e.getPointerId(i), true);
                    if (f >= 0) send(timeOf(e), f, PanelLink.DOWN, e.getX(i), atRim(e.getY(i)));
                }
                break;
            }
            case MotionEvent.ACTION_MOVE:
                // Every sample the system batched, so fast swipes keep their shape, each with
                // its own time and in the order of those: they all arrive in one moment.
                for (int h = 0; h <= e.getHistorySize(); ++h) {
                    boolean last = h == e.getHistorySize();
                    long at = last ? timeOf(e) : timeOf(e, h);
                    for (int i = 0; i < e.getPointerCount(); ++i) {
                        if (!mac && isStylus(e, i)) {
                            if (stylusPointerId >= 0 && e.getPointerId(i) == stylusPointerId) {
                                sendStylusSample(at, PanelLink.STYLUS_MOVE, true, true, e, i, last ? -1 : h);
                            }
                            continue;
                        }
                        int f = fingerOf(e.getPointerId(i), false);
                        if (f < 0) continue;
                        if (last) send(at, f, PanelLink.MOVE, e.getX(i), e.getY(i));
                        else send(at, f, PanelLink.MOVE, e.getHistoricalX(i, h), e.getHistoricalY(i, h));
                    }
                }
                break;
            case MotionEvent.ACTION_UP:
            case MotionEvent.ACTION_POINTER_UP: {
                int i = e.getActionIndex();
                // Palm rejection can cancel just this pointer while the others keep drawing.
                boolean canceled = (e.getFlags() & MotionEvent.FLAG_CANCELED) != 0;
                if (!mac && isStylus(e, i)) {
                    if (stylusPointerId >= 0 && e.getPointerId(i) == stylusPointerId) {
                        int phase = canceled ? PanelLink.STYLUS_CANCEL : PanelLink.STYLUS_UP;
                        sendStylusSample(timeOf(e), phase, false, false, e, i, -1);
                        stylusPointerId = -1;
                    }
                } else {
                    int f = fingerOf(e.getPointerId(i), false);
                    if (f >= 0) {
                        int phase = canceled ? PanelLink.CANCEL : PanelLink.UP;
                        send(timeOf(e), f, phase, e.getX(i), e.getY(i));
                        pointerOfFinger[f] = -1;
                    }
                }
                break;
            }
            case MotionEvent.ACTION_CANCEL:
                for (int i = 0; i < e.getPointerCount(); ++i) {
                    if (!mac && isStylus(e, i)) {
                        if (stylusPointerId >= 0 && e.getPointerId(i) == stylusPointerId) {
                            sendStylusSample(timeOf(e), PanelLink.STYLUS_CANCEL, false, false, e, i, -1);
                            stylusPointerId = -1;
                        }
                        continue;
                    }
                    int f = fingerOf(e.getPointerId(i), false);
                    if (f >= 0) {
                        send(timeOf(e), f, PanelLink.CANCEL, e.getX(i), e.getY(i));
                        pointerOfFinger[f] = -1;
                    }
                }
                break;
            default:
                break;
        }
    }
}
