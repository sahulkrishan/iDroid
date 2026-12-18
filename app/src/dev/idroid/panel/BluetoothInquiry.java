// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.Manifest;
import android.bluetooth.BluetoothAdapter;
import android.bluetooth.BluetoothClass;
import android.bluetooth.BluetoothDevice;
import android.bluetooth.BluetoothManager;
import android.bluetooth.BluetoothProfile;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.net.MacAddress;
import android.os.Build;
import android.os.SystemClock;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.system.StructPollfd;

import java.io.FileDescriptor;
import java.io.IOException;
import java.util.HashMap;
import java.util.Map;

/** A single foreground BR/EDR inquiry, scoped to the guest's open socket. */
final class BluetoothInquiry extends BroadcastReceiver {
    private final FileDescriptor fd;
    private final BluetoothDiscovery.AudioPeers<BluetoothDevice> audio;
    private final Map<BluetoothDevice, Integer> found = new HashMap<>();
    private volatile boolean started, stopped, finished;

    private BluetoothInquiry(FileDescriptor fd, BluetoothDiscovery.AudioPeers<BluetoothDevice> audio) {
        this.fd = fd;
        this.audio = audio;
    }

    // Discovery occupies the shared radio. Leave an existing discovery and
    // active links alone. Never return the adapter's list of bonds.
    static boolean idle(Context context, BluetoothAdapter adapter) {
        if (!adapter.isEnabled()
                || adapter.getProfileConnectionState(BluetoothProfile.A2DP) != BluetoothProfile.STATE_DISCONNECTED
                || adapter.getProfileConnectionState(BluetoothProfile.HEADSET) != BluetoothProfile.STATE_DISCONNECTED)
            return false;
        BluetoothManager manager = context.getSystemService(BluetoothManager.class);
        if (manager == null || !manager.getConnectedDevices(BluetoothProfile.GATT).isEmpty()
                || !manager.getConnectedDevices(BluetoothProfile.GATT_SERVER).isEmpty()) return false;
        if (Build.VERSION.SDK_INT >= 37) {
            for (BluetoothDevice device : adapter.getBondedDevices()) {
                if (device.isConnected(BluetoothDevice.TRANSPORT_BREDR)
                        || device.isConnected(BluetoothDevice.TRANSPORT_LE)) return false;
            }
        }
        return !adapter.isDiscovering();
    }

    static void scan(Context context, StructPollfd[] fds, BluetoothDiscovery inquiry,
                     BluetoothDiscovery.AudioPeers<BluetoothDevice> audio) throws ErrnoException {
        BluetoothAdapter adapter = BluetoothLink.adapter(context);
        if (adapter == null) return;
        if (Build.VERSION.SDK_INT >= 37 && adapter.getProfileConnectionState(BluetoothProfile.A2DP)
                == BluetoothProfile.STATE_CONNECTED) {
            // A headset already playing through Android is normally no
            // longer discoverable. Expose only the active encrypted route
            // on this foreground inquiry. Never run radio discovery here.
            // Settings can miss an immediate local result on its first
            // visit after boot. Allow one inquiry interval for the guest
            // to subscribe. An exit or cancellation interrupts this wait.
            if (Os.poll(fds, 1280) != 0) return;
            BluetoothDevice device = BluetoothOutput.active(context, adapter);
            BluetoothClass cls = device == null ? null : device.getBluetoothClass();
            if (cls == null || cls.getMajorDeviceClass() != BluetoothClass.Device.Major.AUDIO_VIDEO) return;
            // The virtual sink is local. It has no over-the-air RSSI.
            byte[] record = BluetoothDiscovery.accessory(MacAddress.fromString(device.getAddress()).toByteArray(),
                    deviceClass(cls), 0, device.getName());
            try {
                if (record != null && Os.poll(fds, 0) == 0
                        && Os.write(fds[0].fd, record, 0, record.length) == record.length)
                    audio.route(record, SystemClock.elapsedRealtime());
            } catch (IOException ignored) { }
            return;
        }
        BluetoothInquiry receiver = new BluetoothInquiry(fds[0].fd, audio);
        IntentFilter filter = new IntentFilter(BluetoothDevice.ACTION_FOUND);
        filter.addAction(BluetoothDevice.ACTION_NAME_CHANGED);
        filter.addAction(BluetoothDevice.ACTION_CLASS_CHANGED);
        filter.addAction(BluetoothDevice.ACTION_ACL_CONNECTED);
        filter.addAction(BluetoothAdapter.ACTION_CONNECTION_STATE_CHANGED);
        filter.addAction(BluetoothAdapter.ACTION_DISCOVERY_FINISHED);
        filter.addAction(BluetoothAdapter.ACTION_STATE_CHANGED);
        // The Bluetooth service can run outside the system UID. Require the
        // sender (not the panel) to hold the platform Bluetooth permission.
        context.registerReceiver(receiver, filter, Manifest.permission.BLUETOOTH_PRIVILEGED, null,
                Build.VERSION.SDK_INT >= 33 ? Context.RECEIVER_EXPORTED : 0);
        try {
            if (!idle(context, adapter) || receiver.stopped || Os.poll(fds, 0) != 0) return;
            receiver.started = inquiry.tryStart(SystemClock.elapsedRealtime(), adapter::startDiscovery);
            if (receiver.started) Os.poll(fds, BluetoothDiscovery.SCAN_MS);
        } finally {
            receiver.stopped = true;
            context.unregisterReceiver(receiver);
            if (receiver.started && !receiver.finished) adapter.cancelDiscovery();
        }
    }

    static int deviceClass(BluetoothClass cls) {
        int cod = cls.getDeviceClass();
        for (int bit = 1 << 13; bit < 1 << 24; bit <<= 1)
            if (cls.hasService(bit)) cod |= bit;
        return cod;
    }

    @Override public void onReceive(Context context, Intent intent) {
        if (stopped) return;
        String action = intent.getAction();
        try {
            if (BluetoothAdapter.ACTION_DISCOVERY_FINISHED.equals(action)
                    || BluetoothDevice.ACTION_ACL_CONNECTED.equals(action)
                    || BluetoothAdapter.ACTION_CONNECTION_STATE_CHANGED.equals(action)
                    || BluetoothAdapter.ACTION_STATE_CHANGED.equals(action)) {
                finished = BluetoothAdapter.ACTION_DISCOVERY_FINISHED.equals(action);
                stopped = true;
                Os.shutdown(fd, OsConstants.SHUT_RDWR);
                return;
            }
            if (!started) return;
            BluetoothDevice device = intent.getParcelableExtra(BluetoothDevice.EXTRA_DEVICE);
            if (device == null) return;
            if (BluetoothDevice.ACTION_FOUND.equals(action)) {
                // API 36.1+ reports the transport of this sighting.
                // Older versions only expose the remote's supported transports.
                int type = intent.getIntExtra(BluetoothDevice.EXTRA_DISCOVERY_RESULT_TYPE,
                        BluetoothDevice.DEVICE_TYPE_UNKNOWN);
                if (type == BluetoothDevice.DEVICE_TYPE_UNKNOWN) type = device.getType();
                if (type != BluetoothDevice.DEVICE_TYPE_CLASSIC && type != BluetoothDevice.DEVICE_TYPE_DUAL) return;
                // Unlike LE advertising, Classic Inquiry has no RSSI-unknown value.
                int signal = intent.getShortExtra(BluetoothDevice.EXTRA_RSSI, Short.MIN_VALUE);
                if (signal < -127 || signal > 20) return;
                if (!found.containsKey(device) && found.size() < 255) found.put(device, signal);
            }
            // Late name/class updates may complete a sighting in this session.
            // A null value marks a result already sent.
            Integer rssi = found.get(device);
            if (rssi == null) return;
            String name = intent.getStringExtra(BluetoothDevice.EXTRA_NAME);
            if (name == null) name = device.getName();
            BluetoothClass cls = intent.getParcelableExtra(BluetoothDevice.EXTRA_CLASS);
            if (cls == null) cls = device.getBluetoothClass();
            if (cls == null || name == null) return;
            byte[] packet = BluetoothDiscovery.accessory(MacAddress.fromString(device.getAddress()).toByteArray(),
                    deviceClass(cls), rssi, name);
            if (packet != null && !stopped && Os.write(fd, packet, 0, packet.length) == packet.length) {
                found.put(device, null);
                audio.report(packet, device, SystemClock.elapsedRealtime());
            }
        } catch (ErrnoException | IOException | RuntimeException ignored) {
            // Permission revoked, late callback or full socket. Never log the device.
        }
    }
}
