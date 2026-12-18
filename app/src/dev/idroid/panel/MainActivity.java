// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Activity;
import android.content.res.Configuration;
import android.hardware.display.DisplayManager;
import android.os.Build;
import android.os.Bundle;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.View;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.window.BackEvent;
import android.window.OnBackAnimationCallback;
import android.window.OnBackInvokedDispatcher;

/**
 * The iPhone (or the Apple Watch: Device) that runs on this device: boots it (Kernel) and shows its screen, on the whole
 * of this one's, with its sound. The Android volume keys are the phone's volume keys; there
 * is no side button (iOS is set not to lock: tools/fwprep/data.go).
 */
public final class MainActivity extends Activity {
    static final String ACTION_MAC_RESTARTED = "dev.idroid.panel.MAC_RESTARTED";
    /** Wait before re-hiding unexpectedly visible bars so transient swipe peeks are not fought. */
    private static final long IMMERSIVE_REHIDE_DELAY_MS = 2000;

    private final android.os.Handler volumeHandler = new android.os.Handler(android.os.Looper.getMainLooper());
    private final Gamepad gamepad = new Gamepad(volumeHandler);
    private PanelLink link;
    private MicLink mic;
    private final BluetoothPower bluetooth = new BluetoothPower(this);
    private MotionLink motionLink;
    private AudioLink sound;
    private CameraLink camera;
    private HapticLink haptics;         // iOS's haptics, for this device's motor
    private VolumeLink volume;          // iOS's volume, for the phone's media volume
    private android.net.wifi.WifiManager.MulticastLock multicastLock;
    private android.media.AudioManager audio;
    private int maxVolume;
    private float guestVolume = -1;  // iOS's, the last said
    // What the phone last told iOS. Kept on disk: an app that starts again has no link that
    // went, and the phone's volume may have moved while it was not applying iOS's.
    private volatile float sentVolume = -1;
    private volatile long guestAt;   // when iOS's last came
    private volatile int volumeAtHide = -1;  // the phone's media step when iDroid went behind
    private volatile boolean linkDecided;  // this link's answer to whose volume is newer is in
    private volatile boolean muteReplay;  // the answer's: the level from before it is not applied
    private PanelView panel;
    private int appliedThemeMode = ThemePrefs.SYSTEM;
    private GuestQuickActions quickActions;
    private PerformanceOverlay performance;
    private HomeReady homeReady;
    private OrientationLockSync orientationLock;
    private int appliedOrientation = android.content.pm.ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED;
    private DisplayManager displayManager;
    private android.os.PowerManager powerManager;
    private Object thermalListener;
    private boolean powerSave;
    private int thermalStatus;
    private boolean hasSyncedRefresh;
    private int lastRefreshDisplayId;
    private float lastRefreshModeHz;
    private float lastRefreshLiveHz;
    private boolean lastRefreshCapped;
    private int lastDisplayRotationState = -1;
    private final DisplayManager.DisplayListener displayListener = new DisplayManager.DisplayListener() {
        @Override public void onDisplayAdded(int displayId) { }
        @Override public void onDisplayRemoved(int displayId) { }
        @Override public void onDisplayChanged(int displayId) {
            if (panel == null) return;
            android.view.Display d = currentDisplay();
            if (d != null && d.getDisplayId() != displayId) return;
            syncDisplayRefreshRate(d);
            if (!mac && !watch) {
                int state = displayRotationState(d);
                if (state == -1 || state != lastDisplayRotationState) {
                    lastDisplayRotationState = state;
                    panel.syncRotation();
                }
            }
        }
    };

    private static int displayRotationState(android.view.Display d) {
        if (d == null) return -1;
        int rot = d.getRotation() & 3;
        android.view.Display.Mode mode = d.getMode();
        int natLand = (mode != null && mode.getPhysicalWidth() > 0 && mode.getPhysicalHeight() > 0)
                ? (mode.getPhysicalWidth() > mode.getPhysicalHeight() ? 1 : 0)
                : 2;
        return (rot << 2) | natLand;
    }

    @android.annotation.TargetApi(36)
    private void registerDisplayListenerApi36() {
        // API 36 moved refresh-rate updates out of EVENT_TYPE_DISPLAY_CHANGED into their own flag.
        displayManager.registerDisplayListener(
                getMainExecutor(),
                DisplayManager.EVENT_TYPE_DISPLAY_CHANGED | DisplayManager.EVENT_TYPE_DISPLAY_REFRESH_RATE,
                displayListener);
    }

    @android.annotation.TargetApi(29)
    private void registerThermalListener() {
        if (powerManager == null) return;
        android.os.PowerManager.OnThermalStatusChangedListener l =
                new android.os.PowerManager.OnThermalStatusChangedListener() {
                    @Override
                    public void onThermalStatusChanged(int status) {
                        if (thermalListener != this) return;
                        thermalStatus = status;
                        syncDisplayRefreshRate();
                    }
                };
        powerManager.addThermalStatusListener(getMainExecutor(), l);
        thermalListener = l;
    }

    @android.annotation.TargetApi(29)
    private void unregisterThermalListener() {
        if (powerManager != null && thermalListener != null) {
            powerManager.removeThermalStatusListener(
                    (android.os.PowerManager.OnThermalStatusChangedListener) thermalListener);
        }
        thermalListener = null;
    }

    @android.annotation.TargetApi(29)
    private int currentThermalStatus() {
        return powerManager != null ? powerManager.getCurrentThermalStatus() : 0;
    }

    @android.annotation.TargetApi(29)
    private boolean isThermallyThrottled() {
        return thermalStatus >= android.os.PowerManager.THERMAL_STATUS_MODERATE;
    }

    private void refreshPowerState() {
        powerSave = powerManager != null && powerManager.isPowerSaveMode();
        thermalStatus = Build.VERSION.SDK_INT >= 29 ? currentThermalStatus() : 0;
    }

    private boolean isDisplayRateCapped() {
        return powerSave || (Build.VERSION.SDK_INT >= 29 && isThermallyThrottled());
    }

    @SuppressWarnings("deprecation")
    private android.view.Display currentDisplay() {
        if (macExternal != null) {
            android.view.Display ext = macExternal.activeDisplay();
            if (ext != null) return ext;
        }
        android.view.Display d = panel != null ? panel.getDisplay() : null;
        if (d != null) return d;
        if (Build.VERSION.SDK_INT >= 30) d = getDisplay();
        if (d != null) return d;
        WindowManager wm = getWindowManager();
        return wm != null ? wm.getDefaultDisplay() : null;
    }

    private void syncDisplayRefreshRate() {
        syncDisplayRefreshRate(currentDisplay());
    }

    private void syncDisplayRefreshRate(android.view.Display d) {
        if (d == null) return;
        // Pass both active mode and live render rate so native code can accept skin-temperature or
        // vendor thermal caps while ignoring idle LTPO dips when frames are not flowing.
        android.view.Display.Mode mode = d.getMode();
        float modeHz = mode != null ? mode.getRefreshRate() : 0f;
        float liveHz = d.getRefreshRate();
        if (!(modeHz > 0f || liveHz > 0f)) return;
        int displayId = d.getDisplayId();
        boolean capped = isDisplayRateCapped();
        boolean unchanged = hasSyncedRefresh
                && displayId == lastRefreshDisplayId
                && Float.floatToIntBits(modeHz) == Float.floatToIntBits(lastRefreshModeHz)
                && Float.floatToIntBits(liveHz) == Float.floatToIntBits(lastRefreshLiveHz)
                && capped == lastRefreshCapped;
        // Re-check native frame flow when uncapped and liveHz is a valid rate below modeHz,
        // since silent vendor caps can start while idle and only latch once frames flow.
        if (unchanged && (capped || !(modeHz > 0f && liveHz >= 30f && liveHz < modeHz))) return;
        hasSyncedRefresh = true;
        lastRefreshDisplayId = displayId;
        lastRefreshModeHz = modeHz;
        lastRefreshLiveHz = liveHz;
        lastRefreshCapped = capped;
        DisplayLink.displayRefreshRate(displayId, modeHz, liveHz, capped);
    }

    private Kernel.EndListener end;  // Kernel.onEnd while this activity is the one
    private BootHelp bootHelp;
    private boolean watch;
    private boolean mac;
    private android.widget.FrameLayout macRoot;
    private int lastDensityDpi;
    private MacControls macControls;
    private MacExternalDisplay macExternal;
    private final ReturnKey returnKey = new ReturnKey();
    private Thread bootWatch;  // the boot's end, if this app process started it (watchBoot)
    private int bootWatched = -1;  // the boot that watcher belongs to: a new boot gets its own
    private final java.lang.ref.WeakReference<MainActivity> self = new java.lang.ref.WeakReference<>(this);
    private static java.lang.ref.WeakReference<MainActivity> visible;

    /** Closes this task when Settings shuts down all instances. */
    static void closeTask() {
        MainActivity a = visible == null ? null : visible.get();
        if (a == null) return;
        a.runOnUiThread(() -> {
            if (!a.isFinishing() && !a.isDestroyed()) a.finishAndRemoveTask();
        });
    }

    /** The watch's case around its panel, with the Digital Crown and the side button (WatchCase). */
    private WatchCase watchCase;

    private android.view.View withWatchCase(PanelView panel) {
        android.widget.FrameLayout all = new android.widget.FrameLayout(this);
        all.addView(panel);
        all.addView(watchCase = new WatchCase(this, panel, () -> link));
        return all;
    }

    /** macOS desktop overlay around the panel: floating IME keyboard + Mac modifier bar. */
    private android.view.View withMacControls(PanelView panel) {
        android.widget.FrameLayout all = new android.widget.FrameLayout(this);
        macRoot = all;
        all.addView(panel);
        macExternal = new MacExternalDisplay(this, panel,
                (available, active, label) -> {
                    if (macControls != null) macControls.setExternalDisplay(available, active, label);
                    syncDisplayRefreshRate();
                },
                event -> macControls != null && macControls.handleKeyEvent(event),
                this::scheduleKeyRelease);
        macControls = newMacControls();
        all.addView(macControls);
        return all;
    }

    private MacControls newMacControls() {
        MacControls controls = new MacControls(this, () -> link, () -> GuestClipboard.macMenu(this));
        if (macExternal != null) controls.setOnExternalToggle(macExternal::toggle);
        controls.setOnBarChange(() -> syncPerformanceOverlay(isInPictureInPictureMode()));
        return controls;
    }

    private void syncMacDisplay() {
        if (!mac) return;
        int displayId = MacExternalDisplay.activityDisplayId(this);
        MacExternalDisplay.setLaunchDisplayId(displayId);
        setRequestedOrientation(displayId == android.view.Display.DEFAULT_DISPLAY
                ? android.content.pm.ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE
                : android.content.pm.ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED);
        if (macExternal != null) macExternal.onActivityDisplayChanged();
    }

    private void rebuildMacControls() {
        boolean wasKeyboard = macControls.isKeyboardOpen();
        boolean wasBar = macControls.isBarOpen();
        macControls.setOnBarChange(null);
        if (wasBar) macControls.closeBar();
        macControls.releaseAllKeys();
        macRoot.removeView(macControls);
        macControls = newMacControls();
        macRoot.addView(macControls);
        if (wasKeyboard) macControls.setKeyboardOpen(true);
        else if (wasBar) macControls.setBarOpen(true);
        if (macExternal != null) macExternal.refreshState();
    }

    private final Runnable releaseKeysIfUnfocused = () -> {
        if (macControls == null) return;
        if (!hasWindowFocus() && (macExternal == null || !macExternal.hasWindowFocus())) {
            macControls.releaseAllKeys();
        }
    };

    private void scheduleKeyRelease() {
        View decor = getWindow().peekDecorView();
        if (decor != null) {
            decor.removeCallbacks(releaseKeysIfUnfocused);
            decor.post(releaseKeysIfUnfocused);
        } else {
            releaseKeysIfUnfocused.run();
        }
    }

    private final Runnable reapplyImmersive = () -> {
        if (!hasWindowFocus() || isFinishing() || isInMultiWindowMode()) return;
        if (Build.VERSION.SDK_INT >= 30 && !shouldRehideSystemBarsApi30()) return;
        applyImmersiveMode();
    };

    @Override
    protected void attachBaseContext(android.content.Context base) {
        appliedThemeMode = ThemePrefs.mode(base);
        // Theme first sets uiMode, then the language wrapper copies that configuration and
        // applies the selected locale, so both choices survive on the same Context.
        super.attachBaseContext(AppLanguage.wrap(ThemePrefs.wrap(base)));
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        visible = self;
        if (!Device.current(this).wifiBridge()) WifiLink.stop();
        if (Setup.needed(this)) {  // a device not set up yet: the guide first
            WifiLink.stop();
            startActivity(new android.content.Intent(this, SetupActivity.class));
            finish();
            return;
        }
        displayManager = getSystemService(DisplayManager.class);
        powerManager = getSystemService(android.os.PowerManager.class);
        BatteryLink.start(this);  // the phone's battery, for the iOS running here
        TorchLink.start(this);    // the phone's camera LED, for the iOS running here
        // Power Off in iOS: the system is off, and so is this window (the next start boots it).
        // Restart: it boots again, and the activity is made again for the new system's links.
        end = restart -> {
            if (!restart) {
                runOnUiThread(this::finishAndRemoveTask);
                return;
            }
            if (mac) MacExternalDisplay.setLaunchDisplayId(MacExternalDisplay.activityDisplayId(this));
            android.content.Context app = getApplicationContext();
            Kernel.boot(app);
            runOnUiThread(() -> {
                if (!isFinishing() && !isDestroyed()) recreate();
            });
        };
        Kernel.onEnd = end;
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        // The whole screen, under the system bars and around a camera cutout, as the
        // phone's own panel goes around its.
        if (Build.VERSION.SDK_INT >= 28) configureDisplayCutout();
        if (Build.VERSION.SDK_INT >= 30) getWindow().setDecorFitsSystemWindows(false);

        audio = getSystemService(android.media.AudioManager.class);
        maxVolume = Math.max(1, audio.getStreamMaxVolume(android.media.AudioManager.STREAM_MUSIC));
        sentVolume = getSharedPreferences("volume", MODE_PRIVATE).getFloat("sent", -1);
        Device device = Device.current(this);
        watch = device == Device.WATCH;
        mac = device == Device.MAC;
        lastDensityDpi = getResources().getConfiguration().densityDpi;
        if (mac) {
            syncMacDisplay();
        } else if (watch) {
            setRequestedOrientation(android.content.pm.ActivityInfo.SCREEN_ORIENTATION_PORTRAIT);
        } else {
            orientationLock = new OrientationLockSync(this, device, this::syncRequestedOrientation,
                    () -> panel != null && panel.orientationSettled(),
                    () -> { if (panel != null) panel.resyncOrientation(); });
        }
        panel = new PanelView(this);
        if (orientationLock != null) {
            panel.onOrientationResynced(orientationLock::onOrientationSettled);
            applyRequestedOrientation(orientationLock.initialRequestedOrientation());
        }
        link = new PanelLink(panel, this, gamepad);
        panel.setLink(link);
        if (device.ios()) LocationLink.ask(this);  // where it is, for iOS's Location Services (asked once)
        else if (device == Device.MAC) LocationLink.askWifi(this);  // real SSID in macOS Wi-Fi
        if (device.ios()) {
            homeReady = new HomeReady(this, panel, new GuestShare(this, device.home(this)), () -> {
                if (orientationLock != null) orientationLock.onHomeReady();
                runOnUiThread(bluetooth::reconcile);
            });
        }
        android.widget.FrameLayout root = new android.widget.FrameLayout(this);
        android.view.View content;
        if (watch) content = withWatchCase(panel);
        else if (mac) {
            content = withMacControls(panel);
            macControls.reloadPrefs();
            macControls.updateHardwareKeyboard(getResources().getConfiguration());
        } else {
            // Physical keys must reach dispatchKeyEvent before an Android IME.
            getWindow().addFlags(WindowManager.LayoutParams.FLAG_ALT_FOCUSABLE_IM);
            if (device == Device.PAD) content = panel.withZoomButton();
            else content = Build.VERSION.SDK_INT >= 30 ? aboveNavigationBar(panel) : panel;
        }
        root.addView(content, new android.widget.FrameLayout.LayoutParams(
                android.widget.FrameLayout.LayoutParams.MATCH_PARENT,
                android.widget.FrameLayout.LayoutParams.MATCH_PARENT));
        performance = new PerformanceOverlay(this, panel);
        android.widget.FrameLayout.LayoutParams overlayParams = new android.widget.FrameLayout.LayoutParams(
                android.widget.FrameLayout.LayoutParams.WRAP_CONTENT,
                android.widget.FrameLayout.LayoutParams.WRAP_CONTENT);
        overlayParams.gravity = android.view.Gravity.TOP | android.view.Gravity.CENTER_HORIZONTAL;
        root.addView(performance, overlayParams);
        setContentView(root);
        if (device == Device.PHONE && hasPip(this)) panel.onLayout(this::updatePip);
        if (Build.VERSION.SDK_INT >= 30) installImmersiveInsetsListener();
        applyImmersiveMode();
        if (Build.VERSION.SDK_INT >= 34) followBackGestures();
        else if (Build.VERSION.SDK_INT >= 33) takeBack();
        if (!watch) Installer.recover(this);
        if (savedInstanceState == null) Installer.handle(this, getIntent());  // IPA files (InstallActivity)
        if (device == Device.PHONE) {
            quickActions = new GuestQuickActions(this, panel);
            bootHelp = new BootHelp(this);
        }
        if (savedInstanceState == null) handleQuickActions(getIntent());
        else pendingQuickActions = savedInstanceState.getBoolean("pending_quick_actions", false);
        UpdateCheck.onLaunch(this);  // a newer release on GitHub: offered in a dialog
    }

    @Override
    protected void onNewIntent(android.content.Intent intent) {
        super.onNewIntent(intent);
        if (ACTION_MAC_RESTARTED.equals(intent.getAction())) {
            if (!isFinishing() && !isDestroyed()) recreate();
            return;
        }
        if (hasWindowFocus()) GuestClipboard.onPanelFocus(this);
        Installer.handle(this, intent);
        handleQuickActions(intent);
    }

    private void handleQuickActions(android.content.Intent intent) {
        if (quickActions == null || !GuestQuickActions.ACTION.equals(intent.getAction())) return;
        if (hasWindowFocus()) quickActions.show();
        else pendingQuickActions = true;
    }

    private boolean pendingQuickActions;
    private boolean recreatePendingQuickActions;

    /** A completed back with no left-edge gesture closes macOS IME, takes iOS Home, or leaves the app. */
    private void backWithoutGesture() {
        if (macControls != null && macControls.isBarOpen()) {
            macControls.closeBar();
            return;
        }
        if (mac || !panel.showsIos()) {
            moveTaskToBack(true);
        } else {
            panel.home();
        }
    }

    /**
     * A back before Android 14, which says nothing of its gesture: the panel saw where the touch
     * that became it came down (PanelView.takenEdge). From the right edge it is Home, as on
     * Android 14; from the left edge it is nothing on iOS, as before (the middle of that edge is
     * iOS's own, PanelView.updateGestureExclusion). With no such touch it is the button's, so
     * Home, where Android has a back button: where it navigates by gestures, or does not say how,
     * the gesture was one the panel did not see (begun over a system bar, say) and its edge is
     * not known, so nothing is done rather than a Home that a swipe from the left did not ask for.
     */
    private void backUnseen() {
        if (mac || !panel.showsIos()) {
            backWithoutGesture();
            return;
        }
        int edge = panel.takenEdge();
        if (edge == PanelView.EDGE_RIGHT || (edge == PanelView.EDGE_NONE && hasBackButton())) backWithoutGesture();
    }

    /**
     * Whether Android is known to have a back button. Before Android 10 it always has. From
     * then on the system's own setting says (config_navBarInteractionMode: 2 is gestures, no
     * button), read through this activity's resources: the navigation mode is an overlay of the
     * framework's, which Resources.getSystem() does not have applied. A system that does not
     * say is not known to have one.
     */
    private boolean hasBackButton() {
        if (Build.VERSION.SDK_INT < 29) return true;
        int id = getResources().getIdentifier("config_navBarInteractionMode", "integer", "android");
        return id != 0 && getResources().getInteger(id) != 2;
    }

    /**
     * A back gesture's touch in the panel's own coordinates: BackEvent's are the window's, and
     * the panel need not sit at the window's origin (below the strip left to Android's status
     * bar, say, or beside a navigation bar kept shown).
     */
    @android.annotation.TargetApi(34)
    private float[] inPanel(BackEvent e) {
        int[] at = new int[2];
        panel.getLocationInWindow(at);
        return new float[] {e.getTouchX() - at[0], e.getTouchY() - at[1]};
    }

    /**
     * Android's back gesture from the left edge is iOS's, as it happens: the system tells how
     * the finger moves from the moment it takes the gesture, and the panel's finger moves with
     * it (PanelView.backStart). One from the right edge (iOS has none there) and a back with
     * no gesture (the button: onBackInvoked alone, or from Android 16 a gesture of no edge) go
     * through backWithoutGesture: Home, or with no iOS on the panel, out of the app.
     */
    @android.annotation.TargetApi(34)
    private void followBackGestures() {
        getOnBackInvokedDispatcher().registerOnBackInvokedCallback(OnBackInvokedDispatcher.PRIORITY_DEFAULT,
                new OnBackAnimationCallback() {
                    private boolean following;  // a gesture under way, which iOS takes
                    private boolean fromLeft;   // a gesture under way from the left edge, taken or not

                    @Override
                    public void onBackStarted(BackEvent e) {
                        // The left edge alone is iOS's; macOS uses Android back directly.
                        fromLeft = !mac && e.getSwipeEdge() == BackEvent.EDGE_LEFT;
                        float[] at = inPanel(e);
                        following = fromLeft && panel.backStart(at[0], at[1]);
                    }

                    @Override
                    public void onBackProgressed(BackEvent e) {
                        if (following) {
                            float[] at = inPanel(e);
                            panel.backMove(at[0], at[1]);
                        }
                    }

                    @Override
                    public void onBackCancelled() {
                        if (following) panel.backEnd(false);
                        following = fromLeft = false;
                    }

                    @Override
                    public void onBackInvoked() {
                        boolean wasFollowing = following, wasFromLeft = fromLeft;
                        following = fromLeft = false;
                        if (wasFollowing) panel.backEnd(true);
                        // One from the left that iOS did not take is no Home either.
                        else if (!wasFromLeft || !panel.showsIos()) backWithoutGesture();
                    }
                });
    }

    /** Android 13: back is a callback, with nothing of the gesture before its end. */
    @android.annotation.TargetApi(33)
    private void takeBack() {
        getOnBackInvokedDispatcher().registerOnBackInvokedCallback(OnBackInvokedDispatcher.PRIORITY_DEFAULT,
                this::backUnseen);
    }

    // Send both HID events on release: no repeated submits on a long press, and
    // no stuck key if Android cancels the press or a dialog takes focus.
    static final class ReturnKey {
        private int pressed = KeyEvent.KEYCODE_UNKNOWN;

        void cancel() { pressed = KeyEvent.KEYCODE_UNKNOWN; }

        boolean handle(KeyEvent e, PanelLink link) {
            if (e.getAction() == KeyEvent.ACTION_DOWN) {
                if (e.getRepeatCount() == 0) pressed = e.getKeyCode();
                return true;
            }
            if (e.getAction() != KeyEvent.ACTION_UP || pressed != e.getKeyCode()) return false;
            cancel();
            if (!e.isCanceled()) link.tapReturn();
            return true;
        }
    }

    @Override
    public boolean dispatchKeyShortcutEvent(KeyEvent e) {
        // Android can offer a chord here instead of dispatchKeyEvent. System-reserved
        // shortcuts that never reach this window remain Android's.
        if (!watch && !mac && link != null && (gamepad.key(e) || panel.mouseKey(e) || link.keyboard.key(e))) return true;
        return super.dispatchKeyShortcutEvent(e);
    }

    @Override
    public boolean dispatchKeyEvent(KeyEvent e) {
        if (mac && e.getKeyCode() == KeyEvent.KEYCODE_BACK
                && (e.isFromSource(InputDevice.SOURCE_MOUSE) || e.isFromSource(InputDevice.SOURCE_TOUCHPAD))) {
            return true;
        }
        // A physical keyboard's Back and volume keys belong to that keyboard, not
        // the host navigation bar or the phone's volume rocker.
        if (!watch && !mac && link != null && (gamepad.key(e) || panel.mouseKey(e) || link.keyboard.key(e))) return true;
        // Before Android 13 back is a key (from 13 on, onCreate's callback has it), with nothing
        // of the gesture before its end.
        if (e.getKeyCode() == KeyEvent.KEYCODE_BACK) {
            if (e.getAction() == KeyEvent.ACTION_UP && !e.isCanceled()) backUnseen();
            return true;
        }
        if (macControls != null && macControls.handleKeyEvent(e)) return true;
        int usage;
        switch (e.getKeyCode()) {
            case KeyEvent.KEYCODE_ENTER:
            case KeyEvent.KEYCODE_NUMPAD_ENTER:
                View focused = getCurrentFocus();
                if (watch || mac || panel == null || !hasWindowFocus() || !panel.showsIos()
                        || (focused != null && focused != panel)) {
                    returnKey.cancel();
                    return super.dispatchKeyEvent(e);
                }
                return returnKey.handle(e, link) || super.dispatchKeyEvent(e);
            case KeyEvent.KEYCODE_VOLUME_UP:
            case KeyEvent.KEYCODE_VOLUME_DOWN:
                if (watch) { usage = 0; break; }  // the Digital Crown, below
                if (e.getRepeatCount() == 0 && (e.getAction() == KeyEvent.ACTION_DOWN || e.getAction() == KeyEvent.ACTION_UP))
                    volumeKeys.handle(e.getKeyCode() == KeyEvent.KEYCODE_VOLUME_UP,
                            e.getAction() == KeyEvent.ACTION_DOWN, e.isCanceled(), !mac);
                return true;
            // A headset's or keyboard's media keys: the consumer page's, as an iPhone's accessories send them.
            case KeyEvent.KEYCODE_HEADSETHOOK:
            case KeyEvent.KEYCODE_MEDIA_PLAY_PAUSE: usage = PanelLink.USAGE_PLAY_PAUSE; break;
            case KeyEvent.KEYCODE_MEDIA_PLAY: usage = PanelLink.USAGE_PLAY; break;
            case KeyEvent.KEYCODE_MEDIA_PAUSE: usage = PanelLink.USAGE_PAUSE; break;
            case KeyEvent.KEYCODE_MEDIA_NEXT: usage = PanelLink.USAGE_NEXT; break;
            case KeyEvent.KEYCODE_MEDIA_PREVIOUS: usage = PanelLink.USAGE_PREVIOUS; break;
            case KeyEvent.KEYCODE_VOLUME_MUTE: usage = PanelLink.USAGE_MUTE; break;
            default: return super.dispatchKeyEvent(e);
        }
        // A watch has no volume keys: this device's turn its Digital Crown, one way each, and
        // go on turning it while held (the crown is pressed, and the side button, on the case).
        if (watch && usage == 0) {
            if (e.getAction() == KeyEvent.ACTION_DOWN && watchCase != null)
                watchCase.spin(e.getKeyCode() == KeyEvent.KEYCODE_VOLUME_UP, e.getRepeatCount());
            return true;
        }
        if (e.getRepeatCount() == 0 && (e.getAction() == KeyEvent.ACTION_DOWN || e.getAction() == KeyEvent.ACTION_UP))
            link.key(usage, e.getAction() == KeyEvent.ACTION_DOWN);
        return true;
    }

    @Override
    public boolean dispatchTouchEvent(android.view.MotionEvent e) {
        if (!watch && !mac && e.isFromSource(android.view.InputDevice.SOURCE_TOUCHPAD) && gamepad.touch(e)) return true;
        return super.dispatchTouchEvent(e);
    }

    @Override
    public boolean dispatchGenericMotionEvent(android.view.MotionEvent e) {
        if (!watch && !mac && ((e.isFromSource(android.view.InputDevice.SOURCE_TOUCHPAD) && gamepad.touch(e))
                || gamepad.motion(e))) return true;
        return super.dispatchGenericMotionEvent(e);
    }

    /**
     * Keyboards and controllers that come and go: iOS shows its software keyboard only while
     * there is no keyboard, and a controller that is gone lets go of what it held.
     */
    private final android.hardware.input.InputManager.InputDeviceListener inputDevices =
            new android.hardware.input.InputManager.InputDeviceListener() {
                @Override public void onInputDeviceAdded(int id) { inputDevicesChanged(); }
                @Override public void onInputDeviceRemoved(int id) { inputDevicesChanged(); }
                @Override public void onInputDeviceChanged(int id) { inputDevicesChanged(); }
            };

    private void inputDevicesChanged() {
        panel.mouseDevicesChanged();
        link.keyboard.devicesChanged();
        gamepad.devicesChanged();
        sound.devicesChanged(this);
    }

    private void inputFocus(boolean focused) {
        if (watch || mac || link == null) return;
        link.keyboard.focus(focused);
        panel.mouseFocus(focused);
        gamepad.focus(focused);
    }

    /** Draws into the display cutout so the iOS status bar renders edge-to-edge. */
    @android.annotation.TargetApi(28)
    private void configureDisplayCutout() {
        WindowManager.LayoutParams attrs = getWindow().getAttributes();
        attrs.layoutInDisplayCutoutMode = Build.VERSION.SDK_INT >= 30
                ? WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS
                : WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
        getWindow().setAttributes(attrs);
    }

    static final String NAV_BAR = "navigation-bar";
    static final String STATUS_ROOM = "status-bar-room";

    /**
     * Whether the picture leaves a strip at the top to Android (a phone's setting, off by default).
     * With the picture to the very edge, Android's status bar swipe and its top-edge touch zone can
     * take a swipe or a tap meant for iOS's top edge (Control Center, Notification Center, the
     * buttons at the top of the wallpaper editor). The strip is the status bar's height, 28 dp
     * at most, plus 4: a touch on the picture's own edge is iOS's, one in the strip Android's.
     */
    private boolean leavesRoomAtTop() {
        return Build.VERSION.SDK_INT >= 30 && Device.current(this) == Device.PHONE
                && getSharedPreferences("panel", MODE_PRIVATE).getBoolean(STATUS_ROOM, false);
    }

    /**
     * Whether Android's navigation bar stays shown (a phone's setting, off by default): with
     * every bar hidden, a swipe up from the bottom edge meant for iOS's home indicator can
     * reveal Android's bar instead (three-button navigation, or gestures on some devices).
     */
    private boolean keepsNavigationBar() {
        return Build.VERSION.SDK_INT >= 30 && Device.current(this) == Device.PHONE
                && getSharedPreferences("panel", MODE_PRIVATE).getBoolean(NAV_BAR, false);
    }

    /** The panel in a container padded by the navigation bar while it is kept shown. */
    @android.annotation.TargetApi(30)
    private View aboveNavigationBar(PanelView panel) {
        android.widget.FrameLayout root = new android.widget.FrameLayout(this);
        root.setBackgroundColor(0xff000000);
        root.addView(panel);
        root.setOnApplyWindowInsetsListener((v, insets) -> {
            android.graphics.Insets nav = keepsNavigationBar()
                    ? insets.getInsets(WindowInsets.Type.navigationBars()) : android.graphics.Insets.NONE;
            int top = 0;
            if (leavesRoomAtTop()) {
                float density = getResources().getDisplayMetrics().density;
                top = Math.min(insets.getInsetsIgnoringVisibility(WindowInsets.Type.statusBars()).top,
                        Math.round(28 * density));
                if (top > 0) top += Math.round(4 * density);
            }
            v.setPadding(nav.left, top, nav.right, nav.bottom);
            return insets;
        });
        return root;
    }

    /** The system bars that immersive mode hides. */
    @android.annotation.TargetApi(30)
    private int hiddenBars() {
        return keepsNavigationBar() ? WindowInsets.Type.statusBars() : WindowInsets.Type.systemBars();
    }

    /** Re-hides system bars if they stay visible unexpectedly, without fighting transient peeks or IME. */
    @android.annotation.TargetApi(30)
    private void installImmersiveInsetsListener() {
        View decor = getWindow().getDecorView();
        decor.setOnApplyWindowInsetsListener((v, insets) -> {
            if (hasWindowFocus() && !isInMultiWindowMode()
                    && (insets.isVisible(WindowInsets.Type.statusBars())
                        || (!keepsNavigationBar() && insets.isVisible(WindowInsets.Type.navigationBars())))
                    && !insets.isVisible(WindowInsets.Type.ime())) {
                v.removeCallbacks(reapplyImmersive);
                v.postDelayed(reapplyImmersive, IMMERSIVE_REHIDE_DELAY_MS);
            } else {
                v.removeCallbacks(reapplyImmersive);
            }
            return v.onApplyWindowInsets(insets);
        });
    }

    @android.annotation.TargetApi(30)
    private boolean shouldRehideSystemBarsApi30() {
        View decor = getWindow().peekDecorView();
        WindowInsets insets = decor != null ? decor.getRootWindowInsets() : null;
        if (insets == null) return true;
        if (insets.isVisible(WindowInsets.Type.ime())) return false;
        return insets.isVisible(WindowInsets.Type.statusBars())
                || (!keepsNavigationBar() && insets.isVisible(WindowInsets.Type.navigationBars()));
    }

    /** Sticky immersive fullscreen: edge swipes reveal transient bars instead of exiting immediately. */
    private void applyImmersiveMode() {
        if (isFinishing() || isInPictureInPictureMode()) return;
        View decor = getWindow().peekDecorView();
        if (decor != null) decor.removeCallbacks(reapplyImmersive);
        if (Build.VERSION.SDK_INT >= 30) applyImmersiveApi30();
        else applyImmersiveLegacy();
    }

    @android.annotation.TargetApi(30)
    private void applyImmersiveApi30() {
        WindowInsetsController c = getWindow().getInsetsController();
        if (c == null) return;
        c.setSystemBarsBehavior(WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
        int hide = hiddenBars();
        c.hide(hide);
        if (hide != WindowInsets.Type.systemBars()) c.show(WindowInsets.Type.navigationBars());
        boolean room = leavesRoomAtTop();
        if (hide != shownBarsApplied || room != topRoomApplied) {  // a setting changed: the padding follows
            shownBarsApplied = hide;
            topRoomApplied = room;
            View decor = getWindow().peekDecorView();
            if (decor != null) decor.requestApplyInsets();
        }
    }

    private int shownBarsApplied;
    private boolean topRoomApplied;

    @SuppressWarnings("deprecation")
    private void applyImmersiveLegacy() {
        getWindow().getDecorView().setSystemUiVisibility(
                View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
                | View.SYSTEM_UI_FLAG_FULLSCREEN
                | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                | View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN);
    }

    static final String PIP = "picture-in-picture";
    /** Opt-in: normal AudioTrack path so system audio effects (Dolby, spatial) apply. */
    static final String AUDIO_EFFECTS = "audio-effects";
    private boolean resumed;

    static boolean hasPip(android.content.Context c) {
        return c.getPackageManager().hasSystemFeature(android.content.pm.PackageManager.FEATURE_PICTURE_IN_PICTURE);
    }

    private boolean wantsPip() {
        return Device.current(this) == Device.PHONE && getSharedPreferences("panel", MODE_PRIVATE).getBoolean(PIP, false);
    }

    // Use the displayed panel, excluding any letterboxing. The guest keeps its boot geometry.
    private android.app.PictureInPictureParams pipParams() {
        android.app.PictureInPictureParams.Builder b = new android.app.PictureInPictureParams.Builder();
        android.graphics.RectF bounds = new android.graphics.RectF();
        panel.screen(bounds);
        if (!bounds.isEmpty()) {
            int[] xy = new int[2];
            // Android 13 QPR1 and later add the window origin. On the first 13 release
            // Shell may instead fall back to the task bounds for an offset split pane.
            if (Build.VERSION.SDK_INT >= 33) panel.getLocationInWindow(xy);
            else panel.getLocationOnScreen(xy);
            bounds.offset(xy[0], xy[1]);
            android.graphics.Rect source = new android.graphics.Rect();
            bounds.round(source);
            // Stay just inside Android's supported interval of 1:2.39 to 2.39:1.
            int ratio = Math.round(10000f * bounds.width() / bounds.height());
            b.setAspectRatio(new android.util.Rational(Math.max(4200, Math.min(23800, ratio)), 10000));
            if (!source.isEmpty()) b.setSourceRectHint(source);
        }
        if (Build.VERSION.SDK_INT >= 31) b.setAutoEnterEnabled(wantsPip());
        return b.build();
    }

    private void updatePip() {
        if (Build.VERSION.SDK_INT < 31 || !resumed || panel == null || watch || !hasPip(this)
                || isFinishing() || isDestroyed() || isInPictureInPictureMode()) return;
        try { setPictureInPictureParams(pipParams()); }
        catch (IllegalStateException | IllegalArgumentException e) { android.util.Log.w("iDroid", "PiP unavailable", e); }
    }

    @Override
    protected void onUserLeaveHint() {
        super.onUserLeaveHint();
        if (Build.VERSION.SDK_INT >= 31 || panel == null || watch || isFinishing()
                || isInPictureInPictureMode() || !hasPip(this) || !wantsPip()) return;
        try { enterPictureInPictureMode(pipParams()); }
        catch (IllegalStateException | IllegalArgumentException e) { android.util.Log.w("iDroid", "PiP unavailable", e); }
    }

    private void openCameraLink() {
        if (camera != null) { camera.resume(); return; }
        try { camera = new CameraLink(this); }
        catch (java.io.IOException e) { android.util.Log.w("iDroidCamera", "Cannot serve camera", e); }
    }

    /** The window's orientation from what the orientation lock is now (any thread). */
    private void syncRequestedOrientation() {
        if (android.os.Looper.myLooper() != android.os.Looper.getMainLooper()) {
            runOnUiThread(this::syncRequestedOrientation);
            return;
        }
        if (orientationLock != null) applyRequestedOrientation(orientationLock.currentRequestedOrientation());
    }

    private void applyRequestedOrientation(int orientation) {
        if (watch || mac || isFinishing() || isDestroyed() || isInPictureInPictureMode()) return;
        if (orientation != appliedOrientation) {
            appliedOrientation = orientation;
            panel.setPortraitLocked(orientation == android.content.pm.ActivityInfo.SCREEN_ORIENTATION_PORTRAIT);
            setRequestedOrientation(orientation);
        }
    }

    private void syncPerformanceOverlay(boolean inPip) {
        if (performance == null) return;
        boolean hidden = !resumed || inPip
                || (macControls != null && macControls.isBarOpen());
        performance.sync(hidden);
    }
    @Override
    public void onPictureInPictureModeChanged(boolean small, android.content.res.Configuration config) {
        super.onPictureInPictureModeChanged(small, config);
        // 画中画和窗口焦点回调的顺序因系统而异，缩小时立即停止采集。
        if (mic != null) mic.focus(!small && resumed && hasWindowFocus());
        bluetooth.focus(resumed && hasWindowFocus() && !small);
        if (panel == null) return;
        if (quickActions != null) quickActions.setActive(resumed && !small);
        // The panel and audio stay connected until onStop. Release capture while minimized.
        if (small) {
            inputFocus(false);
            if (bootHelp != null) bootHelp.hide();
            syncPerformanceOverlay(true);
            panel.cancelTouches();
            if (camera != null) camera.pause();
            getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        } else {
            // On while iOS's screen is (PanelView.onPower); off, Android's timeout applies.
            if (panel.isPanelOn()) getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
            if (orientationLock != null) applyRequestedOrientation(orientationLock.currentRequestedOrientation());
            if (resumed) {
                inputFocus(hasWindowFocus());
                openCameraLink();
                applyImmersiveMode();
                updatePip();
                syncPerformanceOverlay(false);
            }
        }
    }

    @Override
    public void onConfigurationChanged(Configuration newConfig) {
        super.onConfigurationChanged(newConfig);
        if (link != null) link.refreshDisplayRotation();
        if (motionLink != null) motionLink.refreshDisplay(this);
        syncMacDisplay();
        if (newConfig.densityDpi != lastDensityDpi) {
            lastDensityDpi = newConfig.densityDpi;
            if (panel != null) panel.onDensityChanged();
            if (watchCase != null) watchCase.onDensityChanged();
            if (mac && macRoot != null && macControls != null) rebuildMacControls();
        }
        if (mac && macControls != null) macControls.updateHardwareKeyboard(newConfig);
        if (panel != null && !mac && !watch) panel.syncRotation();
    }

    private void applyPanelBrightness() {
        if (panel != null) panel.applyBrightness(this);
        else WindowBrightness.apply(this);
    }

    /**
     * Settings flipped "Use guest brightness": re-apply on the visible panel. GUEST is already
     * re-read on every IDPW apply (SharedPreferences cache); this only covers the gap until the
     * next event / onResume. No listener — one call per toggle.
     */
    static void refreshBrightnessFromPrefs() {
        MainActivity a = visible == null ? null : visible.get();
        if (a == null || a.isFinishing() || a.isDestroyed()) return;
        a.runOnUiThread(a::applyPanelBrightness);
    }

    @Override
    public void onUserInteraction() {
        super.onUserInteraction();
        bluetooth.input();
    }

    @Override
    protected void onResume() {
        super.onResume();
        if (!isFinishing() && (AppLanguage.needsRefresh(this)
                || appliedThemeMode != ThemePrefs.mode(this))) {
            if (pendingQuickActions) {
                recreatePendingQuickActions = true;
                pendingQuickActions = false;
            }
            recreate();
            return;
        }
        resumed = true;
        refreshPowerState();
        bluetooth.focus(hasWindowFocus() && !isInPictureInPictureMode());
        syncMacDisplay();
        syncDisplayRefreshRate();
        if (quickActions != null) quickActions.setActive(!isInPictureInPictureMode());
        if (mic != null) mic.focus(hasWindowFocus() && !isInPictureInPictureMode());
        if (mac && panel != null) panel.reloadMacPrefs();
        if (mac && macControls != null) {
            macControls.reloadPrefs();
            macControls.updateHardwareKeyboard(getResources().getConfiguration());
        }
        if (panel != null && !isInPictureInPictureMode()) {
            inputFocus(hasWindowFocus());
            openCameraLink();
        }
        updatePip();
        applyPanelBrightness();
        applyImmersiveMode();
        syncPerformanceOverlay(isInPictureInPictureMode());
    }

    @Override
    protected void onSaveInstanceState(android.os.Bundle out) {
        super.onSaveInstanceState(out);
        out.putBoolean("pending_quick_actions", pendingQuickActions || recreatePendingQuickActions);
    }

    @Override
    protected void onPause() {
        resumed = false;
        bluetooth.focus(false);
        returnKey.cancel();
        inputFocus(false);
        volumeKeys.cancel();
        if (bootHelp != null) bootHelp.hide();
        if (performance != null) performance.stop();
        View decor = getWindow().peekDecorView();
        if (decor != null) decor.removeCallbacks(reapplyImmersive);
        if (mic != null) mic.focus(false);
        pendingQuickActions = false;
        if (quickActions != null) quickActions.setActive(false);
        super.onPause();
    }

    private final VolumeKeys volumeKeys = new VolumeKeys() {
        @Override void delay(boolean start) {
            if (start) volumeHandler.postDelayed(this, CHORD_MS);
            else volumeHandler.removeCallbacks(this);
        }
        @Override void key(int usage, boolean down) { link.key(usage, down); }
        @Override void pair(int first, boolean firstDown, int second, boolean secondDown) {
            link.keyPair(PanelLink.PAGE_CONSUMER, first, firstDown, second, secondDown);
        }
    };

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        View decor = getWindow().peekDecorView();
        if (mic != null) mic.focus(resumed && hasFocus && !isInPictureInPictureMode());
        bluetooth.focus(resumed && hasFocus && !isInPictureInPictureMode());
        if (hasFocus) GuestClipboard.onPanelFocus(this);
        inputFocus(hasFocus && resumed && !isInPictureInPictureMode());
        if (hasFocus) {
            if (decor != null) decor.removeCallbacks(releaseKeysIfUnfocused);
            applyPanelBrightness();
            if (pendingQuickActions) {
                pendingQuickActions = false;
                quickActions.show();
            }
            applyImmersiveMode();
        } else {
            returnKey.cancel();
            volumeKeys.cancel();
            if (macControls != null) scheduleKeyRelease();
            if (decor != null) decor.removeCallbacks(reapplyImmersive);
        }
    }

    @Override
    protected void onStart() {
        super.onStart();
        if (displayManager != null) {
            if (Build.VERSION.SDK_INT >= 36) registerDisplayListenerApi36();
            else displayManager.registerDisplayListener(displayListener, volumeHandler);
        }
        if (Build.VERSION.SDK_INT >= 29) registerThermalListener();
        android.content.IntentFilter powerSaveFilter = new android.content.IntentFilter(android.os.PowerManager.ACTION_POWER_SAVE_MODE_CHANGED);
        if (Build.VERSION.SDK_INT >= 33) registerReceiver(powerSaveMode, powerSaveFilter, android.content.Context.RECEIVER_NOT_EXPORTED);
        else registerReceiver(powerSaveMode, powerSaveFilter);
        refreshPowerState();
        if (orientationLock != null) orientationLock.start();
        android.view.Display startDisplay = currentDisplay();
        lastDisplayRotationState = displayRotationState(startDisplay);
        if (panel != null && !mac && !watch) panel.syncRotation();
        syncDisplayRefreshRate(startDisplay);
        final android.content.Context app = getApplicationContext();
        final PanelLink startLink = link;
        // Seed the phone's ringer position before starting the boot thread so
        // PanelLink's connect handshake never sends its default (ring=true) ahead
        // of the actual Android ringer mode (#1103).
        startLink.ringer(audio.getRingerMode() == android.media.AudioManager.RINGER_MODE_NORMAL);
        final AudioLink startSound = new AudioLink();
        sound = startSound;
        acquireMulticastLock(app);
        syncMacDisplay();
        if (!watch && !mac) {
            getSystemService(android.hardware.input.InputManager.class).registerInputDeviceListener(inputDevices, volumeHandler);
            inputDevicesChanged();
        }
        new Thread(() -> {  // (it looks for a running system at its panel socket first)
            boolean first = Setup.firstBoot(app);  // before the boot: it makes what tells
            BootStats previous = Kernel.stats;
            // The service follows the guest, not the Activity connection. Keep the
            // decision with boot so an old failure cannot stop a newer guest.
            synchronized (Kernel.class) {
                Kernel.State state = Kernel.boot(app);
                if (state != Kernel.State.RUNNING) {
                    BackgroundService.stop();
                    boolean gpu = state == Kernel.State.FAILED && Kernel.gpuRequired();
                    runOnUiThread(() -> showBootFailure(startLink, state, gpu));
                    return;
                }
                BackgroundService.start(app);
            }
            // The Mac has no SendToAndroid poller. Refresh Android's cached roots after repair.
            if (Device.current(app) == Device.MAC) IosFiles.rootsChanged(app);
            // A reconnect skips GuestFiles.install. Never create input for a running guest.
            if (MicLink.available(app)) {
                runOnUiThread(() -> {
                    if (link != startLink) return;  // onStop retired this connection
                    mic = new MicLink(this);
                    mic.focus(resumed && hasWindowFocus() && !isInPictureInPictureMode());
                });
            }
            BootStats current = Kernel.stats;
            panel.observe(startLink, current, previous != current);
            if (orientationLock != null) orientationLock.onBootObserved(current, previous != current);
            startLink.start(PanelLink.socketPath(app));
            startSound.start(app, AudioLink.socketPath(app));
            if (homeReady != null) {
                // A new boot has now removed the previous marker. onStop retires the link
                // before stopping these watches; check it under the same lock as stop().
                synchronized (homeReady) {
                    if (!startLink.stopped()) homeReady.start();
                }
            }
            panel.clearFailure(first || Kernel.started());
            if (first)
                panel.setStatus(app.getString(R.string.status_first_boot), app.getString(R.string.status_first_boot_detail));
            if (Kernel.started()) watchBoot(app);
        }, "boot").start();
        if (!isInPictureInPictureMode()) openCameraLink();
        haptics = HapticLink.open(this, startSound::outputLatencyMs);
        volume = new VolumeLink(new java.io.File(Kernel.home(this), "volume.sock").getPath(),
                this::onGuestVolume, mac ? this::syncMacVolume : this::decideReturn);
        linkDecided = false;  // the answer comes with this connection, before one of its records
        volume.start();
        // Android remembers each output's volume. On iOS, let volumePoll report
        // the new level instead of copying the speaker level to a headset.
        audio.registerAudioDeviceCallback(deviceCallback, volumeHandler);
        volumeHandler.postDelayed(volumePoll, 1000);
        android.content.IntentFilter ringer = new android.content.IntentFilter(android.media.AudioManager.RINGER_MODE_CHANGED_ACTION);
        if (Build.VERSION.SDK_INT >= 33) registerReceiver(ringerMode, ringer, android.content.Context.RECEIVER_NOT_EXPORTED);
        else registerReceiver(ringerMode, ringer);
        if (macExternal != null) macExternal.start();
        if (Device.current(this) == Device.PHONE) motionLink = MotionLink.start(this);
        if (Device.current(this).ios()) LocationLink.start(this);  // while iDroid is in front (where the permission is granted)
        // What iOS puts in On My iPhone > Send to Android, in Download/iOS.
        if (Device.current(this).ios()) SendToAndroid.start(this);
    }

    private void showBootFailure(PanelLink startLink, Kernel.State state, boolean gpu) {
        if (link != startLink || isFinishing() || isDestroyed()) return;
        Device device = Device.current(this);
        String detail;
        if (state == Kernel.State.NO_FIRMWARE)
            detail = getString(R.string.first_boot_no_firmware);
        else if (gpu)
            detail = device.words(getString(R.string.gpu_required)).toString();
        else
            detail = getString(R.string.settings_title) + " → " + getString(R.string.settings_logs);
        panel.showFailure(device.words(getString(R.string.status_failed)).toString(), detail);
        if (gpu) {
            // The guide explains what's missing and lets the user choose CPU rendering.
            startActivity(new android.content.Intent(this, SetupActivity.class).putExtra(SetupActivity.GPU_STEP, true)
                    .addFlags(android.content.Intent.FLAG_ACTIVITY_NEW_TASK
                            | android.content.Intent.FLAG_ACTIVITY_CLEAR_TASK));
            finish();
        }
    }

    /**
     * The phone's ringer mode, as iOS's ring/silent switch: silent or vibrate is the switch at
     * silent. A phone with no switch would otherwise be taken for one at silent.
     */
    private final android.content.BroadcastReceiver ringerMode = new android.content.BroadcastReceiver() {
        @Override
        public void onReceive(android.content.Context context, android.content.Intent intent) {
            link.ringer(audio.getRingerMode() == android.media.AudioManager.RINGER_MODE_NORMAL);
        }
    };

    private final android.content.BroadcastReceiver powerSaveMode = new android.content.BroadcastReceiver() {
        @Override
        public void onReceive(android.content.Context context, android.content.Intent intent) {
            powerSave = powerManager != null && powerManager.isPowerSaveMode();
            syncDisplayRefreshRate();
        }
    };

    /**
     * A boot that ends after it started: ikernel is up, then its first process, launchd, exits
     * (a guest process trapped, a daemon crash-looped until the system gave up) and the panel
     * never answers. The panel used to keep the boot screen, and the reason stayed in
     * files/ikernel.log, where only adb found it. This watches the system this app process
     * started for five minutes and, when it ends, says so with the log's last word on it
     * (Kernel.why: the guest process and its signal, launchd's status).
     */
    private void watchBoot(android.content.Context app) {
        final int boot = Kernel.generation();  // this boot's: another one's end is not this one's
        // A watcher of an earlier boot may still be alive (its report is dropped by Kernel.report):
        // that is not a reason to leave this boot unwatched.
        if (bootWatch != null && bootWatch.isAlive() && bootWatched == boot) return;
        bootWatched = boot;
        // A recreated activity may watch the same boot. Keep watching for the service,
        // but do not hold this activity and its panel for the full five minutes.
        final java.lang.ref.WeakReference<MainActivity> owner = self;
        bootWatch = new Thread(() -> {
            for (int i = 0; i < 150; i++) {
                android.os.SystemClock.sleep(2000);
                if (boot != Kernel.generation()) return;
                if (!Kernel.ended()) continue;
                Kernel.report(boot, () -> {  // this boot's system is gone
                    BackgroundService.stop();
                    WifiLink.stop();
                });
                if (owner.get() == null) return;
                String why = Kernel.why(app);
                Kernel.report(boot, () -> {  // the boot or the activity may have changed during the read
                    MainActivity a = owner.get();
                    if (a != null) a.panel.showFailure(
                            Device.current(app).words(app.getString(R.string.status_failed)).toString(),
                            why != null ? why : app.getString(R.string.status_failed_detail));
                });
                return;
            }
        }, "boot-watch");
        bootWatch.start();
    }

    /** The phone's own volume, to iOS: only a change, and not while iOS's is landing. */
    private final Runnable volumePoll = new Runnable() {
        @Override
        public void run() {
            panel.sampleFrames();
            syncDisplayRefreshRate();
            if (bootHelp != null && resumed && !isInPictureInPictureMode()) bootHelp.update();
            float v = audio.getStreamVolume(android.media.AudioManager.STREAM_MUSIC) / (float) maxVolume;
            boolean landing = android.os.SystemClock.uptimeMillis() - guestAt < 1500;
            // Not before the answer to whose volume is newer: until then the phone's step is
            // not the one iOS is to get.
            if (linkDecided && volumeAtHide < 0 && !landing
                    && (sentVolume < 0 || Math.abs(v - sentVolume) > 0.5f / maxVolume)) {
                sentVolume = v;
                saveSentVolume(v);
                // What the Mac's volume now is: a route change reapplying the level from before
                // would restore it, not this one.
                if (mac) guestVolume = v;
                VolumeLink l = volume;
                if (l != null) l.set(v);
            }
            volumeHandler.postDelayed(this, 1000);
        }
    };

    /** Retain the existing route-change policy on macOS and watchOS. */
    private final android.media.AudioDeviceCallback deviceCallback = new android.media.AudioDeviceCallback() {
        @Override public void onAudioDevicesAdded(android.media.AudioDeviceInfo[] added) { update(); }
        @Override public void onAudioDevicesRemoved(android.media.AudioDeviceInfo[] removed) { update(); }
        private void update() {
            if (!watch && !mac && sound != null) sound.devicesChanged(MainActivity.this);
            if (mac || watch) applyGuestVolume();
        }
    };

    @Override
    public void onRequestPermissionsResult(int request, String[] permissions, int[] results) {
        super.onRequestPermissionsResult(request, permissions, results);
        if (request == CameraLink.REQUEST && camera != null)
            camera.permissionResult(results.length != 0 && results[0] == android.content.pm.PackageManager.PERMISSION_GRANTED);
        else if (request == LocationLink.REQUEST) {
            if (Device.current(this).ios())
                LocationLink.start(this);
            else if (Device.current(this) == Device.MAC)
                WifiLink.refresh();
        } else if (request == BluetoothPower.PERMISSION)
            bluetooth.permissionResult(results.length > 0);
        else if (request == BluetoothPairing.PERMISSION)
            bluetooth.pairing.permissionResult(results.length > 0
                    && results[0] == android.content.pm.PackageManager.PERMISSION_GRANTED);
    }

    @Override
    protected void onActivityResult(int request, int result, android.content.Intent data) {
        super.onActivityResult(request, result, data);
        if (request == BluetoothPower.ENABLE) bluetooth.enableResult(result == RESULT_OK);
        else if (request == BluetoothPairing.DISCOVERABLE) bluetooth.pairing.result(result);
    }

    /** Seeds macOS with Android's current media volume whenever the volume link connects. */
    private void syncMacVolume() {
        volumeAtHide = -1;  // answered here: the phone's volume is the Mac's
        float v = audio.getStreamVolume(android.media.AudioManager.STREAM_MUSIC) / (float) maxVolume;
        sentVolume = v;
        saveSentVolume(v);
        // The Mac has just been seeded: the level the kernel kept from before the connection
        // is older than that seed and is not to be applied on top of it.
        muteReplay = true;
        guestVolume = v;
        VolumeLink l = volume;
        if (l != null) l.set(v);
        linkDecided = true;  // published when the seed is out: no poll interleaves the answer
    }

    /**
     * A link came up, before it reads a record: whose volume is the newer one? The phone's,
     * if it was changed while iOS's was not being applied (iDroid behind, or this app started
     * again); otherwise iOS's, and the kernel's replay of it stands. The answer to the phone's
     * side keeps the replay from being applied: it is the level from before the answer.
     */
    private void decideReturn() {
        muteReplay = false;  // per connection: a flag left from the last one is not this one's
        int step = audio.getStreamVolume(android.media.AudioManager.STREAM_MUSIC);
        int atHide = volumeAtHide;
        volumeAtHide = -1;  // the question is answered once, for this link
        try {
            // The phone's level when iOS's was last the one applied: the step at iDroid
            // going behind, or — after a process that died there has no such field — the
            // one it last told iOS.
            int known;
            if (atHide >= 0) known = atHide;
            else if (sentVolume >= 0) known = Math.round(sentVolume * maxVolume);
            else return;  // nothing was ever applied: there is nothing to prefer
            if (step == known) return;  // changed nothing outside: iOS's replay stands
            // The phone's level is the newer one: it is what iOS gets, and the replay of the
            // level from before it is not to be applied.
            muteReplay = true;
            guestVolume = step / (float) maxVolume;
            sentVolume = guestVolume;
            saveSentVolume(guestVolume);
            VolumeLink l = volume;
            if (l != null) l.set(guestVolume);
        } finally {
            linkDecided = true;  // published when the answer is out: no poll interleaves it
        }
    }

    private void saveSentVolume(float v) {
        getSharedPreferences("volume", MODE_PRIVATE).edit().putFloat("sent", v).apply();
    }

    /**
     * iOS's volume: the phone's media volume follows it, so the sound heard is the volume the
     * iOS HUD shows (the keys are iOS's, and its HUD is the one that appears).
     */
    private void onGuestVolume(float v, boolean replay) {
        if (replay) {
            if (muteReplay) {
                muteReplay = false;  // the level from before the answer: the phone's is newer
                return;
            }
        } else if (muteReplay) {
            muteReplay = false;  // no replay came: a record of iOS's own is not one to drop
        }
        guestVolume = v;
        guestAt = android.os.SystemClock.uptimeMillis();
        sentVolume = v;  // what the phone has now came from iOS
        saveSentVolume(v);
        applyGuestVolume();
    }

    /** Apply a guest volume change to Android's current media stream. */
    private void applyGuestVolume() {
        if (!linkDecided) return;  // nothing is to be applied before this link's answer
        float v = guestVolume;
        if (v < 0) return;
        int step = Math.round(v * maxVolume);
        if (step < 0) step = 0;
        if (step > maxVolume) step = maxVolume;
        if (audio.getStreamVolume(android.media.AudioManager.STREAM_MUSIC) != step)
            audio.setStreamVolume(android.media.AudioManager.STREAM_MUSIC, step, 0);
    }

    @Override
    protected void onStop() {
        bluetooth.stop();
        if (mic != null) { mic.focus(false); mic = null; }
        View decor = getWindow().peekDecorView();
        if (decor != null) decor.removeCallbacks(releaseKeysIfUnfocused);
        if (macControls != null) macControls.releaseAllKeys();
        volumeKeys.cancel();
        if (motionLink != null) { motionLink.release(); motionLink = null; }
        LocationLink.stop(this);
        if (displayManager != null) displayManager.unregisterDisplayListener(displayListener);
        if (Build.VERSION.SDK_INT >= 29) unregisterThermalListener();
        lastDisplayRotationState = -1;
        if (orientationLock != null) orientationLock.stop();
        if (camera != null) camera.pause();
        if (haptics != null) { haptics.close(); haptics = null; }
        volumeHandler.removeCallbacks(volumePoll);
        volumeAtHide = audio.getStreamVolume(android.media.AudioManager.STREAM_MUSIC);
        panel.sampleFrames();
        audio.unregisterAudioDeviceCallback(deviceCallback);
        unregisterReceiver(ringerMode);
        unregisterReceiver(powerSaveMode);
        if (!watch && !mac) {
            getSystemService(android.hardware.input.InputManager.class).unregisterInputDeviceListener(inputDevices);
            inputFocus(false);
        }
        if (volume != null) volume.stop();
        if (sound != null) sound.stop();
        link.stop();
        if (homeReady != null) homeReady.stop();
        if (macExternal != null) macExternal.stop();
        releaseMulticastLock();
        hasSyncedRefresh = false;
        powerSave = false;
        thermalStatus = 0;
        link = new PanelLink(panel, this, gamepad);
        panel.setLink(link);
        super.onStop();
    }

    @Override
    protected void onDestroy() {
        if (visible == self) visible = null;
        self.clear();
        if (Kernel.onEnd == end) Kernel.onEnd = null;
        if (camera != null) { camera.close(); camera = null; }
        if (mac && isFinishing()) MacExternalDisplay.setLaunchDisplayId(android.view.Display.DEFAULT_DISPLAY);
        super.onDestroy();
    }

    private void acquireMulticastLock(final android.content.Context app) {
        try {
            android.net.wifi.WifiManager wifi = (android.net.wifi.WifiManager)
                    app.getApplicationContext().getSystemService(android.content.Context.WIFI_SERVICE);
            if (wifi != null && multicastLock == null) {
                multicastLock = wifi.createMulticastLock("iDroidMulticast");
                multicastLock.setReferenceCounted(false);
                multicastLock.acquire();
            }
        } catch (Throwable e) {
            android.util.Log.w("iDroidNet", "Cannot acquire MulticastLock", e);
        }
    }

    private void releaseMulticastLock() {
        if (multicastLock != null) {
            try {
                if (multicastLock.isHeld()) multicastLock.release();
            } catch (Throwable ignored) {
            }
            multicastLock = null;
        }
    }
}
