// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.hardware.BatteryState;
import android.hardware.lights.Light;
import android.hardware.lights.LightState;
import android.hardware.lights.LightsManager;
import android.hardware.lights.LightsRequest;
import android.os.Build;
import android.os.CombinedVibration;
import android.os.Handler;
import android.os.SystemClock;
import android.os.VibrationEffect;
import android.os.Vibrator;
import android.os.VibratorManager;
import android.util.Log;
import android.view.InputDevice;
import android.view.InputEvent;
import android.view.KeyEvent;
import android.view.MotionEvent;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.concurrent.Executor;
import java.util.concurrent.Executors;

import static dev.idroid.panel.GamepadPairing.SLOTS;

/** The panel's controllers. A slot owns both directions of the link. Keep the slots
 * across Activity stops, but never carry held controls or outputs to a new link. */
final class Gamepad {
    private static final int BATTERY_INTERVAL_MS = 60_000;
    private static final int PULSE_MS = 35;
    private static final int PADDLES = 1 << 5, FUSED = 1 << 6;
    private static final int[] EXTRA_KEYS = {KeyEvent.KEYCODE_BUTTON_1, KeyEvent.KEYCODE_BUTTON_2,
            KeyEvent.KEYCODE_BUTTON_3, KeyEvent.KEYCODE_BUTTON_4};

    private final Handler handler;
    private final Runnable batteries = () -> publish(false);
    private final Runnable rumbleFrame = this::flushRumble;
    private long scheduledAt;
    private PanelLink link;
    private Slot[] slots;  // null on the watch and Mac
    private boolean online, focused;

    Gamepad(Handler handler) {
        this.handler = handler;
    }

    static boolean controller(InputDevice d) {
        // Some keyboards and mice advertise game controls but have no controller number.
        if (d == null || d.isVirtual() || d.getControllerNumber() <= 0 || (Build.VERSION.SDK_INT >= 27 && !d.isEnabled())) return false;
        if (d.supportsSource(InputDevice.SOURCE_GAMEPAD)) return true;
        if (!d.supportsSource(InputDevice.SOURCE_JOYSTICK)) return false;
        return !MouseState.mouseSource(d.getSources()) || (d.getMotionRange(MotionEvent.AXIS_X, InputDevice.SOURCE_JOYSTICK) != null
                && d.getMotionRange(MotionEvent.AXIS_Y, InputDevice.SOURCE_JOYSTICK) != null);
    }

    private static Slot find(Slot[] slots, int id) {
        for (Slot s : slots) if (s != null && s.pad(id) != null) return s;
        return null;
    }

    private static Slot[] devices(Slot[] previous, Handler handler) {
        List<GamepadPairing.Device> pool = new ArrayList<>();
        int[] ids = InputDevice.getDeviceIds();
        Arrays.sort(ids);
        for (int id : ids) {
            InputDevice d = InputDevice.getDevice(id);
            if (controller(d)) pool.add(new GamepadPairing.Device(d));
        }
        GamepadPairing[] old = null;
        if (previous != null) {
            old = new GamepadPairing[SLOTS];
            for (int i = 0; i < SLOTS; i++) if (previous[i] != null) old[i] = previous[i].pair;
        }
        GamepadPairing[] groups = GamepadPairing.assign(pool, old);
        Slot[] next = new Slot[SLOTS];
        for (int i = 0; i < SLOTS; i++) {
            GamepadPairing pair = groups[i];
            if (pair == null) continue;
            if (old != null && old[i] == pair && GamepadPairing.sameSources(
                    previous[i].first.device.getSources(), pair.first.input.getSources())) {
                Slot s = previous[i];
                s.first.refresh(pair.first.input);
                if (s.right != null) s.right.refresh(pair.right.input);
                next[i] = s;
            } else next[i] = new Slot(i, pair, handler);
        }
        return next;
    }

    // Public InputDevice doesn't tell Bluetooth from USB. A battery isn't proof
    // of either transport. IDGD encodes percent + 1 if known, otherwise zero.
    private static int battery(InputDevice d) {
        if (Build.VERSION.SDK_INT >= 31) {
            try {
                BatteryState battery = d.getBatteryState();
                if (battery.isPresent()) {
                    float capacity = battery.getCapacity();
                    if (capacity >= 0 && capacity <= 1) return 1 + Math.round(100 * capacity);
                }
            } catch (SecurityException | IllegalArgumentException | IllegalStateException | UnsupportedOperationException e) {
                // The input device can disappear between enumeration and the battery query.
            }
        }
        return 0;
    }

    static void bootArguments(List<String> cmd) {
        for (Slot s : devices(null, null)) if (s != null) {
            cmd.add("--gamepad");
            cmd.add(Integer.toString(s.index));
            cmd.add(Integer.toString(s.pair.vendor()));
            cmd.add(Integer.toString(s.pair.product()));
            cmd.add(Integer.toString(s.flags()));
            cmd.add(s.pair.uuid);
            cmd.add(s.pair.name());
        }
    }

    synchronized void devicesChanged() {
        Slot[] next = devices(slots, handler);
        if (slots != null) for (Slot old : slots) {
            if (old == null || next[old.index] == old) continue;
            // Detach releases the old guest queue. Surviving halves keep their physical state.
            old.extras.stop(null);
            old.closeOutputs(false);
            if (online) link.gamepadDevice(old.index, 0, 0, null, null, 0);
        }
        slots = next;
        publish(false);
    }

    /** Android doesn't notify the input device listener of every battery change.
     * Refresh only while foregrounded, and don't reattach for a changed reading. */
    private synchronized void publish(boolean snapshot) {
        handler.removeCallbacks(batteries);
        if (!online) return;
        boolean attached = false;
        for (int i = 0; i < SLOTS; i++) {
            Slot s = slots[i];
            if (s == null) {
                // Even an empty slot may have had a controller at boot.
                if (snapshot) link.gamepadDevice(i, 0, 0, null, null, 0);
                continue;
            }
            attached = true;
            int flags = s.flags();
            if (snapshot || flags != s.sentFlags) s.publish(link, flags);
            if (focused) s.extras.start(link);
        }
        if (attached && focused && Build.VERSION.SDK_INT >= 31) handler.postDelayed(batteries, BATTERY_INTERVAL_MS);
    }

    // PanelLink calls us without its lock. A retiring reader cannot close a newer link.
    synchronized void bind(PanelLink panel) {
        if (online) disconnected(link);
        link = panel;
    }

    synchronized void connected(PanelLink source) {
        if (source != link || slots == null) return;
        slots = devices(slots, handler);
        online = true;
        publish(true);
    }

    synchronized void disconnected(PanelLink source) {
        if (source != link || !online) return;
        online = false;
        handler.removeCallbacks(batteries);
        cancelFrame();
        for (Slot s : slots) if (s != null) {
            s.release(null);
            s.closeOutputs(false);
            s.playerMask = s.rgb = -1;
        }
    }

    synchronized void focus(boolean active) {
        if (focused == active) return;
        focused = active;
        if (!online) return;
        if (active) publish(false);
        else {
            handler.removeCallbacks(batteries);
            cancelFrame();
        }
        for (Slot s : slots) if (s != null) {
            if (!active) {
                s.release(link);
                s.closeOutputs(true);
            } else {
                if (s.playerMask >= 0 || s.rgb >= 0) s.playerLights();
                if (s.first.output.resume()) scheduleFrame(SystemClock.uptimeMillis());
                if (s.right != null && s.right.output.resume()) scheduleFrame(SystemClock.uptimeMillis());
            }
        }
    }

    private Slot feedback(PanelLink source, int id) {
        int index = id & 255;
        if (source != link || !online || index >= SLOTS) return null;
        Slot s = slots[index];
        return s != null && s.feedbackId == id ? s : null;
    }

    synchronized void playerLights(PanelLink source, int id, int mask) {
        Slot s = feedback(source, id);
        if (s == null) return;
        s.playerMask = mask & 15;
        if (focused) s.playerLights();
    }

    synchronized void color(PanelLink source, int id, int rgb) {
        Slot s = feedback(source, id);
        if (s == null) return;
        s.rgb = rgb & 0xffffff;
        if (focused) s.playerLights();
    }

    synchronized void motionEnabled(PanelLink source, int id, boolean enabled) {
        Slot s = feedback(source, id);
        if (s != null) s.extras.motionEnabled(enabled);
    }

    synchronized void vibrate(PanelLink source, int id, int motors, int pulse) {
        Slot s = feedback(source, id);
        if (s == null) return;
        if (s.first.channels == 0 && (s.right == null || s.right.channels == 0)) return;
        if (s.right == null) s.first.output.offer(motors, pulse);
        else {
            if (s.first.channels != 0) s.first.output.offer(GamepadPairing.motors(motors, false), GamepadPairing.pulse(pulse, false));
            if (s.right.channels != 0) s.right.output.offer(GamepadPairing.motors(motors, true), GamepadPairing.pulse(pulse, true));
        }
        if (focused) scheduleFrame(SystemClock.uptimeMillis() + GamepadRumble.FRAME_MS);
    }

    private void scheduleFrame(long at) {
        if (scheduledAt != 0 && scheduledAt <= at) return;
        if (scheduledAt != 0) handler.removeCallbacks(rumbleFrame);
        scheduledAt = handler.postAtTime(rumbleFrame, at) ? at : 0;
    }

    // Submit at most one combined effect per controller per frame. Never block
    // the panel reader on one Android vibrator service call per motor sample.
    private synchronized void flushRumble() {
        scheduledAt = 0;
        long now = SystemClock.uptimeMillis(), next = Long.MAX_VALUE;
        for (Slot s : slots) if (s != null) {
            next = Math.min(next, s.first.output.flush(s.first, now));
            if (s.right != null) next = Math.min(next, s.right.output.flush(s.right, now));
        }
        if (next != Long.MAX_VALUE) scheduleFrame(next);
    }

    private void cancelFrame() {
        handler.removeCallbacks(rumbleFrame);
        scheduledAt = 0;
    }

    private Slot target(InputEvent event) {
        if (slots == null) return null;
        Slot s = find(slots, event.getDeviceId());
        if (s != null) return s;
        InputDevice device = event.getDevice();
        if (!controller(device)) return null;
        // The first event can precede the listener. A Joy-Con can complete a
        // pair even when all four logical slots are occupied.
        int side = GamepadPairing.Device.side(device.getVendorId(), device.getProductId(), device.getName());
        for (Slot pad : slots) if (pad == null || pad.missing() || pad.accepts(side)) {
            devicesChanged();
            return find(slots, event.getDeviceId());
        }
        return null;
    }

    synchronized boolean touch(MotionEvent e) {
        if (!online || !focused) return false;
        Slot s = target(e);
        return s != null && s.extras.touch(link, e);
    }

    synchronized boolean key(KeyEvent e) {
        Slot s = target(e);
        if (s == null) return false;
        if (online && focused && s.extras.touchKey(link, e)) return true;
        Pad pad = s.pad(e.getDeviceId());
        InputDevice d = pad.device;
        int code = e.getKeyCode(), scan = e.getScanCode();
        if (!GamepadInput.keySource(e.getSource(), d.getKeyboardType(), code, scan)) return false;
        // A distinct grip scan wins even when Android aliases it to a face key.
        int bit = pad.paddleCandidate ? GamepadInput.paddle(d.getVendorId(), d.getProductId(), code, scan) : 0;
        if (bit == 0) {
            bit = GamepadInput.button(code, scan, pad.nintendo);
            if (bit == 0 && code != KeyEvent.KEYCODE_BUTTON_L2 && code != KeyEvent.KEYCODE_BUTTON_R2) return false;
        } else if (!pad.paddles) {
            // Some Android keylayouts deliver a scan without advertising
            // its key code through InputDevice.hasKeys(). Publish it first.
            pad.paddles = true;
            if (online) s.publish(link, s.sentFlags | PADDLES);
        }
        boolean down = e.getAction() == KeyEvent.ACTION_DOWN;
        if (!online || !focused || (down ? e.getRepeatCount() != 0 : e.getAction() != KeyEvent.ACTION_UP)) return true;
        GamepadInput.Controls c = pad.controls;
        if (bit != 0) {
            if (down) c.keys |= bit;
            else c.keys &= ~bit;
        } else if (code == KeyEvent.KEYCODE_BUTTON_L2) c.l2 = down && pad.input().digitalLeft();
        else c.r2 = down && pad.input().digitalRight();
        s.send(link, e.getEventTime() * 1_000_000L);
        return true;
    }

    synchronized boolean motion(MotionEvent e) {
        if (!GamepadInput.motionSource(e.getSource()) || e.getActionMasked() != MotionEvent.ACTION_MOVE) return false;
        Slot s = target(e);
        if (s == null) return false;
        if (!online || !focused) return true;
        Pad pad = s.pad(e.getDeviceId());
        GamepadInput input = pad.input();
        for (int h = 0; h < e.getHistorySize(); h++) {
            pad.sample(e, h, input);
            s.send(link, PanelView.timeOf(e, h));
        }
        pad.sample(e, -1, input);
        s.send(link, PanelView.timeOf(e));
        return true;
    }

    private static final class Slot {
        final GamepadInput.Report report = new GamepadInput.Report();
        final int index, feedbackId;
        final GamepadPairing pair;
        final Pad first, right;
        final GamepadExtras extras;
        int sentFlags, playerMask = -1, rgb = -1;

        Slot(int index, GamepadPairing pair, Handler handler) {
            this.index = index;
            feedbackId = GamepadPairing.nextFeedbackId(index);
            this.pair = pair;
            first = new Pad(pair.first);
            right = pair.right == null ? null : new Pad(pair.right);
            extras = new GamepadExtras(first.device, index, handler);
        }

        Pad pad(int id) {
            if (first.device.getId() == id) return first;
            return right != null && right.device.getId() == id ? right : null;
        }

        boolean missing() {
            return InputDevice.getDevice(pair.first.id) == null || (right != null && InputDevice.getDevice(pair.right.id) == null);
        }

        boolean accepts(int side) {
            return side != 0 && right == null && pair.first.side() != 0 && side != pair.first.side();
        }

        int flags() {
            int level = battery(first.device);
            if (right != null) level = GamepadPairing.battery(level, battery(right.device));
            int channels = right == null ? first.channels : Math.min(first.channels, 1) + Math.min(right.channels, 1);
            return 1 | (level << 16) | (right != null ? FUSED : 0) | (first.paddles ? PADDLES : 0) | extras.flags()
                    | (1 << 9) | (channels << 10);
        }

        void publish(PanelLink link, int flags) {
            link.gamepadDevice(feedbackId, pair.vendor(), pair.product(), pair.name(), pair.uuid, flags);
            sentFlags = flags;
            send(link, 0);
        }

        void release(PanelLink link) {
            extras.stop(link);
            first.controls.clear();
            if (right != null) right.controls.clear();
            send(link, 0);
        }

        void send(PanelLink link, long nanos) {
            if (report.update(first.controls, right == null ? null : right.controls) && link != null)
                link.gamepad(nanos, index, report.buttons, report.lx, report.ly, report.rx, report.ry, report.lt, report.rt);
        }

        void playerLights() {
            first.playerLights(playerMask, rgb);
            if (right != null) right.playerLights(playerMask, rgb);
        }

        void closeOutputs(boolean keepLevels) {
            first.closeOutputs(keepLevels);
            if (right != null) right.closeOutputs(keepLevels);
        }
    }

    private static final class Pad implements GamepadRumble.Sink {
        final GamepadRumble output = new GamepadRumble();
        final GamepadInput.Controls controls;
        final boolean nintendo;
        InputDevice device;
        GamepadInput input;
        boolean paddleCandidate, paddles;
        // Some controllers hold Android's setLightStates Binder call for seconds.
        // Serialize session changes across re-pairing and coalesce pending writes.
        private static final Executor lightsWorker = Executors.newSingleThreadExecutor(r -> new Thread(r, "pad-lights"));
        private LightsManager.LightsSession lights;  // lightsWorker only
        private InputDevice lightDevice;
        private int requestedPlayer = -1, requestedColor = -1;
        private boolean queued;
        Vibrator motor;
        VibratorManager rumble;
        int[] ids;
        int channels;
        boolean playing;

        Pad(GamepadPairing.Device d) {
            controls = d.controls;
            nintendo = GamepadInput.nintendo(d.vendor, d.product, d.name);
            refresh(d.input);
        }

        void refresh(InputDevice d) {
            if (device == d) return;
            device = d;
            configureMotors();
            input = null;  // refresh calibration on the next sample
            paddleCandidate = !nintendo && GamepadInput.paddleCandidate(d.getVendorId(), d.getKeyboardType(), d.getName());
            if (!paddleCandidate) paddles = false;
            else if (!paddles) try {
                for (boolean present : d.hasKeys(EXTRA_KEYS)) if (present) paddles = true;
            } catch (SecurityException | IllegalArgumentException | IllegalStateException | UnsupportedOperationException e) {
                // Hot-unplug can race the capability query. Events can still establish support.
            }
        }

        // A composite's pointer axes are not stick or trigger ranges. Resolve
        // the joystick collection once, not for every historical sample.
        GamepadInput input() {
            if (input == null) input = new GamepadInput(id -> {
                InputDevice.MotionRange r = device.getMotionRange(id, InputDevice.SOURCE_JOYSTICK);
                return r == null ? null : GamepadInput.range(id, r.getMin(), r.getMax(), r.getFlat());
            });
            controls.layout = input;
            return input;
        }

        private static float value(MotionEvent e, int h, int axis) {
            return h < 0 ? e.getAxisValue(axis) : e.getHistoricalAxisValue(axis, h);
        }

        private static float stick(MotionEvent e, int h, GamepadInput.Axis axis) {
            return axis == null ? 0 : axis.stick(value(e, h, axis.id));
        }

        private static float trigger(MotionEvent e, int h, GamepadInput.Axis axis) {
            return axis == null ? 0 : axis.trigger(value(e, h, axis.id));
        }

        void sample(MotionEvent e, int h, GamepadInput a) {
            controls.lx = stick(e, h, a.x);
            controls.ly = -stick(e, h, a.y);
            controls.rx = stick(e, h, a.rx);
            controls.ry = -stick(e, h, a.ry);
            controls.lt = Math.max(trigger(e, h, a.lt), trigger(e, h, a.brake));
            controls.rt = Math.max(trigger(e, h, a.rt), trigger(e, h, a.gas));
            float hx = stick(e, h, a.hatX), hy = stick(e, h, a.hatY);
            controls.hat = (hx < -0.5f ? GamepadInput.LEFT : hx > 0.5f ? GamepadInput.RIGHT : 0)
                    | (hy < -0.5f ? GamepadInput.UP : hy > 0.5f ? GamepadInput.DOWN : 0);
        }

        // Even closing a Switch light session can block InputManagerService
        // until Android's watchdog kills system_server. Don't open one at all.
        synchronized void playerLights(int playerMask, int rgb) {
            if (Build.VERSION.SDK_INT < 31 || nintendo || (requestedPlayer == playerMask && requestedColor == rgb)) return;
            requestedPlayer = playerMask;
            requestedColor = rgb;
            lightDevice = playerMask < 0 && rgb < 0 ? null : device;
            if (queued) return;
            queued = true;
            lightsWorker.execute(this::applyLights);
        }

        private void applyLights() {
            InputDevice target;
            int playerMask, rgb;
            synchronized (this) {
                queued = false;
                target = lightDevice;
                playerMask = requestedPlayer;
                rgb = requestedColor;
            }
            if (target == null) {
                closeLights();
                return;
            }
            try {
                LightsManager manager = target.getLightsManager();
                LightsRequest.Builder request = null;
                int player = playerMask <= 0 ? 0 : Integer.numberOfTrailingZeros(playerMask) + 1;
                for (Light light : manager.getLights()) {
                    LightState state;
                    if (light.getType() == Light.LIGHT_TYPE_PLAYER_ID && playerMask >= 0) {
                        state = new LightState.Builder().setPlayerId(player).build();
                    } else if (light.getType() == Light.LIGHT_TYPE_INPUT && rgb >= 0 && light.hasRgbControl()) {
                        state = new LightState.Builder().setColor(0xff000000 | rgb).build();
                    } else continue;
                    if (request == null) request = new LightsRequest.Builder();
                    request.addLight(light, state);
                }
                if (request == null) return;
                if (lights == null) lights = manager.openSession();
                lights.requestLights(request.build());
            } catch (SecurityException | IllegalArgumentException | IllegalStateException | UnsupportedOperationException e) {
                Log.w("iDroid", "Controller lights unavailable", e);
                closeLights();
            }
        }

        private void configureMotors() {
            try {
                VibratorManager manager = Build.VERSION.SDK_INT >= 31 ? device.getVibratorManager() : null;
                int[] available = manager == null ? null : manager.getVibratorIds();
                int count = available == null ? 0 : available.length;
                Vibrator single = count >= 2 ? null : count == 1 ? manager.getVibrator(available[0]) : device.getVibrator();
                int next = count >= 4 ? 4 : count >= 2 ? 2 : single.hasVibrator() ? 1 : 0;
                if (GamepadRumble.sameMotors(channels, ids, next, available)) return;
                cancelRumble();
                output.reset();
                channels = next;
                ids = available;
                rumble = next >= 2 ? manager : null;
                motor = single;
            } catch (SecurityException | IllegalArgumentException | IllegalStateException | UnsupportedOperationException e) {
                Log.w("iDroid", "Controller motor discovery unavailable", e);
                cancelRumble();
                output.reset();
                channels = 0;
            }
        }

        @Override public void play(int motors, int pulses) {
            if (motors == 0 && pulses == 0) {
                cancelRumble();
                return;
            }
            try {
                if (channels >= 2) {
                    CombinedVibration.ParallelCombination all = CombinedVibration.startParallel();
                    for (int i = 0; i < channels; i++) all.addVibrator(ids[i], effect(motors, pulses, i, channels));
                    rumble.vibrate(all.combine());
                } else if (channels == 1) motor.vibrate(effect(motors, pulses, 0, 1));
                playing = true;
            } catch (SecurityException | IllegalArgumentException | IllegalStateException | UnsupportedOperationException e) {
                Log.w("iDroid", "Controller rumble unavailable", e);
                cancelRumble();
            }
        }

        // A bounded effect cannot get stuck if the app stops receiving callbacks.
        // Keep the same segment timings on all channels, including silent ones.
        private static VibrationEffect effect(int motors, int pulses, int index, int count) {
            int level = GamepadRumble.amplitude(motors, index, count);
            int first = Math.max(level, GamepadRumble.amplitude(pulses, index, count));
            int duration = GamepadRumble.DURATION_MS;
            if (pulses != 0 && motors != 0)
                return VibrationEffect.createWaveform(new long[] {PULSE_MS, duration - PULSE_MS}, new int[] {first, level}, -1);
            duration = motors == 0 ? PULSE_MS : duration;
            if (first != 0) return VibrationEffect.createOneShot(duration, first);
            return VibrationEffect.createWaveform(new long[] {duration}, new int[] {0}, -1);
        }

        private void cancelRumble() {
            if (!playing) return;
            playing = false;
            try {
                if (rumble != null) rumble.cancel();
                else if (motor != null) motor.cancel();
            } catch (SecurityException | IllegalArgumentException | IllegalStateException | UnsupportedOperationException e) {
                Log.w("iDroid", "Cannot stop controller rumble", e);
            }
        }

        private void closeLights() {
            if (lights == null) return;
            try { lights.close(); }
            catch (SecurityException | IllegalArgumentException | IllegalStateException | UnsupportedOperationException e) {
                Log.w("iDroid", "Cannot release controller lights", e);
            }
            lights = null;
        }

        void closeOutputs(boolean keepLevels) {
            if (!keepLevels) output.reset();
            cancelRumble();
            playerLights(-1, -1);
        }
    }
}
