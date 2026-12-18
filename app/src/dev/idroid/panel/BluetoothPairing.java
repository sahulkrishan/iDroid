// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.Manifest;
import android.app.Activity;
import android.bluetooth.BluetoothAdapter;
import android.bluetooth.BluetoothClass;
import android.bluetooth.BluetoothDevice;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageManager;
import android.net.LocalSocket;
import android.net.MacAddress;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.os.MessageQueue;
import android.os.SystemClock;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.system.StructPollfd;

import java.io.FileDescriptor;
import java.io.IOException;
import java.util.Arrays;

/** One Classic pairing, selected in Settings or received while visible. Main thread only. */
final class BluetoothPairing extends BroadcastReceiver {
    static final int PERMISSION = 74, DISCOVERABLE = 75;
    private static final int WAIT_FOCUS = -1;
    private final Activity activity;
    private final Handler handler = new Handler(Looper.getMainLooper());
    private final MessageQueue queue = Looper.getMainLooper().getQueue();
    private final Runnable timeout = this::stop;
    private final Runnable start = this::startBond;
    private final Runnable route = this::offer;
    final BluetoothDiscovery.AudioPeers<BluetoothDevice> audio = new BluetoothDiscovery.AudioPeers<>();
    private LocalSocket peer;
    private BluetoothDiscovery.BondWindow<BluetoothDevice> window;
    private BluetoothDevice selected, bonded;
    private long startBy;
    private boolean focused, offered, resume;
    private BluetoothOutput output;
    private int boot, pending;

    BluetoothPairing(Activity activity) {
        this.activity = activity;
    }

    private boolean open() throws ErrnoException {
        StructPollfd p = new StructPollfd();
        p.fd = peer.getFileDescriptor();
        p.events = (short) OsConstants.POLLIN;
        return Os.poll(new StructPollfd[]{p}, 0) == 0;
    }

    private void watch() {
        queue.addOnFileDescriptorEventListener(peer.getFileDescriptor(),
                MessageQueue.OnFileDescriptorEventListener.EVENT_INPUT, this::check);
    }

    void select(LocalSocket socket, byte[] request, long requestedAt) {
        if (Build.VERSION.SDK_INT < 37 || !audio.recent(request, requestedAt)
                || pending != 0 || !focused || selected != null || offered) {
            close(socket);
            return;
        }
        // The guest closed any unused visibility offer before paging.
        // A bond initiated here must never trigger an incoming guest prompt.
        stop();
        peer = socket;
        boolean routed = audio.routed(request, requestedAt);
        selected = audio.take(request, requestedAt);
        audio.clear();
        boot = Kernel.generation();
        startBy = requestedAt + 1500;
        try {
            watch();
            if (selected != null) {
                startBond();
                return;
            }
            // An active output can only reuse its encrypted Android
            // connection. A new iOS association requires a tap after
            // the route was shown. Otherwise require a saved guest key.
            BluetoothAdapter adapter = BluetoothLink.adapter(activity);
            if (adapter == null || !current() || !activity.hasWindowFocus()
                    || SystemClock.elapsedRealtime() >= startBy) {
                stop();
                return;
            }
            BluetoothDevice saved = adapter.getRemoteDevice(Arrays.copyOfRange(request, 1, 7));
            if (BluetoothOutput.keySize(activity, saved) == 0) {
                stop();
                return;
            }
            selected = bonded = saved;
            resume = !routed;
            listen(10);
            offer();
        } catch (RuntimeException unavailable) {
            stop();
        }
    }

    private void startBond() {
        if (selected == null) return;
        try {
            BluetoothAdapter adapter = BluetoothLink.adapter(activity);
            if (!focused || !activity.hasWindowFocus() || !current() || !open() || adapter == null
                    || !adapter.isEnabled() || SystemClock.elapsedRealtime() >= startBy
                    || selected.getBondState() != BluetoothDevice.BOND_NONE) {
                stop();
                return;
            }
            // The inquiry worker may still be cancelling our own search.
            // Never cancel someone else's discovery to make room.
            if (adapter.isDiscovering()) {
                handler.postDelayed(start, 100);
                return;
            }
            if (!BluetoothInquiry.idle(activity, adapter) || !open()) {
                stop();
                return;
            }
            listen(BluetoothDiscovery.BondWindow.VISIBLE_SECONDS);
            if (!open() || selected.getBondState() != BluetoothDevice.BOND_NONE) {
                stop();
                return;
            }
            if (!selected.createBond(BluetoothDevice.TRANSPORT_BREDR)) stop();
        } catch (ErrnoException | RuntimeException unavailable) {
            stop();
        }
    }

    // Take ownership of the nonblocking visibility socket. The guest closes
    // it on page exit, reset or power off, even while a system dialog is up.
    void request(LocalSocket socket) {
        if (peer != null || pending != 0 || !focused) {
            close(socket);
            return;
        }
        peer = socket;
        boot = Kernel.generation();
        prompt(true);
    }

    private void prompt(boolean askPermission) {
        pending = 0;
        try {
            // The intent can also enable Bluetooth. Never present it with a
            // disabled, transitioning or already discoverable adapter.
            BluetoothAdapter adapter = BluetoothLink.adapter(activity);
            if (!current() || !focused || !activity.hasWindowFocus() || adapter == null
                    || !adapter.isEnabled() || adapter.getScanMode() != BluetoothAdapter.SCAN_MODE_CONNECTABLE
                    || (!askPermission && !BluetoothInquiry.idle(activity, adapter))) {
                stop();
                return;
            }
            if (!open()) {
                stop();
                return;
            }
            if (askPermission) watch();
            if (activity.checkSelfPermission(Manifest.permission.BLUETOOTH_ADVERTISE)
                    != PackageManager.PERMISSION_GRANTED) {
                if (!askPermission) {
                    stop();
                    return;
                }
                pending = PERMISSION;
                activity.requestPermissions(new String[]{Manifest.permission.BLUETOOTH_ADVERTISE}, PERMISSION);
                return;
            }
            pending = DISCOVERABLE;
            activity.startActivityForResult(new Intent(BluetoothAdapter.ACTION_REQUEST_DISCOVERABLE)
                    .putExtra(BluetoothAdapter.EXTRA_DISCOVERABLE_DURATION,
                            BluetoothDiscovery.BondWindow.VISIBLE_SECONDS), DISCOVERABLE);
        } catch (ErrnoException | RuntimeException unavailable) {
            pending = 0;
            stop();
        }
    }

    void permissionResult(boolean granted) {
        if (pending != PERMISSION) return;
        pending = 0;
        if (!granted || peer == null || !current()) stop();
        else if (focused) prompt(false);
        else pending = WAIT_FOCUS;
    }

    void result(int seconds) {
        if (pending != DISCOVERABLE) return;
        pending = 0;
        if (peer == null || seconds <= 0 || !current()) {
            stop();
            return;
        }
        try { listen(seconds); }
        catch (RuntimeException unavailable) { stop(); }
    }

    private void listen(int seconds) {
        IntentFilter filter = new IntentFilter(BluetoothDevice.ACTION_BOND_STATE_CHANGED);
        if (Build.VERSION.SDK_INT < 37) filter.addAction(BluetoothDevice.ACTION_ACL_CONNECTED);
        filter.addAction(BluetoothAdapter.ACTION_STATE_CHANGED);
        // The app neither receives pairing codes nor confirms Android requests.
        activity.registerReceiver(this, filter, Manifest.permission.BLUETOOTH_PRIVILEGED, null,
                Build.VERSION.SDK_INT >= 33 ? Context.RECEIVER_EXPORTED : 0);
        window = new BluetoothDiscovery.BondWindow<>(seconds, SystemClock.elapsedRealtime());
        scheduleTimeout();
    }

    private void scheduleTimeout() {
        handler.removeCallbacks(timeout);
        handler.postDelayed(timeout, window.remaining(SystemClock.elapsedRealtime()));
    }

    private boolean current() {
        return Kernel.generation() == boot && Device.current(activity) == Device.PHONE
                && !activity.isFinishing() && !activity.isDestroyed() && !activity.isInPictureInPictureMode();
    }

    void focus(boolean foreground) {
        focused = foreground;
        if (!foreground) {
            audio.input(0);
            handler.removeCallbacks(route);
            stopOutput();
        }
        if (peer == null) return;
        if (!current() || (offered && !foreground)) stop();
        else if (foreground && pending == WAIT_FOCUS) prompt(false);
        else if (foreground && bonded != null) offer();
    }

    @Override public void onReceive(Context context, Intent intent) {
        if (window == null) return;
        String action = intent.getAction();
        long now = SystemClock.elapsedRealtime();
        if (!current() || window.remaining(now) == 0
                || BluetoothAdapter.ACTION_STATE_CHANGED.equals(action)) {
            stop();
            return;
        }
        try {
            BluetoothDevice device = intent.getParcelableExtra(BluetoothDevice.EXTRA_DEVICE);
            if (device == null || (selected != null && !selected.equals(device))) return;
            if (BluetoothDevice.ACTION_ACL_CONNECTED.equals(action)) {
                if (intent.getIntExtra(BluetoothDevice.EXTRA_TRANSPORT, BluetoothDevice.TRANSPORT_AUTO)
                        == BluetoothDevice.TRANSPORT_BREDR) window.observeClassicLink(device);
                return;
            }
            if (!BluetoothDevice.ACTION_BOND_STATE_CHANGED.equals(action)) return;
            int old = intent.getIntExtra(BluetoothDevice.EXTRA_PREVIOUS_BOND_STATE, -1);
            int state = intent.getIntExtra(BluetoothDevice.EXTRA_BOND_STATE, -1);
            if (old == BluetoothDevice.BOND_NONE && state == BluetoothDevice.BOND_BONDING) {
                BluetoothAdapter adapter = BluetoothLink.adapter(activity);
                boolean visible = adapter != null
                        && adapter.getScanMode() == BluetoothAdapter.SCAN_MODE_CONNECTABLE_DISCOVERABLE;
                if (window.start(device, selected != null || visible, now)) scheduleTimeout();
                else stop();
            } else if (window.matches(device)) {
                if (old != BluetoothDevice.BOND_BONDING || state != BluetoothDevice.BOND_BONDED) {
                    stop();
                    return;
                }
                if (bonded != null) return;
                if (selected != null) {
                    // Start a separate, one-shot A2DP wait on both ends.
                    // The guest can still cancel while Android selects the route.
                    if (!open() || Os.write(peer.getFileDescriptor(), new byte[]{'B'}, 0, 1) != 1) {
                        stop();
                        return;
                    }
                    startBy = window.waitForRoute(now);
                    scheduleTimeout();
                }
                bonded = device;
                if (focused) offer();
            }
        } catch (ErrnoException | IOException | RuntimeException unavailable) {
            stop();
        }
    }

    private boolean valid() {
        if (!focused || !activity.hasWindowFocus() || !current() || window == null
                || window.remaining(SystemClock.elapsedRealtime()) == 0
                || bonded == null || bonded.getBondState() != BluetoothDevice.BOND_BONDED) return false;
        if (Build.VERSION.SDK_INT >= 37)
            return bonded.getBondStatus(BluetoothDevice.TRANSPORT_BREDR) != null;
        // Older releases have no transport-specific bond query. For a
        // dual-mode peer require a Classic link observed in this window.
        return bonded.getType() == BluetoothDevice.DEVICE_TYPE_CLASSIC || window.sawClassicLink(bonded);
    }

    private void offer() {
        if (offered) return;
        handler.removeCallbacks(route);
        try {
            if (valid()) {
                // Android can announce BOND_BONDED before selecting A2DP.
                if (selected != null && BluetoothOutput.keySize(activity, bonded) == 0) {
                    if (!resume && SystemClock.elapsedRealtime() < startBy && open()) {
                        handler.postDelayed(route, 200);
                        return;
                    }
                    stop();
                    return;
                }
                BluetoothClass cls = bonded.getBluetoothClass();
                byte[] record = resume ? new byte[]{'R'} : cls == null ? null : BluetoothDiscovery.bond(
                        MacAddress.fromString(bonded.getAddress()).toByteArray(),
                        BluetoothInquiry.deviceClass(cls), bonded.getName());
                if (record != null && Os.write(peer.getFileDescriptor(), record, 0, record.length) == record.length) {
                    offered = true;
                    window.waitForGuest(SystemClock.elapsedRealtime());
                    scheduleTimeout();
                    return;
                }
            }
        } catch (ErrnoException | IOException | RuntimeException ignored) { }
        stop();
    }

    // A guest confirmation needs a fresh check of the same Android bond.
    // No reply on cancellation, a closed peer or lost foreground access.
    private int check(FileDescriptor fd, int events) {
        if (peer == null || peer.getFileDescriptor() != fd) return 0;
        try {
            byte[] request = new byte[2];
            if (offered && Os.read(fd, request, 0, 2) == 1 && request[0] == '?' && valid()) {
                if (selected == null) {
                    Os.write(fd, new byte[]{'Y'}, 0, 1);
                } else {
                    int size = BluetoothOutput.keySize(activity, bonded);
                    if (size != 0 && Os.write(fd, new byte[]{'A', (byte) size}, 0, 2) == 2) {
                        BluetoothOutput sink = new BluetoothOutput(activity, bonded, peer);
                        LocalSocket owned = peer;
                        detach();
                        output = sink;
                        try { new Thread(sink, "bt-audio").start(); }
                        catch (RuntimeException unavailable) { close(owned); stop(); }
                        return 0;
                    }
                }
            }
        } catch (ErrnoException | IOException | RuntimeException ignored) { }
        stop();
        return 0;
    }

    private void stopOutput() {
        if (output != null) {
            output.stop();
            output = null;
        }
    }

    void stop() {
        if (pending == WAIT_FOCUS) pending = 0;
        stopOutput();
        if (peer == null) return;
        LocalSocket socket = peer;
        detach();
        close(socket);
    }

    private void detach() {
        handler.removeCallbacks(start);
        handler.removeCallbacks(route);
        handler.removeCallbacks(timeout);
        if (window != null) activity.unregisterReceiver(this);
        queue.removeOnFileDescriptorEventListener(peer.getFileDescriptor());
        peer = null;
        resume = offered = false;
        window = null;
        selected = null;
        bonded = null;
        // An outstanding system result still belongs to this request.
        // Discard it before accepting another request with the same code.
    }

    private static void close(LocalSocket socket) {
        try { socket.close(); } catch (IOException ignored) { }
    }
}
