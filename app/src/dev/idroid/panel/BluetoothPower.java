// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.Manifest;
import android.app.Activity;
import android.bluetooth.BluetoothAdapter;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.net.Uri;
import android.os.Build;
import android.os.SystemClock;
import android.provider.Settings;

/** iOS owns its Bluetooth switch. Android only authorizes access to the radio. */
final class BluetoothPower {
    static final int PERMISSION = 72, ENABLE = 73;
    private static final int WAIT_FOCUS = -1;

    private final Activity activity;
    final BluetoothPairing pairing;
    private BluetoothLink link;
    private int pending;
    private int boot;
    private boolean focused;

    BluetoothPower(Activity activity) {
        this.activity = activity;
        pairing = new BluetoothPairing(activity);
    }

    private final BroadcastReceiver state = new BroadcastReceiver() {
        @Override public void onReceive(Context context, Intent intent) {
            // Read the real adapter state. Never take a power command from a broadcast.
            if (BluetoothAdapter.ACTION_STATE_CHANGED.equals(intent.getAction())) reconcile();
        }
    };

    void focus(boolean foreground) {
        focused = foreground;
        pairing.focus(foreground);
        if (foreground && pending == WAIT_FOCUS) authorized();
        // A system prompt obscures the panel. No radio work is allowed
        // until we have both a grant and focus. onStop always disconnects.
        if (pending != 0) return;
        if (foreground && link == null) {
            link = BluetoothLink.open(activity, this::powerOn, this::reconcile, pairing);
            if (link == null) return;
            IntentFilter filter = new IntentFilter(BluetoothAdapter.ACTION_STATE_CHANGED);
            // The Bluetooth service can run outside the system UID.
            if (Build.VERSION.SDK_INT >= 33)
                activity.registerReceiver(state, filter, Context.RECEIVER_EXPORTED);
            else activity.registerReceiver(state, filter);
            reconcile();
        } else if (!foreground) closeLink();
    }

    void stop() {
        focused = false;
        pairing.audio.clear();
        pairing.stop();
        closeLink();
    }

    private void closeLink() {
        if (link != null) {
            activity.unregisterReceiver(state);
            link.close();
            link = null;
        }
    }

    void input() {
        if (link != null) {
            link.input();
            pairing.audio.input(SystemClock.elapsedRealtime());
        }
    }

    // When the guest boots or regains focus, the radio may no longer be
    // available. Never enable iOS Bluetooth just because Android did.
    void reconcile() {
        if (link != null && pending == 0 && HomeReady.isSince(activity, 0)
                && BluetoothLink.scanner(activity) == null) off();
    }

    private void off() {
        if (link != null) link.accessResult(false);
        if (Device.current(activity) == Device.PHONE)
            Installer.quickAction(activity, (byte)'B');  // guest BluetoothManager only
    }

    private void authorized() {
        pending = focused ? 0 : WAIT_FOCUS;
        if (focused && link != null) link.accessResult(true);
    }

    // Called only for a new guest controller following foreground input.
    private void powerOn() {
        if (pending != 0) return;
        if (activity.isFinishing() || activity.isDestroyed()) {
            stop();
            return;
        }
        boot = Kernel.generation();
        try {
            if (!BluetoothLink.permitted(activity)) {
                pending = PERMISSION;
                activity.requestPermissions(new String[]{Manifest.permission.BLUETOOTH_SCAN,
                        Manifest.permission.BLUETOOTH_CONNECT}, PERMISSION);
                return;
            }
            BluetoothAdapter adapter = BluetoothLink.adapter(activity);
            if (adapter != null && adapter.getState() == BluetoothAdapter.STATE_OFF) {
                // Only Android's own confirmation can turn on the phone's radio.
                pending = ENABLE;
                activity.startActivityForResult(new Intent(BluetoothAdapter.ACTION_REQUEST_ENABLE), ENABLE);
                return;
            }
            if (BluetoothLink.scanner(activity) != null) {
                authorized();
                return;
            }
        } catch (RuntimeException unavailable) {
            pending = 0;
        }
        off();
    }

    private boolean finish(int request) {
        if (pending != request) return false;
        pending = 0;
        if (Kernel.generation() == boot && Device.current(activity) == Device.PHONE
                && !activity.isFinishing() && !activity.isDestroyed()) return true;
        if (link != null) link.accessResult(false);
        return false;
    }

    void permissionResult(boolean answered) {
        if (!finish(PERMISSION)) return;
        if (BluetoothLink.permitted(activity)) {
            powerOn();
            return;
        }
        off();
        if (answered && !activity.shouldShowRequestPermissionRationale(Manifest.permission.BLUETOOTH_SCAN)
                && !activity.shouldShowRequestPermissionRationale(Manifest.permission.BLUETOOTH_CONNECT)) {
            Dialogs.builder(activity).setMessage(R.string.bluetooth_permission_off)
                    .setNegativeButton(android.R.string.cancel, null)
                    .setPositiveButton(R.string.settings_title, (dialog, which) -> {
                        Intent settings = new Intent(Settings.ACTION_APPLICATION_DETAILS_SETTINGS,
                                Uri.fromParts("package", activity.getPackageName(), null));
                        if (settings.resolveActivity(activity.getPackageManager()) != null)
                            activity.startActivity(settings);
                    }).show();
        }
    }

    void enableResult(boolean accepted) {
        if (!finish(ENABLE)) return;
        if (!accepted || BluetoothLink.scanner(activity) == null) off();
        else authorized();
    }
}
