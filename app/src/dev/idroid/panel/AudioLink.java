// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.media.AudioAttributes;
import android.media.AudioDeviceInfo;
import android.media.AudioFormat;
import android.media.AudioTimestamp;
import android.media.AudioTrack;
import android.os.Build;
import android.os.Process;
import android.util.Log;

import java.io.DataInputStream;
import java.io.File;
import java.io.IOException;
import java.net.SocketTimeoutException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/**
 * The client end of ikernel's audio link (kernel/hostlink.h): what the phone's speaker
 * plays, played on this device. The link is up once the phone's audio server is, and sends
 * samples only while something plays there. Reconnects for as long as it runs.
 *
 * The AudioTrack is stopped while silent so AudioFlinger does not starve
 * and accumulate idle underruns, uses low-latency mode with a compact jitter buffer, and
 * publishes its live output latency so HapticLink can align concurrent haptics with the
 * acoustic output.
 */
final class AudioLink {
    private static final String TAG = "iDroidAudio";
    private static final int FORMAT = 0x55414449;  // 'IDAU'
    /** Silence after the last received PCM chunk before stopping the track to avoid underruns. */
    private static final int IDLE_MS = 50;
    /** Target jitter cushion ahead of the playback head: absorbs a 21.3 ms guest IO cycle. */
    private static final int TARGET_MS = 25;
    /** Requested track capacity, subject to Android's minimum. */
    private static final int BUFFER_MS = 60;
    /** Discard oldest queued stream frames if total lag exceeds this threshold. */
    private static final int MAX_LAG_MS = 120;
    /** Upper bound on reported audio-to-haptic sync delay. */
    private static final int MAX_SYNC_MS = 250;
    /** Conservative initial HAL output latency estimate until AudioTrack.getTimestamp locks in. */
    private static final int DEFAULT_HAL_MS = 25;

    private volatile boolean running = true;
    private boolean started;
    private File path;
    private volatile HostSocket socket;
    private Thread thread;
    private android.content.Context app;
    private volatile int latencyMs;

    /**
     * Current end-to-end speaker output latency in milliseconds while audio is actively playing,
     * or 0 while silent. Used by HapticLink to keep concurrent haptics aligned with sound.
     */
    int outputLatencyMs() {
        return latencyMs;
    }

    private AudioDeviceInfo headset;
    private AudioTrack active;

    // Both input and audio device callbacks can be first on plug or unplug.
    // Hold the same lock when detaching a track, so callbacks never race release().
    void devicesChanged(Context context) {
        if (!running) return;
        AudioDeviceInfo device = GamepadAudio.headset(context);
        synchronized (this) {
            if (!running) return;
            headset = device;
            if (active != null) route();
        }
    }

    private void route() {
        AudioDeviceInfo previous = active.getPreferredDevice();
        if (previous != null) {
            if (headset != null && previous.getId() == headset.getId()) return;
            if (!prefer(null)) {
                // A stale preference that cannot be cleared must not survive
                // unplug. Reconnect with a fresh track, as for a failed write.
                try { socket.close(); } catch (IOException ignored) { }
                return;
            }
        }
        // A disappearing or unsupported sink can reject the request. Leave the
        // default in effect in that case. Never change Android's global route.
        if (headset != null) prefer(headset);
    }

    private boolean prefer(AudioDeviceInfo device) {
        try {
            return active.setPreferredDevice(device);
        } catch (SecurityException | IllegalArgumentException | IllegalStateException | UnsupportedOperationException e) {
            return false;
        }
    }

    /** Whether the user opted in to system audio effects (normal mixer) for guest audio. */
    private boolean systemAudioEffects() {
        return app != null && Device.current(app) == Device.PHONE
                && app.getSharedPreferences("panel", 0)
                .getBoolean(MainActivity.AUDIO_EFFECTS, false);
    }

    /** The socket a system serves the speaker on, beside the device's root (--audio-socket). */
    static File socketPath(android.content.Context c) {
        return new File(Kernel.home(c), "audio.sock");
    }

    synchronized void start(android.content.Context app, File path) {
        if (!running || started || path == null) return;
        this.app = app == null ? null : app.getApplicationContext();
        this.path = path;
        started = true;
        thread = new Thread(this::run, "audio-link");
        thread.start();
    }

    void stop() {
        HostSocket s;
        Thread t;
        synchronized (this) {
            running = false;
            s = socket;
            t = thread;
        }
        latencyMs = 0;
        if (s != null) {
            try { s.close(); } catch (IOException ignored) { }
        }
        if (t != null) t.interrupt();
    }

    private static void raiseAudioPriority() {
        try {
            Process.setThreadPriority(Process.THREAD_PRIORITY_URGENT_AUDIO);
        } catch (SecurityException | IllegalArgumentException e) {
            try {
                Process.setThreadPriority(Process.THREAD_PRIORITY_AUDIO);
            } catch (SecurityException | IllegalArgumentException ignored) {
            }
        }
    }

    private void run() {
        raiseAudioPriority();
        byte[] header = new byte[16];
        AudioTimestamp ts = new AudioTimestamp();
        int attempt = 0;
        while (running) {
            AudioTrack track = null;
            try (HostSocket s = HostSocket.connect(path)) {
                synchronized (this) {
                    if (!running) break;
                    socket = s;
                }
                DataInputStream in = new DataInputStream(s.getInputStream());
                in.readFully(header);
                ByteBuffer h = ByteBuffer.wrap(header).order(ByteOrder.LITTLE_ENDIAN);
                int magic = h.getInt(), rate = h.getInt(), channels = h.getInt(), bits = h.getInt();
                if (magic != FORMAT || bits != 16 || channels < 1 || channels > 2 || rate < 8000 || rate > 192000)
                    throw new IOException("unexpected format");
                int frame = channels * 2;
                int mask = channels == 1 ? AudioFormat.CHANNEL_OUT_MONO : AudioFormat.CHANNEL_OUT_STEREO;
                int minBytes = AudioTrack.getMinBufferSize(rate, mask, AudioFormat.ENCODING_PCM_16BIT);
                if (minBytes <= 0) throw new IOException("AudioTrack.getMinBufferSize: " + minBytes);
                int bufBytes = Math.max(minBytes, rate * BUFFER_MS / 1000 * frame);
                bufBytes += (frame - bufBytes % frame) % frame;
                // Opt-in: normal mixer keeps OEM/system effects (Dolby, spatial audio)
                // applied to this track, as on v0.7.1. Default stays low latency so the
                // haptic-sync timing introduced in #1568/#741 is unchanged.
                AudioTrack.Builder builder = new AudioTrack.Builder()
                        .setAudioAttributes(new AudioAttributes.Builder()
                                .setUsage(AudioAttributes.USAGE_MEDIA)
                                .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC).build())
                        .setAudioFormat(new AudioFormat.Builder()
                                .setSampleRate(rate).setChannelMask(mask)
                                .setEncoding(AudioFormat.ENCODING_PCM_16BIT).build())
                        .setBufferSizeInBytes(bufBytes)
                        .setTransferMode(AudioTrack.MODE_STREAM);
                if (!systemAudioEffects()) {
                    builder.setPerformanceMode(AudioTrack.PERFORMANCE_MODE_LOW_LATENCY);
                }
                track = builder.build();
                synchronized (this) {
                    if (!running) break;
                    active = track;
                    route();
                }
                int bufFrames = Math.max(1, track.getBufferSizeInFrames());
                int target = Math.min(rate * TARGET_MS / 1000, Math.max(1, bufFrames / 2));
                // Start as soon as the cushion is queued. A short alert may never fill the
                // whole track, which is the default start threshold on streaming tracks.
                if (Build.VERSION.SDK_INT >= 31) track.setStartThresholdInFrames(target);
                // Reset retry backoff only after format validation and AudioTrack init succeed.
                attempt = 0;
                int maxLagBytes = Math.max(bufBytes, rate * MAX_LAG_MS / 1000 * frame);
                int keepBytes = (target + rate * 15 / 1000) * frame;
                byte[] buf = new byte[Math.max(frame, rate / 100 * frame)];  // up to 10 ms per read
                byte[] cushion = new byte[target * frame];
                int carry = 0;
                float level = 0;
                long written = 0;
                long played = 0;
                int lastHead = 0;
                int playing = rate;
                boolean rateAdjustable = true;
                boolean trackActive = false;
                long drainDeadline = 0;
                int halLatencyMs = DEFAULT_HAL_MS;
                while (running) {
                    if (trackActive && carry == 0) {
                        int avail = in.available();
                        int head = track.getPlaybackHeadPosition();
                        int delta = head - lastHead;
                        if (delta > 0) {
                            played += delta;
                            lastHead = head;
                        }
                        long aheadFrames = written - played;
                        long totalLagBytes = Math.max(0L, aheadFrames) * frame + avail;
                        if (totalLagBytes > maxLagBytes && avail >= frame) {
                            long skip = Math.min(avail, totalLagBytes - keepBytes);
                            skip -= skip % frame;
                            while (skip > 0) {
                                int drop = (int) Math.min(skip, buf.length);
                                in.readFully(buf, 0, drop);
                                skip -= drop;
                            }
                        }
                    }
                    int n;
                    try {
                        n = in.read(buf, carry, buf.length - carry);
                    } catch (SocketTimeoutException e) {
                        n = 0;
                    }
                    // A clean speaker close can follow the final PCM write immediately.
                    // Drain on EOF too, before release discards the queued frames.
                    if (n <= 0) {
                        if (trackActive && running) {
                            // Older releases wait for a full buffer before starting. Finish
                            // priming short clips with silence so their first frames play.
                            if (Build.VERSION.SDK_INT < 31 && written < bufFrames) {
                                while (written < bufFrames) {
                                    int pad = (int) Math.min(target, bufFrames - written);
                                    writeFully(track, cushion, pad * frame);
                                    written += pad;
                                }
                            }
                            // Keep the track running until the tail has played. A new burst
                            // during this wait appends to the same stream. Bound the wait
                            // in case a route change stalls the playback head.
                            long now = android.os.SystemClock.uptimeMillis();
                            if (drainDeadline == 0) drainDeadline = now + MAX_SYNC_MS;
                            int delta = track.getPlaybackHeadPosition() - lastHead;
                            long remaining = written - played - Math.max(0, delta);
                            if (remaining > 0 && now < drainDeadline) {
                                int waitMs = (int) Math.min(IDLE_MS, (remaining * 1000 + rate - 1) / rate);
                                if (n < 0) {
                                    // EOF reads return immediately. Wait for the head instead.
                                    try {
                                        Thread.sleep(waitMs);
                                    } catch (InterruptedException stop) {
                                        return;
                                    }
                                } else {
                                    s.setSoTimeout(waitMs);
                                }
                                continue;
                            }
                            track.stop();
                            if (rateAdjustable && playing != rate) {
                                track.setPlaybackRate(rate);
                                playing = rate;
                            }
                            trackActive = false;
                            latencyMs = 0;
                            written = 0;
                            played = 0;
                            s.setSoTimeout(0);
                        }
                        if (n < 0) break;
                        continue;
                    }
                    if (drainDeadline != 0) {
                        drainDeadline = 0;
                        if (trackActive) s.setSoTimeout(IDLE_MS);
                    }
                    int total = carry + n;
                    int usable = total - (total % frame);
                    int rem = total - usable;
                    if (usable == 0) {
                        carry = rem;
                        continue;
                    }
                    if (!trackActive) {
                        lastHead = track.getPlaybackHeadPosition();
                        written = 0;
                        played = 0;
                        // Prime <= half the track buffer before play() so start never blocks
                        // and AudioFlinger sees data on its first mixer cycle (zero startup underrun).
                        int cw = writeFully(track, cushion, cushion.length);
                        written += cw / frame;
                        latencyMs = clampSyncMs(halLatencyMs + target * 1000 / rate);
                        track.play();
                        trackActive = true;
                        int w = writeFully(track, buf, usable);
                        written += w / frame;
                        level = target;
                        latencyMs = clampSyncMs(halLatencyMs + (int) (written * 1000L / rate));
                        s.setSoTimeout(IDLE_MS);
                    } else {
                        int head = track.getPlaybackHeadPosition();
                        int delta = head - lastHead;
                        if (delta > 0) {
                            played += delta;
                            lastHead = head;
                        }
                        long ahead = written - played;
                        if (ahead <= 0) {
                            // Underrun after a host stall: re-prime a short jitter cushion.
                            int cw = writeFully(track, cushion, cushion.length);
                            written += cw / frame;
                            ahead = cw / frame;
                            level = target;
                        }
                        // Clock drift compensation when AudioTrack allows playback-rate adjustment.
                        // FastMixer tracks run at fixed native rate and reject setPlaybackRate().
                        if (rateAdjustable) {
                            level += (ahead - level) / 50f;
                            float off = Math.max(-1f, Math.min(1f, (level - target) / target));
                            int now = rate + Math.round(off * 10) * rate / 2000;
                            if (now != playing) {
                                if (track.setPlaybackRate(now) == AudioTrack.SUCCESS) {
                                    playing = now;
                                } else {
                                    rateAdjustable = false;
                                    playing = rate;
                                }
                            }
                        }
                        int w = writeFully(track, buf, usable);
                        written += w / frame;
                        long queuedFrames = Math.max(0L, written - played);
                        int queuedMs = (int) (queuedFrames * 1000L / rate);
                        int measured = measureLatencyMs(track, ts, written, rate, queuedMs);
                        if (measured >= 0) {
                            halLatencyMs = Math.max(0, Math.min(MAX_SYNC_MS, measured - queuedMs));
                            latencyMs = clampSyncMs(measured);
                        } else {
                            latencyMs = clampSyncMs(halLatencyMs + queuedMs);
                        }
                    }
                    if (rem > 0) System.arraycopy(buf, usable, buf, 0, rem);
                    carry = rem;
                }
            } catch (IOException | RuntimeException e) {
                if (running) Log.d(TAG, "audio link reconnect", e);
            } finally {
                latencyMs = 0;
                synchronized (this) {
                    socket = null;
                    active = null;
                }
                if (track != null) track.release();
            }
            try {
                Thread.sleep(BootWait.retryDelayMs(attempt++, 500));
            } catch (InterruptedException e) {
                return;
            }
        }
    }

    private static int writeFully(AudioTrack track, byte[] samples, int length) throws IOException {
        int offset = 0;
        while (offset < length) {
            int n = track.write(samples, offset, length - offset);
            if (n <= 0) throw new IOException("AudioTrack write: " + n);
            offset += n;
        }
        return offset;
    }

    /**
     * Computes how long until the frame at `written` leaves the speaker, using AudioTrack's
     * presentation timestamp. Returns -1 when no valid timestamp is available yet.
     */
    private static int measureLatencyMs(AudioTrack track, AudioTimestamp ts, long written, int rate, int queuedMs) {
        if (!track.getTimestamp(ts)) return -1;
        if (ts.framePosition < 0 || ts.framePosition > written) return -1;
        long nowNs = System.nanoTime();
        long presentNs = ts.nanoTime + (written - ts.framePosition) * 1_000_000_000L / rate;
        long delayMs = (presentNs - nowNs) / 1_000_000L;
        if (delayMs < queuedMs - 20 || delayMs > MAX_SYNC_MS * 2L) return -1;
        return (int) Math.max(0L, delayMs);
    }

    private static int clampSyncMs(int ms) {
        return Math.max(0, Math.min(MAX_SYNC_MS, ms));
    }
}
