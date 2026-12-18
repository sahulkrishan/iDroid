// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.hardware.Sensor;
import android.hardware.SensorEvent;
import android.hardware.SensorEventListener;
import android.hardware.SensorManager;
import android.hardware.lights.Light;
import android.os.Build;
import android.os.Handler;
import android.os.SystemClock;
import android.util.Log;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;

/** The extra collections of one controller. Never substitute the phone's sensors. */
final class GamepadExtras implements SensorEventListener {
    private static final int ACCEL = 2, RGB = 16, GYRO = 128, TOUCH = 256;
    private final int slot;
    private final Handler handler;
    private final boolean sony, nintendo;
    private final float[] xyz = new float[3];
    private final GamepadTouch pad;
    private SensorManager manager;
    private Sensor accel, gyro;
    private int flags;
    private boolean enabled = true, listening;
    private PanelLink active;

    GamepadExtras(InputDevice device, int slot, Handler handler) {
        this.slot = slot;
        this.handler = handler;
        sony = device.getVendorId() == 0x054c;
        nintendo = GamepadInput.nintendo(device.getVendorId(), device.getProductId(), device.getName());
        InputDevice.MotionRange x = null, y = null;
        for (InputDevice.MotionRange r : device.getMotionRanges()) {
            if (!r.isFromSource(InputDevice.SOURCE_TOUCHPAD) || !(r.getRange() > 0)) continue;
            if (r.getAxis() == MotionEvent.AXIS_X) x = r;
            if (r.getAxis() == MotionEvent.AXIS_Y) y = r;
        }
        pad = x != null && y != null && x.getSource() == y.getSource()
                ? new GamepadTouch(x.getMin(), x.getMax(), y.getMin(), y.getMax()) : null;
        if (pad != null) flags |= TOUCH;
        if (Build.VERSION.SDK_INT < 31) return;
        if (device.supportsSource(InputDevice.SOURCE_SENSOR)) try {
            manager = device.getSensorManager();
            accel = manager.getDefaultSensor(Sensor.TYPE_ACCELEROMETER);
            gyro = manager.getDefaultSensor(Sensor.TYPE_GYROSCOPE);
            if (accel != null) flags |= ACCEL;
            if (gyro != null) flags |= GYRO;
        } catch (SecurityException | IllegalArgumentException | IllegalStateException | UnsupportedOperationException e) {
            Log.w("iDroid", "Controller sensors unavailable", e);
        }
        if (nintendo) return;
        try {
            for (Light light : device.getLightsManager().getLights())
                if (light.getType() == Light.LIGHT_TYPE_INPUT && light.hasRgbControl()) flags |= RGB;
        } catch (SecurityException | IllegalArgumentException | IllegalStateException | UnsupportedOperationException e) {
            Log.w("iDroid", "Controller light query unavailable", e);
        }
    }

    int flags() { return flags; }

    synchronized void start(PanelLink link) {
        active = link;
        listen();
    }

    synchronized void motionEnabled(boolean value) {
        enabled = value;
        listen();
    }

    synchronized void stop(PanelLink link) {
        active = null;
        if (link == null) enabled = true; // disconnected, not just focus loss
        listen();
        if (pad != null && pad.clear() && link != null) link.gamepadTouch(0, slot, 0, 0, 0, 0, 0);
    }

    private void listen() {
        boolean want = enabled && active != null && (flags & (ACCEL | GYRO)) != 0;
        if (want == listening) return;
        listening = want;
        try {
            if (want) {
                if (accel != null && !manager.registerListener(this, accel, 10000, handler))
                    Log.w("iDroid", "Controller accelerometer registration declined");
                if (gyro != null && !manager.registerListener(this, gyro, 10000, handler))
                    Log.w("iDroid", "Controller gyroscope registration declined");
            } else manager.unregisterListener(this);
        } catch (SecurityException | IllegalArgumentException | IllegalStateException | UnsupportedOperationException e) {
            Log.w("iDroid", "Controller sensor registration failed", e);
        }
    }

    @Override public synchronized void onSensorChanged(SensorEvent e) {
        if (!listening || active == null || e.values.length < 3) return;
        boolean acceleration = e.sensor.getType() == Sensor.TYPE_ACCELEROMETER;
        float scale = acceleration ? -1f / SensorManager.GRAVITY_EARTH : 1f;
        long nanos = e.timestamp - (SystemClock.elapsedRealtimeNanos() - System.nanoTime());
        GamepadInput.motionAxes(nintendo, scale, e.values, xyz);
        active.gamepadSensor(nanos, slot, acceleration ? 1 : 2, xyz[0], xyz[1], xyz[2]);
    }

    @Override public void onAccuracyChanged(Sensor sensor, int accuracy) { }

    boolean touchKey(PanelLink link, KeyEvent e) {
        if (!sony || pad == null || (e.getScanCode() != 0x110 && e.getKeyCode() != KeyEvent.KEYCODE_BUTTON_1)) return false;
        if (e.getAction() == KeyEvent.ACTION_DOWN || e.getAction() == KeyEvent.ACTION_UP) {
            pad.key = e.getAction() == KeyEvent.ACTION_DOWN;
            send(link, e.getEventTime() * 1_000_000L);
        }
        return true;
    }

    boolean touch(PanelLink link, MotionEvent e) {
        if (pad == null || !e.isFromSource(InputDevice.SOURCE_TOUCHPAD)) return false;
        int action = e.getActionMasked();
        if (action == MotionEvent.ACTION_CANCEL) {
            pad.clear();
            link.gamepadTouch(PanelView.timeOf(e), slot, 0, 0, 0, 0, 0);
            return true;
        }
        if (action == MotionEvent.ACTION_DOWN) pad.liftAll();
        pad.button = (e.getButtonState() & MotionEvent.BUTTON_PRIMARY) != 0;
        boolean up = action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_POINTER_UP;
        if (action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_POINTER_DOWN || up
                || action == MotionEvent.ACTION_MOVE) {
            for (int h = 0; h <= e.getHistorySize(); ++h) {
                boolean last = h == e.getHistorySize();
                for (int i = 0; i < e.getPointerCount(); ++i) {
                    int id = e.getPointerId(i);
                    if (last && up && i == e.getActionIndex()) pad.lift(id);
                    else pad.position(id, last ? e.getX(i) : e.getHistoricalX(i, h),
                            last ? e.getY(i) : e.getHistoricalY(i, h));
                }
                if (last && action == MotionEvent.ACTION_UP) pad.liftAll();
                send(link, last ? PanelView.timeOf(e) : PanelView.timeOf(e, h));
            }
        } else send(link, PanelView.timeOf(e));
        return true;
    }

    private void send(PanelLink link, long nanos) {
        if (pad.changed()) link.gamepadTouch(nanos, slot, pad.mask(), pad.x[0], pad.y[0], pad.x[1], pad.y[1]);
    }
}
