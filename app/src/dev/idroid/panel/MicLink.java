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
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.system.StructPollfd;
import android.system.StructStat;
import android.util.Log;
import java.io.File;
import java.io.FileDescriptor;
import java.io.IOException;

final class MicLink {
    private static final String KEY = "guestMicrophone";
    static final int REQUEST = 396;
    private static final String PCM = "mic-pcm.fifo";
    private static final String DEMAND = "mic-demand.fifo";
    private static volatile MicLink activeInstance;
    private final MainActivity panel;
    private final AudioManager audioManager;
    private final MicCalibrationFilter filter = new MicCalibrationFilter();
    private volatile Thread worker;
    private volatile boolean configDirty;
    private AudioDeviceCallback deviceCallback;
    private final Object gate = new Object();
    private FileDescriptor wakeWriter;  // guarded by gate

    static boolean optedIn(Context c) {
        return c.getSharedPreferences("panel", 0).getBoolean(KEY, false);
    }

    static boolean enabled(Context c) {
        return optedIn(c) &&
                c.checkSelfPermission(Manifest.permission.RECORD_AUDIO) == PackageManager.PERMISSION_GRANTED;
    }

    static void toggle(Activity a, boolean on) {
        if (on && a.checkSelfPermission(Manifest.permission.RECORD_AUDIO) != PackageManager.PERMISSION_GRANTED) {
            a.requestPermissions(new String[]{Manifest.permission.RECORD_AUDIO}, REQUEST);
            return;
        }
        a.getSharedPreferences("panel", 0).edit().putBoolean(KEY, on).apply();
    }

    MicLink(MainActivity panel) {
        this.panel = panel;
        this.audioManager = (AudioManager) panel.getSystemService(Context.AUDIO_SERVICE);
        filter.reload(panel);
    }

    static void reloadConfig(Context c) {
        MicLink inst = activeInstance;
        if (inst != null) {
            inst.filter.reload(c);
            inst.configDirty = true;
        }
    }

    private void registerDeviceCallback() {
        if (audioManager == null || deviceCallback != null) return;
        deviceCallback = new AudioDeviceCallback() {
            @Override
            public void onAudioDevicesAdded(AudioDeviceInfo[] added) {
                configDirty = true;
            }

            @Override
            public void onAudioDevicesRemoved(AudioDeviceInfo[] removed) {
                configDirty = true;
            }
        };
        try {
            audioManager.registerAudioDeviceCallback(deviceCallback, new Handler(Looper.getMainLooper()));
        } catch (Throwable ignored) {}
    }

    private void unregisterDeviceCallback() {
        if (audioManager != null && deviceCallback != null) {
            try { audioManager.unregisterAudioDeviceCallback(deviceCallback); }
            catch (Throwable ignored) {}
            deviceCallback = null;
        }
    }

    // 只有冷启动能增加输入设备。重连时只检查现有通道，不给运行中的系统补建。
    static void prepare(Context c, File home) {
        if (!enabled(c)) {
            removePipes(home);
            return;
        }
        for (String name : new String[]{PCM, DEMAND}) {
            try {
                Os.mkfifo(new File(home, name).getPath(), 0600);
            } catch (ErrnoException e) {
                if (e.errno != OsConstants.EEXIST) {
                    Log.w("MicLink", "FIFO unavailable", e);
                    removePipes(home);
                    return;
                }
            }
        }
        if (!prepared(home)) removePipes(home);
    }

    private static void removePipes(File home) {
        for (String name : new String[]{PCM, DEMAND}) {
            String path = new File(home, name).getPath();
            try {
                StructStat st = Os.lstat(path);
                if (OsConstants.S_ISFIFO(st.st_mode) && st.st_uid == Os.getuid()) Os.remove(path);
            } catch (ErrnoException e) {
                if (e.errno != OsConstants.ENOENT) Log.w("MicLink", "Cannot remove microphone FIFO", e);
            }
        }
    }

    private static boolean privatePipe(StructStat st) {
        return OsConstants.S_ISFIFO(st.st_mode) && st.st_uid == Os.getuid() &&
                st.st_nlink == 1 && (st.st_mode & 07777) == 0600;
    }

    private static boolean prepared(File home) {
        try {
            return privatePipe(Os.lstat(new File(home, PCM).getPath())) &&
                    privatePipe(Os.lstat(new File(home, DEMAND).getPath()));
        } catch (ErrnoException e) {
            return false;
        }
    }

    static boolean available(Context c) {
        if (Device.current(c) != Device.PHONE) return false;
        if (!enabled(c)) {
            removePipes(c.getFilesDir());
            return false;
        }
        return prepared(c.getFilesDir());
    }

    void focus(boolean focused) {
        synchronized (gate) {
            if (!focused || !enabled(panel) || Device.current(panel) != Device.PHONE) {
                Thread old = worker;
                worker = null;
                if (old != null) old.interrupt();
                // interrupt 不能保证唤醒 native poll。关闭写端让读端收到 POLLHUP。
                close(wakeWriter);
                wakeWriter = null;
            } else if (worker == null) {
                worker = new Thread(this::serve, "mic-link");
                worker.start();
            }
        }
    }

    private static void close(FileDescriptor fd) {
        if (fd != null) try { Os.close(fd); } catch (ErrnoException ignored) {}
    }

    private FileDescriptor pipe(String name) throws Exception {
        // 宿主侧不进入客体文件系统。保持读写端以便在音频服务重启时继续等待。
        File file = new File(panel.getFilesDir(), name);
        FileDescriptor fd = Os.open(file.getPath(), OsConstants.O_RDWR | OsConstants.O_CLOEXEC |
                OsConstants.O_NOFOLLOW | OsConstants.O_NONBLOCK, 0);
        try {
            if (!privatePipe(Os.fstat(fd)))
                throw new IOException("Expected private microphone pipe");
            return fd;
        } catch (Exception e) {
            close(fd);
            throw e;
        }
    }

    private static StructPollfd readable(FileDescriptor fd) {
        StructPollfd p = new StructPollfd();
        p.fd = fd;
        p.events = (short) OsConstants.POLLIN;
        return p;
    }

    private static int read(FileDescriptor fd, byte[] demand) throws Exception {
        try { return Os.read(fd, demand, 0, demand.length); }
        catch (ErrnoException e) {
            if (e.errno != OsConstants.EAGAIN) throw e;
            return 0;
        }
    }

    // 只有前台窗口读请求，录音设备随客体的输入周期启停。
    private synchronized void serve() {
        Thread current = Thread.currentThread();
        try {
            while (worker == current) {
                try {
                    serveDemand();
                    return;
                } catch (InterruptedException e) {
                    break;
                } catch (Exception e) {
                    if (worker != current || !available(panel)) break;
                    Log.w("MicLink", "Input unavailable, waiting for fresh demand: "
                            + e.getClass().getSimpleName());
                }
                try { Thread.sleep(1000); } catch (InterruptedException e) { break; }
            }
        } finally {
            synchronized (gate) {
                if (worker == current) worker = null;
            }
        }
    }

    private void serveDemand() throws Exception {
        FileDescriptor demand = null, pcm = null;
        AudioRecord recorder = null;
        FileDescriptor[] wake;
        synchronized (gate) {
            if (worker != Thread.currentThread()) return;
            wake = Os.pipe();
            wakeWriter = wake[1];
        }
        activeInstance = this;
        registerDeviceCallback();
        try {
            demand = pipe(DEMAND);
            StructPollfd[] wait = {readable(demand), readable(wake[0])};
            byte[] requests = new byte[65536];
            read(demand, requests); // 丢弃切到后台期间积累的请求。
            short[] samples = new short[480];
            int lead = samples.length * 4;
            byte[] data = new byte[lead * 2];
            int fade = 0;
            long last = 0, nextCheck = 0;
            while (worker == Thread.currentThread()) {
                if (last == 0) {
                    // 空闲时只等待请求或失焦。
                    Os.poll(wait, -1);
                    if (worker != Thread.currentThread() || wait[1].revents != 0) return;
                    if ((wait[0].revents & OsConstants.POLLIN) == 0) throw new IOException("Mic poll failed");
                }
                long now = SystemClock.elapsedRealtime();
                if (read(demand, requests) > 0) last = now;
                if (configDirty && recorder != null) {
                    recorder.release();
                    recorder = null;
                    configDirty = false;
                }
                if (last == 0 || now - last > 200) {
                    last = 0;
                    if (recorder != null) {
                        recorder.release();
                        recorder = null;
                        Os.close(pcm);
                        pcm = null;
                    }
                    continue;
                }
                if (recorder == null) {
                    if (!enabled(panel)) return;
                    if (pcm == null) {
                        pcm = pipe(PCM);
                        // 上一段录音结束时宿主可能已多送了几帧，不能带入下一段。
                        read(pcm, requests);
                        fade = 0;
                    }
                    configDirty = false;
                    filter.reload(panel);
                    filter.resetState();
                    int min = AudioRecord.getMinBufferSize(48000, AudioFormat.CHANNEL_IN_MONO,
                            AudioFormat.ENCODING_PCM_16BIT);
                    recorder = openAudioRecord(48000, min);
                    if (recorder == null) {
                        Thread.sleep(200);
                        continue;
                    }
                    AudioDeviceInfo pref = resolvePreferredDevice(panel, audioManager);
                    if (pref != null) recorder.setPreferredDevice(pref);
                    if (worker != Thread.currentThread() || !enabled(panel)) return;
                    nextCheck = SystemClock.elapsedRealtime() + 100;
                    recorder.startRecording();
                    if (recorder.getRecordingState() != AudioRecord.RECORDSTATE_RECORDING)
                        throw new IOException("AudioRecord did not start");
                }
                // 设备暂时没有数据时也要响应失焦和客体停止录音，不能阻塞在 read。
                int n = recorder.read(samples, 0, samples.length, AudioRecord.READ_NON_BLOCKING);
                if (worker != Thread.currentThread()) return;
                // 失焦由 focus 立即处理。录音期间定期复核系统授权，避免逐帧查询。
                now = SystemClock.elapsedRealtime();
                if (now >= nextCheck) {
                    if (!enabled(panel)) return;
                    nextCheck = now + 100;
                }
                if (n < 0) throw new IOException("AudioRecord read failed: " + n);
                if (n == 0) {
                    Thread.sleep(5);
                    continue;
                }
                filter.processInPlace(samples, n);
                // 首批有效数据与 10 ms 静音一起写入，避免设备预热时提前耗尽缓冲。
                // 前 48 帧淡入。前半段始终留空，后半段只写本次采集到的帧。
                for (int i = 0; i < n; i++) {
                    // 数字麦克风输入会再经过客体的增益处理，预留余量。
                    int v = samples[i] / 8;
                    if (fade + i < 48) v = v * (fade + i) / 48;
                    int offset = lead + 4 * i;
                    data[offset] = data[offset + 2] = (byte)v;
                    data[offset + 1] = data[offset + 3] = (byte)(v >> 8);
                }
                // 只把最后一次非阻塞写入与失焦串行化，录音设备的启停不能阻塞 UI。
                synchronized (gate) {
                    if (worker != Thread.currentThread()) return;
                    try {
                        int prefix = fade == 0 ? lead : 0;
                        Os.write(pcm, data, lead - prefix, prefix + n * 4);
                        fade = Math.min(48, fade + n);
                    }
                    catch (ErrnoException e) { if (e.errno != OsConstants.EAGAIN) throw e; }
                }
            }
        } finally {
            if (activeInstance == this) activeInstance = null;
            unregisterDeviceCallback();
            synchronized (gate) {
                // 失焦时写端可能已经关闭。
                close(wakeWriter);
                wakeWriter = null;
            }
            close(wake[0]);
            close(pcm);
            close(demand);
            if (recorder != null) recorder.release();
        }
    }

    private AudioRecord openAudioRecord(int rate, int min) {
        int chMask = AudioFormat.CHANNEL_IN_MONO;
        int enc = AudioFormat.ENCODING_PCM_16BIT;
        int bufBytes = Math.max(min, 7680);
        boolean hasUnprocessed = false;
        if (audioManager != null) {
            try {
                String prop = audioManager.getProperty(AudioManager.PROPERTY_SUPPORT_AUDIO_SOURCE_UNPROCESSED);
                hasUnprocessed = "true".equalsIgnoreCase(prop);
            } catch (Throwable ignored) {}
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
                if (rec.getState() == AudioRecord.STATE_INITIALIZED) return rec;
                rec.release();
            } catch (IllegalArgumentException | SecurityException e) {
                Log.w("MicLink", "AudioRecord source " + src + " failed: " + e.getMessage());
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
            } catch (Throwable ignored) {}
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
