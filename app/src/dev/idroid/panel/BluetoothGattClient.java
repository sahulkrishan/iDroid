// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.bluetooth.BluetoothDevice;
import android.bluetooth.BluetoothGatt;
import android.bluetooth.BluetoothGattCallback;
import android.bluetooth.BluetoothGattCharacteristic;
import android.bluetooth.BluetoothGattDescriptor;
import android.bluetooth.BluetoothGattService;
import android.bluetooth.BluetoothManager;
import android.bluetooth.BluetoothProfile;
import android.content.Context;
import android.os.Build;
import android.os.ParcelUuid;
import android.os.SystemClock;
import android.system.ErrnoException;
import android.system.Os;
import android.system.StructPollfd;

import java.io.FileDescriptor;
import java.io.IOException;
import java.util.Arrays;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.UUID;

/** A direct LE connection to a peer from this panel's foreground scan. */
final class BluetoothGattClient extends BluetoothGattCallback {
    private static final UUID CCC = UUID.fromString("00002902-0000-1000-8000-00805f9b34fb");
    // Keep only the definitions previously sent to this boot's bluetoothd.
    // Never retain live GATT objects or characteristic values across links.
    private static final LinkedHashMap<BluetoothDevice, BluetoothAttributes.Declarations> cache =
            new LinkedHashMap<>();
    private static int boot;
    private BluetoothAttributes<BluetoothGattCharacteristic> attributes;
    private final List<ParcelUuid> advertised;
    private final FileDescriptor fd;
    private BluetoothGatt client;
    private boolean ready, changed, stopped;
    private int operation;
    private volatile long deadline;

    BluetoothGattClient(FileDescriptor fd, List<ParcelUuid> advertised) {
        this.fd = fd;
        this.advertised = advertised;
    }

    private static synchronized BluetoothAttributes.Declarations declarations(BluetoothDevice device) {
        int current = Kernel.generation();
        if (current != boot) {
            cache.clear();
            boot = current;
        }
        BluetoothAttributes.Declarations table = cache.remove(device);
        if (table == null) table = new BluetoothAttributes.Declarations();
        if (cache.size() >= 16) cache.remove(cache.keySet().iterator().next());
        cache.put(device, table);
        return table;
    }

    // Only the worker closes the fd. A callback may wake it by shutting down
    // the socket. Never block the main thread waiting for a remote operation.
    void run(Context context, BluetoothDevice device, StructPollfd[] fds) throws ErrnoException, IOException {
        try {
            // A CCC write changes the peripheral's subscription for the
            // entire Android link. Don't reuse a host app's live connection.
            BluetoothManager manager = context.getSystemService(BluetoothManager.class);
            if (manager == null || manager.getConnectedDevices(BluetoothProfile.GATT).contains(device)
                    || manager.getConnectedDevices(BluetoothProfile.GATT_SERVER).contains(device)) return;
            synchronized (this) {
                if (Os.poll(fds, 0) != 0 || !BluetoothLink.permitted(context)) return;
                deadline = SystemClock.elapsedRealtime() + 12_000;
                client = device.connectGatt(context, false, this, BluetoothDevice.TRANSPORT_LE);
                if (client == null) return;
            }
            byte[] packet = new byte[BluetoothAttributes.MTU + 1];
            while (true) {
                long left = deadline - SystemClock.elapsedRealtime();
                if (left <= 0) return;
                if (Os.poll(fds, (int) left) == 0) continue;
                int n = Os.read(fd, packet, 0, packet.length);
                if (n <= 0 || n == packet.length || !BluetoothLink.permitted(context)) return;
                synchronized (this) {
                    if (!ready || operation != 0 || SystemClock.elapsedRealtime() >= deadline) return;
                    request(Arrays.copyOf(packet, n));
                }
            }
        } finally {
            BluetoothGatt gatt;
            synchronized (this) {
                gatt = client;
                client = null;
            }
            if (gatt != null) gatt.close();
        }
    }

    private void stop() {
        stopped = true;
        ready = false;
        BluetoothLink.shutdown(fd);
    }

    private void send(byte[] p) {
        if (p == null) return;
        try {
            if (Os.write(fd, p, 0, p.length) != p.length) stop();
            else if (operation == 0) deadline = SystemClock.elapsedRealtime() + 60_000;
        } catch (ErrnoException | IOException | RuntimeException e) {
            stop();
        }
    }

    @Override public synchronized void onConnectionStateChange(BluetoothGatt g, int status, int state) {
        if (g != client || stopped) return;
        try {
            if (status != BluetoothGatt.GATT_SUCCESS || state != BluetoothProfile.STATE_CONNECTED
                    || ready || !g.discoverServices()) stop();
        } catch (RuntimeException e) {
            stop();
        }
    }

    @Override public synchronized void onServicesDiscovered(BluetoothGatt g, int status) {
        if (g != client || stopped) return;
        if (status != BluetoothGatt.GATT_SUCCESS || ready) {
            stop();
            return;
        }
        try {
            if (changed) {
                changed = false;
                if (!g.discoverServices()) stop();
                return;
            }
            attributes = new BluetoothAttributes<>(declarations(g.getDevice()));
            int count = 0;
            for (BluetoothGattService s : g.getServices()) {
                if (s.getType() != BluetoothGattService.SERVICE_TYPE_PRIMARY
                        || !advertised.contains(new ParcelUuid(s.getUuid()))) continue;
                if (++count > 128) { stop(); return; }
                attributes.service(s.getUuid());
                for (BluetoothGattCharacteristic c : s.getCharacteristics()) {
                    if (++count > 128) { stop(); return; }
                    int flags = c.getProperties() & (BluetoothAttributes.READ
                            | BluetoothAttributes.WRITE | BluetoothAttributes.NOTIFY);
                    if (c.getDescriptor(CCC) == null) flags &= ~BluetoothAttributes.NOTIFY;
                    if (flags == 0) continue;
                    attributes.characteristic(c.getUuid(), flags, c);
                }
            }
            if (!attributes.usable()) { stop(); return; }
            ready = true;
            send(new byte[]{'Y'});
        } catch (RuntimeException e) {
            stop();
        }
    }

    @Override public synchronized void onServiceChanged(BluetoothGatt g) {
        if (g != client || stopped) return;
        // macOS may invalidate the cache just as the first discovery starts.
        // Once published, handles must never migrate to another characteristic.
        if (ready) stop();
        else changed = true;
    }

    private void request(byte[] p) {
        byte[] reply = attributes.request(p);
        BluetoothAttributes.Attribute<BluetoothGattCharacteristic> pending = attributes.pending();
        if (pending == null) {
            send(reply);
            return;
        }
        BluetoothGattCharacteristic c = pending.target;
        boolean started;
        deadline = SystemClock.elapsedRealtime() + 10_000;
        operation = p[0];
        if (operation == 10) {
            started = client.readCharacteristic(c);
        } else if (pending.configuration) {
            operation = 0x2902;
            boolean enable = p[3] == 1;
            BluetoothGattDescriptor d = c.getDescriptor(CCC);
            byte[] data = Arrays.copyOfRange(p, 3, p.length);
            started = d != null && client.setCharacteristicNotification(c, enable)
                    && (Build.VERSION.SDK_INT >= 33 ? client.writeDescriptor(d, data) == 0
                    : d.setValue(data) && client.writeDescriptor(d));
        } else {
            byte[] data = Arrays.copyOfRange(p, 3, p.length);
            int type = BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT;
            if (Build.VERSION.SDK_INT >= 33) started = client.writeCharacteristic(c, data, type) == 0;
            else {
                c.setWriteType(type);
                started = c.setValue(data) && client.writeCharacteristic(c);
            }
        }
        if (!started) complete(client, c, operation, -1, null);
    }

    private synchronized void complete(BluetoothGatt g, BluetoothGattCharacteristic c,
                                       int op, int status, byte[] value) {
        if (g != client || !ready || op != operation || attributes.pending().target != c) return;
        // If the remote CCC write failed, keep local registration in sync
        // with the subscription that the guest can still read.
        if (op == 0x2902 && status != BluetoothGatt.GATT_SUCCESS) {
            try {
                if (!g.setCharacteristicNotification(c, attributes.pending().subscribed)) {
                    stop();
                    return;
                }
            } catch (RuntimeException e) {
                stop();
                return;
            }
        }
        operation = 0;
        send(attributes.complete(status == BluetoothGatt.GATT_SUCCESS, value));
        byte[] next;
        while (ready && (next = attributes.nextNotification()) != null) send(next);
    }

    @Override public void onCharacteristicRead(BluetoothGatt g, BluetoothGattCharacteristic c,
                                                byte[] value, int status) {
        complete(g, c, 10, status, value);
    }

    @Override public void onCharacteristicRead(BluetoothGatt g, BluetoothGattCharacteristic c, int status) {
        if (Build.VERSION.SDK_INT < 33) complete(g, c, 10, status, c.getValue());
    }

    @Override public void onCharacteristicWrite(BluetoothGatt g, BluetoothGattCharacteristic c, int status) {
        complete(g, c, 18, status, null);
    }

    @Override public void onDescriptorWrite(BluetoothGatt g, BluetoothGattDescriptor d, int status) {
        if (CCC.equals(d.getUuid())) complete(g, d.getCharacteristic(), 0x2902, status, null);
    }

    @Override public synchronized void onCharacteristicChanged(BluetoothGatt g, BluetoothGattCharacteristic c,
                                                               byte[] value) {
        if (g != client || !ready) return;
        try {
            send(attributes.notification(c, value));
        } catch (IllegalStateException e) {
            stop();
        }
    }

    @Override public void onCharacteristicChanged(BluetoothGatt g, BluetoothGattCharacteristic c) {
        if (Build.VERSION.SDK_INT < 33) onCharacteristicChanged(g, c, c.getValue());
    }
}
