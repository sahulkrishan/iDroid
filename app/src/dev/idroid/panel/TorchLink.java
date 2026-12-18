// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.annotation.TargetApi;
import android.content.Context;
import android.hardware.camera2.CameraAccessException;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraManager;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.os.Build;
import android.os.Handler;
import android.os.HandlerThread;
import android.util.Log;

import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/**
 * The client end of ikernel's torch link (kernel/hostlink.h): bridges iOS flashlight
 * requests (/dev/idroid-torch) to Android's hardware camera LED via CameraManager
 * (setTorchMode / API 33+ turnOnTorchWithStrengthLevel, neither of which requires the
 * CAMERA permission). Reconnects for as long as the app process lives and turns the torch
 * off if iDroid turned it on and the guest disconnects or shuts down.
 */
final class TorchLink {
    private static final String TAG = "iDroid";
    static final int REQUEST_MAGIC = 0x52544449;  // 'IDTR'
    static final int STATUS_MAGIC = 0x53544449;   // 'IDTS'
    static final int REQUEST_OFF = 0;             // explicit guest off
    static final int REQUEST_ON = 1;              // turn on at level
    static final int REQUEST_RELEASE = 2;         // automatic release: off only if iDroid still owns LED
    static final int FLAG_AVAILABLE = 1 << 0;
    static final int FLAG_ON = 1 << 1;
    static final int FLAG_HAS_FLASH = 1 << 2;
    static final int FLAG_KNOWN = 1 << 3;

    private static TorchLink instance;

    private final Context app;
    private final Object lock = new Object();
    private final Object hwLock = new Object();
    private final TorchLinkState state = new TorchLinkState();
    private CameraManager cm;
    private volatile Handler callbackHandler;
    private String cameraId;
    private int maxStrength;
    private byte[] lastStatus;
    private boolean fresh;
    private LocalSocket socket;
    private int pokeGen;
    private volatile boolean initialized;

    private TorchLink(Context c) {
        app = c;
    }

    static File socketPath(Context c) {
        return new File(Kernel.home(c), "torch.sock");
    }

    static synchronized void start(Context c) {
        if (instance != null) return;
        instance = new TorchLink(c.getApplicationContext());
        new Thread(instance::begin, "torch-link").start();
    }

    /** Wakes any reconnect backoff immediately when a new ikernel process starts. */
    static void poke() {
        TorchLink t;
        synchronized (TorchLink.class) {
            t = instance;
        }
        if (t == null) return;
        synchronized (t.lock) {
            t.pokeGen++;
            t.lock.notifyAll();
        }
    }

    /** Turns the LED off if iDroid turned it on (e.g. on Kernel.shutdown()). */
    static void turnOff() {
        TorchLink t;
        synchronized (TorchLink.class) {
            t = instance;
        }
        // Until the probe completes this link cannot own a torch or accept a request.
        if (t != null && t.initialized) t.turnOffIfOwned();
    }

    static int levelToStrength(float level, int maxStrength) {
        return TorchLinkState.levelToStrength(level, maxStrength);
    }

    static float strengthToLevel(boolean on, int strength, int maxStrength) {
        return TorchLinkState.strengthToLevel(on, strength, maxStrength);
    }

    private void begin() {
        // Camera enumeration can block on Binder. Do it on the link thread before connecting.
        cm = app.getSystemService(CameraManager.class);
        probeHardware();
        synchronized (lock) {
            state.configureHardware(cameraId != null, maxStrength);
        }
        publishStatus();
        if (cm != null && cameraId != null) {
            HandlerThread cbThread = new HandlerThread("torch-callback");
            cbThread.start();
            Handler handler = new Handler(cbThread.getLooper());
            callbackHandler = handler;
            try {
                cm.registerTorchCallback(new CameraManager.TorchCallback() {
                    @Override
                    public void onTorchModeUnavailable(String id) {
                        if (!cameraId.equals(id)) return;
                        synchronized (lock) {
                            state.onTorchModeUnavailable();
                        }
                        publishStatus();
                    }

                    @Override
                    public void onTorchModeChanged(String id, boolean enabled) {
                        if (!cameraId.equals(id)) return;
                        int cur = 0;
                        if (enabled) {
                            cur = (Build.VERSION.SDK_INT >= 33 && maxStrength > 1)
                                    ? readStrengthLevel() : 1;
                        }
                        boolean publish;
                        synchronized (lock) {
                            publish = state.onTorchModeChanged(enabled, cur);
                        }
                        if (publish) publishStatus();
                    }

                    @Override
                    public void onTorchStrengthLevelChanged(String id, int newStrengthLevel) {
                        if (!cameraId.equals(id)) return;
                        synchronized (lock) {
                            state.onTorchStrengthLevelChanged(newStrengthLevel);
                        }
                        publishStatus();
                    }
                }, handler);
            } catch (RuntimeException e) {
                callbackHandler = null;
                cbThread.quitSafely();
                Log.w(TAG, "cannot register torch callback", e);
            }
        }
        initialized = true;
        run();
    }

    private void probeHardware() {
        if (cm == null) return;
        String fallbackId = null;
        int fallbackMax = 0;
        try {
            for (String id : cm.getCameraIdList()) {
                CameraCharacteristics cc = cm.getCameraCharacteristics(id);
                Boolean has = cc.get(CameraCharacteristics.FLASH_INFO_AVAILABLE);
                if (!Boolean.TRUE.equals(has)) continue;
                int max = maxStrengthFor(cc);
                Integer facing = cc.get(CameraCharacteristics.LENS_FACING);
                if (facing != null && facing == CameraCharacteristics.LENS_FACING_BACK) {
                    cameraId = id;
                    maxStrength = max;
                    return;
                }
                if (fallbackId == null) {
                    fallbackId = id;
                    fallbackMax = max;
                }
            }
        } catch (CameraAccessException | RuntimeException e) {
            Log.w(TAG, "cannot query camera flash", e);
        }
        cameraId = fallbackId;
        maxStrength = fallbackMax;
    }

    private static int maxStrengthFor(CameraCharacteristics cc) {
        if (Build.VERSION.SDK_INT >= 33) {
            Integer max = maxStrengthApi33(cc);
            if (max != null && max > 1) return max;
        }
        return 1;
    }

    @TargetApi(33)
    private static Integer maxStrengthApi33(CameraCharacteristics cc) {
        return cc.get(CameraCharacteristics.FLASH_INFO_STRENGTH_MAXIMUM_LEVEL);
    }

    @TargetApi(33)
    private int readStrengthLevel() {
        try {
            int level = cm.getTorchStrengthLevel(cameraId);
            return level > 0 ? Math.min(maxStrength, level) : maxStrength;
        } catch (CameraAccessException | RuntimeException e) {
            return maxStrength;
        }
    }

    @TargetApi(33)
    private void turnOnWithStrengthApi33(int strengthLevel) throws CameraAccessException {
        cm.turnOnTorchWithStrengthLevel(cameraId, strengthLevel);
    }

    private void publishStatus() {
        synchronized (lock) {
            lastStatus = state.encodeStatus();
            fresh = true;
            lock.notifyAll();
        }
    }

    /**
     * Posts a FIFO barrier onto the TorchCallback handler so callbacks already queued before
     * our successful ON command (such as an external ON/OFF pair) run while settledEpoch < epoch
     * and cannot clear ownership of the new ON, while a real unexpected OFF/unavailable that
     * remains the final state at the barrier reconciles ownership off.
     */
    private void postOwnershipBarrier(final long epoch) {
        Handler h = callbackHandler;
        if (h != null) {
            h.post(() -> {
                synchronized (lock) {
                    state.onOwnershipBarrier(epoch);
                }
            });
        } else {
            synchronized (lock) {
                state.onOwnershipBarrier(epoch);
            }
        }
    }

    private void applyRequest(LocalSocket s, int op, float level) {
        if (op == REQUEST_ON && (Float.isNaN(level) || Float.isInfinite(level) || level <= 0.0f)) {
            op = REQUEST_OFF;
        }
        synchronized (hwLock) {
            synchronized (lock) {
                if (socket != s) return;
            }
            if (op == REQUEST_RELEASE) {
                turnOffIfOwnedLocked();
                publishStatus();
                return;
            }
            if (cm == null || cameraId == null) {
                publishStatus();
                return;
            }
            boolean expectOffCb = false;
            try {
                if (op == REQUEST_ON) {
                    int target = levelToStrength(level, maxStrength);
                    if (Build.VERSION.SDK_INT >= 33 && maxStrength > 1) {
                        turnOnWithStrengthApi33(target);
                    } else {
                        cm.setTorchMode(cameraId, true);
                        target = 1;
                    }
                    final long epoch;
                    synchronized (lock) {
                        epoch = state.onLocalOnSucceeded(target);
                    }
                    postOwnershipBarrier(epoch);
                } else {
                    synchronized (lock) {
                        expectOffCb = state.beginLocalOff(callbackHandler != null);
                    }
                    cm.setTorchMode(cameraId, false);
                    synchronized (lock) {
                        state.finishLocalOff();
                    }
                }
            } catch (CameraAccessException | IllegalArgumentException | SecurityException e) {
                Log.w(TAG, "cannot set torch mode (" + op + ")", e);
                synchronized (lock) {
                    state.failLocalOp(e instanceof CameraAccessException, expectOffCb);
                }
            }
        }
        publishStatus();
    }

    private void turnOffIfOwned() {
        synchronized (hwLock) {
            turnOffIfOwnedLocked();
        }
    }

    private void turnOffIfOwnedLocked() {
        final int releaseAction;
        synchronized (lock) {
            releaseAction = state.beginReleaseIfOwned(callbackHandler != null,
                    cm != null && cameraId != null);
        }
        if (releaseAction == TorchLinkState.RELEASE_NOOP) return;
        try {
            cm.setTorchMode(cameraId, false);
            synchronized (lock) {
                state.finishReleaseOff();
            }
        } catch (CameraAccessException | RuntimeException e) {
            synchronized (lock) {
                state.failReleaseOff(releaseAction == TorchLinkState.RELEASE_OFF_EXPECT_CB);
            }
            Log.w(TAG, "cannot turn torch off", e);
        }
    }

    private void run() {
        int attempt = 0;
        while (true) {
            byte[] status = null;
            LocalSocket s = null;
            boolean interrupted = false;
            int seenPoke = 0;
            synchronized (lock) {
                while (!fresh) {
                    try {
                        lock.wait();
                    } catch (InterruptedException e) {
                        interrupted = true;
                        break;
                    }
                }
                if (!interrupted) {
                    seenPoke = pokeGen;
                    status = lastStatus;
                    fresh = false;
                    s = socket;
                }
            }
            if (interrupted) {
                turnOffIfOwned();
                return;
            }
            try {
                if (s == null) s = connect();
                OutputStream out = s.getOutputStream();
                out.write(status);
                out.flush();
                attempt = 0;
            } catch (IOException e) {
                lost(s);
                long delayMs = BootWait.retryDelayMs(attempt++, 1000);
                long deadline = System.nanoTime() + delayMs * 1_000_000L;
                synchronized (lock) {
                    while (pokeGen == seenPoke) {
                        long leftNs = deadline - System.nanoTime();
                        if (leftNs <= 0) break;
                        try {
                            lock.wait(leftNs / 1_000_000L, (int) (leftNs % 1_000_000L));
                        } catch (InterruptedException x) {
                            interrupted = true;
                            break;
                        }
                    }
                    if (pokeGen != seenPoke) attempt = 0;
                }
                if (interrupted) {
                    turnOffIfOwned();
                    return;
                }
            }
        }
    }

    private LocalSocket connect() throws IOException {
        LocalSocket s = new LocalSocket();
        try {
            s.connect(new LocalSocketAddress(socketPath(app).getPath(), LocalSocketAddress.Namespace.FILESYSTEM));
            if (s.getPeerCredentials().getUid() != android.os.Process.myUid())
                throw new IOException("unexpected torch socket peer");
        } catch (IOException e) {
            s.close();
            throw e;
        }
        synchronized (lock) {
            socket = s;
        }
        new Thread(() -> readLoop(s), "torch-link-rx").start();
        return s;
    }

    private void readLoop(LocalSocket s) {
        byte[] pkt = new byte[12];
        try {
            InputStream in = s.getInputStream();
            while (true) {
                int have = 0;
                while (have < pkt.length) {
                    int n = in.read(pkt, have, pkt.length - have);
                    if (n < 0) return;
                    have += n;
                }
                ByteBuffer b = ByteBuffer.wrap(pkt).order(ByteOrder.LITTLE_ENDIAN);
                int magic = b.getInt();
                if (magic != REQUEST_MAGIC) return;
                int op = b.getInt();
                float level = b.getFloat();
                if (op != REQUEST_OFF && op != REQUEST_ON && op != REQUEST_RELEASE) return;
                applyRequest(s, op, level);
            }
        } catch (IOException ignored) {
        } finally {
            lost(s);
        }
    }

    private void lost(LocalSocket s) {
        boolean dropped;
        synchronized (hwLock) {
            synchronized (lock) {
                if (socket != s) return;
                socket = null;
                fresh = true;
                dropped = s != null;
                lock.notifyAll();
            }
            if (dropped) turnOffIfOwnedLocked();
        }
        if (s != null) {
            try {
                s.close();
            } catch (IOException ignored) {
            }
        }
    }
}
