// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.Manifest;
import android.app.Activity;
import android.content.Context;
import android.content.pm.PackageManager;
import android.media.AudioDeviceCallback;
import android.media.AudioDeviceInfo;
import android.media.AudioFormat;
import android.media.AudioManager;
import android.media.AudioRecord;
import android.media.MediaRecorder;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.os.Build;
import android.util.Log;

import java.io.DataInputStream;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;

/**
 * The phone's microphone, for iOS (/dev/idroid-mic, kernel/hostlink.cpp).
 * Waits for 'IDMC' start header from ikernel, captures 48 kHz mono 16-bit PCM using
 * UNPROCESSED when available, handles USB microphone hot-plugging, and applies optional
 * linear-phase FIR calibration compensation before streaming samples back to the kernel.
 */
final class MicLink {
    static final int REQUEST = 72;
    private static final String TAG = "iDroidMic";
    private static final int MAGIC_START = 0x434d4449;  // 'IDMC' LE
    private static final int MAGIC_STOP = 0x504f5453;   // 'STOP' LE
    private static final int FRAME_SAMPLES = 512;

    private static volatile MicLink activeInstance;

    private final Activity activity;
    private final AudioManager audioManager;
    private final MicCalibrationFilter filter = new MicCalibrationFilter();
    private final Object permLock = new Object();
    private boolean permDone;
    private boolean permGranted;

    private volatile boolean running;
    private volatile boolean restartCapture;
    private Thread thread;
    private AudioDeviceCallback deviceCallback;
    private File socketPath;
    private LocalSocket bound;
    private LocalServerSocket listener;
    private volatile LocalSocket activePeer;

    MicLink(Activity activity) {
        this.activity = activity;
        this.audioManager = (AudioManager) activity.getSystemService(Context.AUDIO_SERVICE);
        filter.reload(activity);
    }

    static boolean isPeerAuthorized(int peerUid, int myUid) {
        return peerUid == myUid;
    }

    static void reloadConfig(Context c) {
        MicLink inst = activeInstance;
        if (inst != null) {
            inst.filter.reload(c);
            inst.restartCapture = true;
        }
    }

    void start() {
        File path = new File(Kernel.home(activity), "mic.sock");
        path.delete();
        LocalSocket b = new LocalSocket(LocalSocket.SOCKET_STREAM);
        LocalServerSocket ls;
        try {
            b.bind(new LocalSocketAddress(path.getPath(), LocalSocketAddress.Namespace.FILESYSTEM));
            ls = new LocalServerSocket(b.getFileDescriptor());
        } catch (IOException e) {
            try { b.close(); } catch (IOException ignored) { }
            path.delete();
            Log.w(TAG, "Cannot bind " + path, e);
            return;
        }
        socketPath = path;
        bound = b;
        listener = ls;
        running = true;
        activeInstance = this;
        registerDeviceCallback();
        thread = new Thread(this::runLoop, "mic-link");
        thread.start();
    }

    void stop() {
        running = false;
        if (activeInstance == this) activeInstance = null;
        unregisterDeviceCallback();
        LocalSocket peer = activePeer;
        if (peer != null) {
            try { peer.close(); } catch (IOException ignored) { }
        }
        if (listener != null) {
            try { listener.close(); } catch (IOException ignored) { }
            listener = null;
        }
        if (bound != null) {
            try { bound.close(); } catch (IOException ignored) { }
            bound = null;
        }
        if (socketPath != null) {
            socketPath.delete();
            socketPath = null;
        }
        if (thread != null) thread.interrupt();
        synchronized (permLock) {
            permDone = true;
            permLock.notifyAll();
        }
    }

    void permissionResult(boolean granted) {
        synchronized (permLock) {
            permGranted = granted;
            permDone = true;
            permLock.notifyAll();
        }
    }

    private void registerDeviceCallback() {
        if (audioManager == null || deviceCallback != null) return;
        deviceCallback = new AudioDeviceCallback() {
            @Override
            public void onAudioDevicesAdded(AudioDeviceInfo[] added) {
                restartCapture = true;
            }

            @Override
            public void onAudioDevicesRemoved(AudioDeviceInfo[] removed) {
                restartCapture = true;
            }
        };
        try {
            audioManager.registerAudioDeviceCallback(
                    deviceCallback, new android.os.Handler(android.os.Looper.getMainLooper()));
        } catch (Throwable ignored) {
        }
    }

    private void unregisterDeviceCallback() {
        if (audioManager != null && deviceCallback != null) {
            try {
                audioManager.unregisterAudioDeviceCallback(deviceCallback);
            } catch (Throwable ignored) {
            }
            deviceCallback = null;
        }
    }

    private void runLoop() {
        LocalServerSocket ls = listener;
        while (running && ls != null) {
            try (LocalSocket peer = ls.accept()) {
                if (!running) break;
                int peerUid = peer.getPeerCredentials().getUid();
                if (!isPeerAuthorized(peerUid, android.os.Process.myUid())) {
                    Log.w(TAG, "Rejected unauthorized mic peer uid=" + peerUid);
                    continue;
                }
                activePeer = peer;
                try {
                    serve(peer);
                } finally {
                    if (activePeer == peer) activePeer = null;
                }
            } catch (IOException e) {
                if (running) Log.w(TAG, "Mic listener error", e);
            }
        }
    }

    private void serve(LocalSocket s) throws IOException {
        DataInputStream in = new DataInputStream(s.getInputStream());
        int magic = Integer.reverseBytes(in.readInt());
        int rate = Integer.reverseBytes(in.readInt());
        int channels = Integer.reverseBytes(in.readInt());
        int bits = Integer.reverseBytes(in.readInt());
        if (magic != MAGIC_START || rate <= 0 || channels != 1 || bits != 16) return;
        if (!ensureRecordPermission()) {
            // Keep the session open with silence until the guest closes /dev/idroid-mic
            // so denying permission does not re-prompt every 100 ms.
            waitForStop(s.getInputStream());
            return;
        }

        final boolean[] sessionOpen = {true};
        Thread stopWatcher = new Thread(() -> {
            byte[] b = new byte[4];
            try {
                InputStream is = s.getInputStream();
                while (sessionOpen[0] && running) {
                    int n = is.read(b);
                    if (n < 0) break;
                    if (n == 4) {
                        int val = (b[0] & 0xff) | ((b[1] & 0xff) << 8)
                                | ((b[2] & 0xff) << 16) | ((b[3] & 0xff) << 24);
                        if (val == MAGIC_STOP) break;
                    }
                }
            } catch (IOException ignored) {
            }
            sessionOpen[0] = false;
        }, "mic-stop");
        stopWatcher.setDaemon(true);
        stopWatcher.start();

        OutputStream out = s.getOutputStream();
        while (running && sessionOpen[0]) {
            restartCapture = false;
            filter.reload(activity);
            filter.resetState();
            AudioRecord rec = openAudioRecord(rate);
            if (rec == null) {
                try {
                    Thread.sleep(200);
                } catch (InterruptedException e) {
                    break;
                }
                continue;
            }
            try {
                AudioDeviceInfo pref = resolvePreferredDevice(activity, audioManager);
                if (pref != null) rec.setPreferredDevice(pref);
                rec.startRecording();
                if (rec.getRecordingState() != AudioRecord.RECORDSTATE_RECORDING) {
                    Log.w(TAG, "AudioRecord did not start recording; retrying");
                    try { Thread.sleep(200); } catch (InterruptedException ignored) { break; }
                    continue;
                }
                short[] pcm = new short[FRAME_SAMPLES];
                byte[] wire = new byte[FRAME_SAMPLES * 2];
                while (running && sessionOpen[0] && !restartCapture) {
                    int got = rec.read(pcm, 0, pcm.length);
                    if (got <= 0) {
                        if (got < 0) break;
                        continue;
                    }
                    filter.processInPlace(pcm, got);
                    for (int i = 0; i < got; i++) {
                        // DigitalMic input receives additional digital gain inside iOS; keep -18 dB headroom.
                        int v = pcm[i] >> 3;
                        wire[i * 2] = (byte) (v & 0xff);
                        wire[i * 2 + 1] = (byte) ((v >>> 8) & 0xff);
                    }
                    out.write(wire, 0, got * 2);
                }
                out.flush();
            } catch (IOException | IllegalStateException e) {
                sessionOpen[0] = false;
            } finally {
                try { rec.stop(); } catch (IllegalStateException ignored) { }
                rec.release();
            }
        }
        sessionOpen[0] = false;
    }

    private void waitForStop(InputStream is) {
        byte[] b = new byte[4];
        try {
            while (running) {
                int n = is.read(b);
                if (n < 0) break;
                if (n == 4) {
                    int val = (b[0] & 0xff) | ((b[1] & 0xff) << 8)
                            | ((b[2] & 0xff) << 16) | ((b[3] & 0xff) << 24);
                    if (val == MAGIC_STOP) break;
                }
            }
        } catch (IOException ignored) {
        }
    }

    private boolean ensureRecordPermission() {
        if (activity.checkSelfPermission(Manifest.permission.RECORD_AUDIO) == PackageManager.PERMISSION_GRANTED) {
            return true;
        }
        synchronized (permLock) {
            permDone = false;
            permGranted = false;
        }
        activity.runOnUiThread(() ->
                activity.requestPermissions(new String[]{Manifest.permission.RECORD_AUDIO}, REQUEST));
        synchronized (permLock) {
            while (!permDone && running) {
                try {
                    permLock.wait();
                } catch (InterruptedException e) {
                    return false;
                }
            }
            return permGranted;
        }
    }

    private AudioRecord openAudioRecord(int rate) {
        int chMask = AudioFormat.CHANNEL_IN_MONO;
        int enc = AudioFormat.ENCODING_PCM_16BIT;
        int minBuf = AudioRecord.getMinBufferSize(rate, chMask, enc);
        if (minBuf <= 0) minBuf = FRAME_SAMPLES * 4;
        int bufBytes = Math.max(minBuf, FRAME_SAMPLES * 8);

        boolean hasUnprocessed = false;
        if (audioManager != null) {
            try {
                String prop = audioManager.getProperty(AudioManager.PROPERTY_SUPPORT_AUDIO_SOURCE_UNPROCESSED);
                hasUnprocessed = "true".equalsIgnoreCase(prop);
            } catch (Throwable ignored) {
            }
        }
        int[] sources = hasUnprocessed
                ? new int[]{MediaRecorder.AudioSource.UNPROCESSED,
                            MediaRecorder.AudioSource.VOICE_RECOGNITION,
                            MediaRecorder.AudioSource.MIC}
                : new int[]{MediaRecorder.AudioSource.VOICE_RECOGNITION,
                            MediaRecorder.AudioSource.MIC};
        for (int src : sources) {
            try {
                AudioRecord rec = new AudioRecord(src, rate, chMask, enc, bufBytes);
                if (rec.getState() == AudioRecord.STATE_INITIALIZED) {
                    Log.i(TAG, "capture initialized: source=" + src + " rate=" + rate);
                    return rec;
                }
                rec.release();
            } catch (IllegalArgumentException | SecurityException e) {
                Log.w(TAG, "AudioRecord source " + src + " failed: " + e.getMessage());
            }
        }
        return null;
    }

    static String deviceIdentity(AudioDeviceInfo d) {
        String addr = "";
        if (Build.VERSION.SDK_INT >= 28) {
            try {
                String a = d.getAddress();
                if (a != null) addr = a;
            } catch (Throwable ignored) {
            }
        }
        CharSequence name = d.getProductName();
        return "dev:" + d.getType() + "|" + (name != null ? name.toString() : "") + "|" + addr;
    }

    static String deviceLabel(AudioDeviceInfo d) {
        CharSequence p = d.getProductName();
        String name = (p != null && p.length() > 0) ? p.toString() : "Microphone";
        String kind;
        switch (d.getType()) {
            case AudioDeviceInfo.TYPE_USB_DEVICE:
            case AudioDeviceInfo.TYPE_USB_HEADSET:
                kind = "USB";
                break;
            case AudioDeviceInfo.TYPE_BUILTIN_MIC:
                kind = "Built-in";
                break;
            case AudioDeviceInfo.TYPE_WIRED_HEADSET:
                kind = "Wired";
                break;
            case AudioDeviceInfo.TYPE_BLUETOOTH_SCO:
            case AudioDeviceInfo.TYPE_BLE_HEADSET:
                kind = "Bluetooth";
                break;
            default:
                kind = "Input";
                break;
        }
        return name + " (" + kind + ")";
    }

    static AudioDeviceInfo resolvePreferredDevice(Context c, AudioManager am) {
        if (am == null) return null;
        AudioDeviceInfo[] inputs = am.getDevices(AudioManager.GET_DEVICES_INPUTS);
        if (inputs == null || inputs.length == 0) return null;
        String pref = MicCalibration.micPref(c);
        if (pref.startsWith("dev:")) {
            for (AudioDeviceInfo d : inputs) {
                if (pref.equals(deviceIdentity(d))) return d;
            }
            // Fall back to matching type + productName without address if USB port changed.
            String[] parts = pref.substring(4).split("\\|", -1);
            if (parts.length >= 2) {
                for (AudioDeviceInfo d : inputs) {
                    CharSequence n = d.getProductName();
                    if (String.valueOf(d.getType()).equals(parts[0]) &&
                            n != null && n.toString().equals(parts[1])) {
                        return d;
                    }
                }
            }
        }
        if (MicCalibration.MIC_BUILTIN.equals(pref)) {
            for (AudioDeviceInfo d : inputs) {
                if (d.getType() == AudioDeviceInfo.TYPE_BUILTIN_MIC) return d;
            }
        }
        // Default: Auto (Prefer USB).
        for (AudioDeviceInfo d : inputs) {
            int t = d.getType();
            if (t == AudioDeviceInfo.TYPE_USB_DEVICE || t == AudioDeviceInfo.TYPE_USB_HEADSET) return d;
        }
        for (AudioDeviceInfo d : inputs) {
            if (d.getType() == AudioDeviceInfo.TYPE_BUILTIN_MIC) return d;
        }
        return inputs[0];
    }
}
