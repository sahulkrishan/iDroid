// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.Manifest;
import android.app.Activity;
import android.bluetooth.BluetoothAdapter;
import android.bluetooth.BluetoothDevice;
import android.bluetooth.BluetoothManager;
import android.bluetooth.le.BluetoothLeScanner;
import android.bluetooth.le.ScanCallback;
import android.bluetooth.le.ScanRecord;
import android.bluetooth.le.ScanResult;
import android.content.Context;
import android.content.pm.PackageManager;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.net.MacAddress;
import android.os.Build;
import android.os.ParcelUuid;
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
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;

/** Foreground discovery, Classic pairing and a single LE client. No HCI passthrough. */
final class BluetoothLink {
    private static final String TAG = "iDroidBluetooth";
    // The rate limit survives a temporary loss of focus.
    private static final BluetoothDiscovery discovery = new BluetoothDiscovery();
    // Settings asks for both transports on one tap. Limit them independently.
    private static final BluetoothDiscovery inquiry = new BluetoothDiscovery();
    private final BluetoothDiscovery offers = new BluetoothDiscovery();

    static File path(Context c) {
        return new File(Device.PHONE.home(c), "discovery.sock");
    }

    static boolean supported(Context c) {
        // Require a separate Nearby devices grant, even with Location permission.
        return Build.VERSION.SDK_INT >= 31
                && c.getPackageManager().hasSystemFeature(PackageManager.FEATURE_BLUETOOTH_LE);
    }

    static boolean permitted(Context c) {
        return supported(c)
                && c.checkSelfPermission(Manifest.permission.BLUETOOTH_SCAN) == PackageManager.PERMISSION_GRANTED
                && c.checkSelfPermission(Manifest.permission.BLUETOOTH_CONNECT) == PackageManager.PERMISSION_GRANTED;
    }

    static BluetoothAdapter adapter(Context c) {
        if (!permitted(c)) return null;
        try {
            BluetoothManager manager = c.getSystemService(BluetoothManager.class);
            return manager == null ? null : manager.getAdapter();
        } catch (RuntimeException e) {
            return null;
        }
    }

    static BluetoothLeScanner scanner(Context c) {
        try {
            BluetoothAdapter adapter = adapter(c);
            return adapter != null && adapter.isEnabled() ? adapter.getBluetoothLeScanner() : null;
        } catch (RuntimeException e) {
            return null;  // permission revoked, or the Bluetooth service stopped
        }
    }

    static BluetoothLink open(Activity c, Runnable powerOn, Runnable reconcile, BluetoothPairing pairing) {
        if (!supported(c) || Device.current(c) != Device.PHONE) return null;
        try {
            return new BluetoothLink(c, powerOn, reconcile, pairing);
        } catch (ErrnoException | IOException | RuntimeException e) {
            Log.w(TAG, "Bluetooth link unavailable");
            return null;
        }
    }

    private final Activity activity;
    private final Runnable powerOn, reconcile;
    private final BluetoothPairing pairing;
    private final LocalSocket bound = new LocalSocket(LocalSocket.SOCKET_SEQPACKET);
    private final LocalServerSocket listener;
    private volatile boolean closed;
    private LocalSocket current, le, classic, visibility, gatt;
    private final BluetoothDiscovery.Peers<Peripheral> peers = new BluetoothDiscovery.Peers<>();
    private boolean awaitingAccess;

    private BluetoothLink(Activity activity, Runnable powerOn, Runnable reconcile, BluetoothPairing pairing)
            throws IOException, ErrnoException {
        this.activity = activity;
        this.powerOn = powerOn;
        this.reconcile = reconcile;
        this.pairing = pairing;
        File path = path(activity);
        try {
            StructStat st = Os.lstat(path.getPath());
            if (!OsConstants.S_ISSOCK(st.st_mode) || st.st_uid != android.os.Process.myUid() || !path.delete())
                throw new IOException("Socket in use");
        } catch (ErrnoException e) {
            if (e.errno != OsConstants.ENOENT) throw e;
        }
        try {
            bound.bind(new LocalSocketAddress(path.getPath(), LocalSocketAddress.Namespace.FILESYSTEM));
            listener = new LocalServerSocket(bound.getFileDescriptor());
        } catch (IOException | RuntimeException e) {
            bound.close();
            throw e;
        }
        new Thread(this::serve, "bluetooth-discovery").start();
    }

    static void shutdown(FileDescriptor fd) {
        if (fd == null) return;
        try { Os.shutdown(fd, OsConstants.SHUT_RDWR); } catch (ErrnoException ignored) { }
    }

    synchronized void close() {
        closed = true;
        discovery.pause();
        inquiry.pause();
        offers.pause();
        notifyAll();
        shutdown(bound.getFileDescriptor());
        if (current != null) shutdown(current.getFileDescriptor());
        if (le != null) shutdown(le.getFileDescriptor());
        if (classic != null) shutdown(classic.getFileDescriptor());
        if (visibility != null) shutdown(visibility.getFileDescriptor());
        if (gatt != null) shutdown(gatt.getFileDescriptor());
        peers.clear();
    }

    void input() {
        long now = SystemClock.elapsedRealtime();
        discovery.input(now);
        inquiry.input(now);
        offers.input(now);
    }

    // Let the controller queue its scan while Android asks for access.
    // The socket worker remains idle until the panel has focus again.
    synchronized void accessResult(boolean allowed) {
        if (!awaitingAccess || closed) return;
        if (allowed) input();
        else {
            peers.clear();
            if (gatt != null) shutdown(gatt.getFileDescriptor());
            discovery.pause();
            inquiry.pause();
            offers.pause();
        }
        awaitingAccess = false;
        notifyAll();
    }

    private void requestAccess() {
        synchronized (this) {
            if (closed) return;
            awaitingAccess = true;
        }
        activity.runOnUiThread(() -> { if (!closed) powerOn.run(); });
        synchronized (this) {
            while (!closed && awaitingAccess) {
                try { wait(); }
                catch (InterruptedException e) { close(); Thread.currentThread().interrupt(); }
            }
        }
    }

    private void serve() {
        try {
            while (!closed) {
                LocalSocket peer = listener.accept();
                boolean transferred = false;
                try {
                    synchronized (this) {
                        if (closed) break;
                        current = peer;
                    }
                    if (peer.getPeerCredentials().getUid() == android.os.Process.myUid())
                        transferred = handle(peer);
                } catch (ErrnoException | IOException | RuntimeException e) {
                    if (!closed) Log.w(TAG, "Bluetooth scan unavailable");
                } finally {
                    synchronized (this) { current = null; }
                    if (!transferred) peer.close();
                }
            }
        } catch (IOException e) {
            if (!closed) Log.w(TAG, "Bluetooth link closed");
        } finally {
            try { listener.close(); } catch (IOException ignored) { }
            try { bound.close(); } catch (IOException ignored) { }
        }
    }

    // Return true only if a worker took ownership of the socket. Keep the
    // listener free for power notices and the other transport during a scan.
    private boolean handle(LocalSocket peer) throws ErrnoException, IOException {
        FileDescriptor fd = peer.getFileDescriptor();
        long now = SystemClock.elapsedRealtime();
        BluetoothDiscovery.Request request = discovery.request(now);
        BluetoothDiscovery.Request search = inquiry.request(now);
        BluetoothDiscovery.Request offer = offers.request(now);
        if (!HomeReady.isSince(activity, 0)) return false;
        StructPollfd p = new StructPollfd();
        p.fd = fd;
        p.events = (short) OsConstants.POLLIN;
        StructPollfd[] fds = {p};
        Os.fcntlInt(fd, OsConstants.F_SETFL, OsConstants.O_NONBLOCK);
        // 'P' for power, 'I' for Inquiry, 'V' for visibility, 'C' for Classic, 'G' for GATT.
        // A silent connection is LE. Ignore transient filter changes.
        boolean explicit = Os.poll(fds, 350) != 0;
        if (explicit) {
            byte[] msg = new byte[9];
            if (closed || (p.revents & OsConstants.POLLIN) == 0) return false;
            int length = Os.read(fd, msg, 0, msg.length);
            // 'C' identifies a selected Classic audio result. Like a
            // visibility offer, this can outlive focus during Android's UI.
            if (length == 7 && msg[0] == 'C') {
                byte[] requestBytes = Arrays.copyOf(msg, length);
                activity.runOnUiThread(() -> {
                    if (!closed) pairing.select(peer, requestBytes, now);
                    else try { peer.close(); } catch (IOException ignored) { }
                });
                return true;
            }
            if (length > 0 && msg[0] == 'G') {
                synchronized (this) {
                    if (closed || gatt != null || Os.poll(fds, 0) != 0) return false;
                    Peripheral target = peers.take(msg, length, SystemClock.elapsedRealtime());
                    if (target == null) return false;
                    gatt = peer;
                    new Thread(() -> connect(peer, fds, target), "ble-gatt").start();
                    return true;
                }
            }
            if (length != 1) return false;
            if (msg[0] == 'V') {
                synchronized (this) {
                    if (closed || visibility != null || !offer.hasInput()) return false;
                    visibility = peer;
                }
                new Thread(() -> offerVisibility(peer, fds, offer), "bt-visibility").start();
                return true;
            }
            if (msg[0] == 'P') {
                synchronized (this) { peers.clear(); }
                activity.runOnUiThread(() -> { if (!closed) pairing.audio.clear(); });
                if (scanner(activity) != null) return false;
                if (request.hasInput()) {
                    requestAccess();
                } else {
                    // A late controller open cannot prompt. Recheck on the UI
                    // thread so iOS does not stay on without radio access.
                    activity.runOnUiThread(() -> { if (!closed) reconcile.run(); });
                }
            }
            if (msg[0] != 'I' || !search.hasInput() || Os.poll(fds, 350) != 0) return false;
        }
        synchronized (this) {
            if (closed) return false;
            if (explicit) {
                // A skipped inquiry consumes the tap but no radio-start slot.
                if (!inquiry.consume(search) || classic != null) return false;
                classic = peer;
            } else {
                if (le != null || !discovery.reserve(request)) return false;
                peers.begin(SystemClock.elapsedRealtime());
                le = peer;
            }
        }
        new Thread(() -> scan(peer, fds, explicit), explicit ? "bt-inquiry" : "ble-scan").start();
        return true;
    }

    private void offerVisibility(LocalSocket peer, StructPollfd[] fds, BluetoothDiscovery.Request request) {
        boolean posted = false;
        try {
            // Wait for the first Inquiry to finish. Leaving the page or turning
            // Bluetooth off closes the socket instead. Ignore brief restarts.
            byte[] done = new byte[2];
            if (closed || Os.poll(fds, BluetoothDiscovery.SCAN_MS) <= 0
                    || Os.read(fds[0].fd, done, 0, done.length) != 1 || done[0] != 'D'
                    || Os.poll(fds, 350) != 0 || !offers.consume(request)) return;
            BluetoothAdapter adapter = adapter(activity);
            if (adapter == null || !BluetoothInquiry.idle(activity, adapter)
                    || !activity.getPackageManager().hasSystemFeature(PackageManager.FEATURE_BLUETOOTH)
                    || Os.poll(fds, 0) != 0) return;
            activity.runOnUiThread(() -> finishVisibility(peer, true));
            posted = true;
        } catch (ErrnoException | IOException | RuntimeException ignored) {
            // Losing the offer must not affect either scan or the guest switch.
        } finally {
            if (!posted) finishVisibility(peer, false);
        }
    }

    // Transfer ownership before either system dialog interrupts focus and
    // closes this scan link. A queued callback cannot revive a closed link.
    private void finishVisibility(LocalSocket peer, boolean ready) {
        synchronized (this) {
            if (visibility != peer) return;
            visibility = null;
        }
        if (ready && !closed) pairing.request(peer);
        else try { peer.close(); } catch (IOException ignored) { }
    }

    private void scan(LocalSocket peer, StructPollfd[] fds, boolean classicRequest) {
        try (LocalSocket owned = peer) {
            if (closed || Os.poll(fds, 0) != 0) return;
            if (classicRequest) BluetoothInquiry.scan(activity.getApplicationContext(), fds, inquiry, pairing.audio);
            else scanLe(owned.getFileDescriptor(), fds);
        } catch (ErrnoException | IOException | RuntimeException e) {
            if (!closed) Log.w(TAG, "Bluetooth scan unavailable");
        } finally {
            synchronized (this) {
                if (classicRequest) classic = null;
                else le = null;
            }
        }
    }

    private static final class Peripheral {
        final BluetoothDevice device;
        final List<ParcelUuid> services = new ArrayList<>();

        Peripheral(BluetoothDevice device, ScanRecord record) {
            this.device = device;
            if (record.getServiceUuids() != null) {
                for (ParcelUuid id : record.getServiceUuids()) {
                    if (BluetoothAttributes.custom(id.getUuid())) services.add(id);
                }
            }
        }
    }

    private void connect(LocalSocket peer, StructPollfd[] fds, Peripheral target) {
        try (LocalSocket owned = peer) {
            if (closed) return;
            BluetoothGattClient client = new BluetoothGattClient(owned.getFileDescriptor(), target.services);
            client.run(activity.getApplicationContext(), target.device, fds);
        } catch (ErrnoException | IOException | RuntimeException e) {
            // Closing this socket reports failure or disconnection to bluetoothd.
        } finally {
            synchronized (this) { gatt = null; }
        }
    }

    private void scanLe(FileDescriptor fd, StructPollfd[] fds) throws ErrnoException {
        BluetoothLeScanner scanner = scanner(activity);
        if (scanner == null || closed) return;
        class Reports extends ScanCallback {
            volatile boolean stopped;

            @Override public void onScanFailed(int error) {
                if (closed || stopped) return;
                Log.w(TAG, "BLE scan failed " + error);
                shutdown(fd);
            }

            @Override public void onScanResult(int type, ScanResult result) {
                if (closed || stopped) return;
                try {
                    ScanRecord record = result.getScanRecord();
                    BluetoothDevice device = result.getDevice();
                    if (record == null || device == null) return;
                    // Android 12-14 has no public address type. Use the public
                    // encoding in iOS and retain the real device for connectGatt.
                    int addressType = Build.VERSION.SDK_INT >= 35 ? device.getAddressType() : 0;
                    byte[] packet = BluetoothDiscovery.record(MacAddress.fromString(device.getAddress()).toByteArray(),
                            addressType, result.isConnectable(), result.getRssi(), record.getBytes());
                    if (packet == null) return;
                    synchronized (BluetoothLink.this) {
                        if (closed || stopped || le == null || le.getFileDescriptor() != fd) return;
                        if (Os.write(fd, packet, 0, packet.length) == packet.length && result.isConnectable()) {
                            Peripheral target = new Peripheral(device, record);
                            if (!target.services.isEmpty()) peers.add(packet, target);
                        }
                    }
                } catch (ErrnoException | IOException | RuntimeException ignored) {
                    // A late callback or a full socket drops this record. Never log device data.
                }
            }
        }
        Reports callback = new Reports();
        long end = SystemClock.elapsedRealtime() + BluetoothDiscovery.SCAN_MS;
        try {
            scanner.startScan(callback);
            long left = end - SystemClock.elapsedRealtime();
            if (left > 0 && !closed) Os.poll(fds, (int) left);
        } finally {
            callback.stopped = true;
            scanner.stopScan(callback);
        }
    }
}
