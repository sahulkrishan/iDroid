// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.bluetooth.BluetoothAdapter;
import android.bluetooth.BluetoothDevice;
import android.bluetooth.BluetoothProfile;
import android.bluetooth.EncryptionStatus;
import android.content.Context;
import android.media.AudioAttributes;
import android.media.AudioDeviceInfo;
import android.media.AudioFormat;
import android.media.AudioManager;
import android.media.AudioTrack;
import android.net.LocalSocket;
import android.os.SystemClock;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.system.StructPollfd;

import java.io.FileDescriptor;
import java.io.IOException;
import java.util.Arrays;
import java.util.List;
import java.util.Locale;

/** Foreground guest media on one connected Android A2DP output (API 37+). */
final class BluetoothOutput implements BluetoothSink.Output, Runnable {
    private static final AudioAttributes MEDIA = new AudioAttributes.Builder()
            .setUsage(AudioAttributes.USAGE_MEDIA)
            .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC).build();

    private final Context context;
    private final BluetoothDevice device;
    private final LocalSocket socket;
    private final FileDescriptor fd;
    private final int generation;
    private volatile boolean stopped;
    private AudioTrack track;

    BluetoothOutput(Context context, BluetoothDevice device, LocalSocket socket) {
        this.context = context.getApplicationContext();
        this.device = device;
        this.socket = socket;
        fd = socket.getFileDescriptor();
        generation = Kernel.generation();
    }

    private static boolean matches(AudioDeviceInfo port, BluetoothDevice device) {
        return port != null && port.getType() == AudioDeviceInfo.TYPE_BLUETOOTH_A2DP
                && device.getAddress().equalsIgnoreCase(port.getAddress());
    }

    // Before a player exists, getAudioDevicesForAttributes can predict
    // the speaker even with a connected A2DP port. Inspect the actual
    // output ports and reject multiple sinks or redacted addresses.
    private static AudioDeviceInfo port(Context context) {
        AudioManager manager = context.getSystemService(AudioManager.class);
        if (manager == null) return null;
        AudioDeviceInfo result = null;
        for (AudioDeviceInfo info : manager.getDevices(AudioManager.GET_DEVICES_OUTPUTS)) {
            if (info.getType() != AudioDeviceInfo.TYPE_BLUETOOTH_A2DP) continue;
            if (result != null) return null;
            result = info;
        }
        return result;
    }

    static BluetoothDevice active(Context context, BluetoothAdapter adapter) {
        AudioDeviceInfo info = port(context);
        if (info == null) return null;
        String address = info.getAddress().toUpperCase(Locale.ROOT);
        if (!BluetoothAdapter.checkBluetoothAddress(address)) return null;
        BluetoothDevice device = adapter.getRemoteDevice(address);
        return keySize(context, device) != 0 ? device : null;
    }

    // A bond by itself is not an audio connection. Do not change the host's
    // active device, connect a profile, or accept an ambiguous media route.
    static int keySize(Context context, BluetoothDevice device) {
        BluetoothAdapter adapter = BluetoothLink.adapter(context);
        if (adapter == null || adapter.getProfileConnectionState(BluetoothProfile.A2DP)
                != BluetoothProfile.STATE_CONNECTED || !matches(port(context), device)
                || device.getBondStatus(BluetoothDevice.TRANSPORT_BREDR) == null) return 0;
        EncryptionStatus status = device.getEncryptionStatus(BluetoothDevice.TRANSPORT_BREDR);
        int bytes = status == null ? 0 : status.getKeySize();
        return bytes >= 7 && bytes <= 16 ? bytes : 0;
    }

    @Override public void run() {
        try (LocalSocket owned = socket) {
            StructPollfd p = new StructPollfd();
            p.fd = fd;
            p.events = (short) OsConstants.POLLIN;
            StructPollfd[] fds = {p};
            BluetoothSink sink = new BluetoothSink(this);
            byte[] data = new byte[BluetoothSink.MTU + 5];
            long checkAt = 0;
            while (!stopped && generation == Kernel.generation()) {
                long now = SystemClock.elapsedRealtime();
                if (now >= checkAt) {
                    if (keySize(context, device) == 0) break;
                    checkAt = now + 250;
                }
                if (Os.poll(fds, 250) == 0) continue;
                if (p.revents != OsConstants.POLLIN) break;
                int n = Os.read(fd, data, 0, data.length);
                if (n <= 0 || n == data.length || stopped) break;
                sink.receive(Arrays.copyOf(data, n));
            }
        } catch (ErrnoException | IOException | RuntimeException ignored) {
            // Peer closed, invalid packet or lost permission. Drop the guest link.
        } finally {
            stop();
        }
    }

    @Override public void send(byte[] pdu) throws IOException {
        try {
            if (stopped || Os.write(fd, pdu, 0, pdu.length) != pdu.length) throw new IOException();
        } catch (ErrnoException e) {
            throw new IOException(e);
        }
    }

    @Override public void play(int rate, short[] samples, int count) throws IOException {
        AudioTrack player;
        synchronized (this) {
            if (stopped) throw new IOException();
            if (track == null) {
                AudioDeviceInfo target = port(context);
                if (!matches(target, device)) throw new IOException();
                track = new AudioTrack.Builder()
                        .setAudioAttributes(MEDIA)
                        .setAudioFormat(new AudioFormat.Builder()
                                .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
                                .setChannelMask(AudioFormat.CHANNEL_OUT_STEREO)
                                .setSampleRate(rate).build())
                        .setTransferMode(AudioTrack.MODE_STREAM).build();
                if (!track.setPreferredDevice(target)) throw new IOException();
                track.play();
            }
            player = track;
        }
        // The preferred device is only a hint. Verify the actual routes
        // for every batch, including after the track has started playing.
        List<AudioDeviceInfo> routes = player.getRoutedDevices();
        if (routes.size() != 1 || !matches(routes.get(0), device) || stopped
                || player.write(samples, 0, count) != count) throw new IOException();
    }

    @Override public synchronized void pause() {
        AudioTrack player = track;
        track = null;
        if (player != null) {
            try {
                player.pause();
                player.flush();
            } finally {
                player.release();
            }
        }
    }

    synchronized void stop() {
        stopped = true;
        pause();
    }
}
