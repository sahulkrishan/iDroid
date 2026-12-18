// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;

import java.nio.charset.StandardCharsets;
import java.util.List;
import java.util.UUID;

/** Main-thread state of the panel's mice. Only Android constants here, so the same
 * event sequences can be exercised on a host JVM. A slot belongs to one Android id,
 * not a VID/PID, and has no relationship to the slots of a composite's keyboard. */
final class MouseState {
    private static final int SLOTS = 8;
    private static final int MOTION_BUTTONS = MotionEvent.BUTTON_PRIMARY | MotionEvent.BUTTON_SECONDARY
            | MotionEvent.BUTTON_TERTIARY | MotionEvent.BUTTON_BACK | MotionEvent.BUTTON_FORWARD;

    static boolean mouseSource(int sources) {
        return (sources & InputDevice.SOURCE_MOUSE) == InputDevice.SOURCE_MOUSE
                || (sources & InputDevice.SOURCE_MOUSE_RELATIVE) == InputDevice.SOURCE_MOUSE_RELATIVE;
    }

    // Unlike a device's combined capabilities, this is the source of one
    // event. A composite's touch and joystick axes must stay on their paths.
    static boolean mouseEventSource(int source) {
        return source == InputDevice.SOURCE_MOUSE || source == InputDevice.SOURCE_MOUSE_RELATIVE;
    }

    static final class Device {
        final int id, vendor, product;
        final String descriptor, name;
        String uuid;
        private int keys, buttons;
        // A typing keyboard can advertise a mouse collection just for macros.
        // A mouse with media keys is non-alphabetic, even if named "Keyboard".
        private final boolean keyboard;
        private boolean published, positioned;
        private float lastX, lastY;

        // InputDevice lists wheel axes but has no mouse button count. Expose
        // the five standard MotionEvent bits and learn extra BTN_* scans.
        private int buttonCount = 5;
        private boolean vertical, horizontal;

        int flags() {
            return 1 | (vertical ? 0x20 : 0) | (horizontal ? 0x40 : 0) | buttonCount << 8;
        }

        Device(int id, int vendor, int product, String descriptor, String name, int keyboardType,
               boolean vertical, boolean horizontal) {
            this.vertical = vertical;
            this.horizontal = horizontal;
            keyboard = keyboardType == InputDevice.KEYBOARD_TYPE_ALPHABETIC;
            published = !keyboard;
            this.id = id;
            this.vendor = vendor;
            this.product = product;
            this.descriptor = descriptor;
            this.name = name;
        }

        private boolean same(Device d) {
            return id == d.id && keyboard == d.keyboard && vendor == d.vendor && product == d.product
                    && descriptor.equals(d.descriptor) && name.equals(d.name);
        }
    }

    interface Output {
        void mouseDevice(int slot, Device device);
        void mouseReport(long nanos, int slot, int buttons, float dx, float dy, float sx, float sy);
    }

    private final Output out;
    private Device[] slots = new Device[SLOTS];
    private boolean online, focused;

    MouseState(Output out) {
        this.out = out;
    }

    boolean active() { return online && focused; }

    // Capture belongs to the window, not the socket. Hide the host pointer
    // during boot/reconnect, but never deliver samples until the link is ready.
    boolean shouldCapture() {
        if (!focused) return false;
        for (Device d : slots) if (d != null && d.published) return true;
        return false;
    }

    int slot(int id) {
        for (int i = 0; i < SLOTS; i++) if (slots[i] != null && slots[i].id == id) return i;
        return -1;
    }

    // Android can assign the same descriptor to several connected devices. Reserve
    // surviving identities first, so removing one never renumbers or releases another.
    private static String identity(Device[] slots, String descriptor) {
        for (int n = 0; ; n++) {
            String key = "mouse\0" + descriptor + "\0" + n;
            String uuid = UUID.nameUUIDFromBytes(key.getBytes(StandardCharsets.UTF_8)).toString();
            boolean used = false;
            for (Device d : slots) if (d != null && uuid.equals(d.uuid)) used = true;
            if (!used) return uuid;
        }
    }

    /** Input devices sorted by Android id, as at boot. Only actual hotplug/identity
     * changes affect the inventory; capture switches MOUSE to MOUSE_RELATIVE. */
    private static Device[] inventory(List<Device> devices, Device[] previous) {
        Device[] next = new Device[SLOTS];
        if (previous != null) for (int i = 0; i < SLOTS; i++) {
            Device old = previous[i];
            if (old == null || !old.published) continue;
            for (Device d : devices) if (old.same(d)) { next[i] = old; break; }
        }
        // Dormant collections must not displace real mice, including the eighth.
        int free = 0;
        for (int pass = 0; pass < 2; pass++) for (Device d : devices) {
            if (d.published != (pass == 0)) continue;
            while (free < SLOTS && next[free] != null) free++;
            if (free == SLOTS) break;
            boolean present = false;
            for (Device s : next) if (s != null && s.id == d.id) present = true;
            if (present) continue;
            d.uuid = identity(next, d.descriptor);
            next[free++] = d;
        }
        return next;
    }

    static void bootArguments(List<String> cmd, List<Device> devices) {
        Device[] slots = inventory(devices, null);
        for (int i = 0; i < SLOTS; i++) {
            Device d = slots[i];
            if (d == null || !d.published) continue;
            cmd.add("--mouse");
            cmd.add(Integer.toString(i));
            cmd.add(Integer.toString(d.vendor));
            cmd.add(Integer.toString(d.product));
            cmd.add(Integer.toString(d.flags()));
            cmd.add(d.uuid);
            cmd.add(d.name);
        }
    }

    void devicesChanged(List<Device> devices) {
        Device[] next = inventory(devices, slots);
        for (int i = 0; i < SLOTS; i++) {
            if (slots[i] == next[i]) continue;
            if (slots[i] != null && slots[i].published) {
                release(i);
                if (online) out.mouseDevice(i, null);
            }
            if (online && next[i] != null && next[i].published) out.mouseDevice(i, next[i]);
        }
        slots = next;
    }

    void connect(boolean connected) {
        online = connected;
        if (!online) reset();
        // Even an empty slot may have had a boot device before the panel connected.
        else for (int i = 0; i < SLOTS; i++) {
            Device d = slots[i];
            out.mouseDevice(i, d != null && d.published ? d : null);
        }
    }

    void focus(boolean active) {
        if (focused && !active) reset();
        focused = active;
    }

    void reset() {
        for (int i = 0; i < SLOTS; i++) if (slots[i] != null) release(i);
    }

    private void release(int i) {
        Device d = slots[i];
        if (online && d.buttons != 0) out.mouseReport(0, i, 0, 0, 0, 0, 0);
        d.keys = d.buttons = 0;
        d.positioned = false;
    }

    // Mouse keys can also arrive as KeyEvents. Never reinterpret a keyboard's Back
    // key just because another function on the same device is a mouse.
    static int button(int source, int code, int scan) {
        boolean mouse = mouseEventSource(source);
        // Some key layouts deliver BTN_MOUSE scans through the keyboard mapper.
        // PanelView additionally requires a registered mouse with this device id.
        if (!mouse) {
            if (source != InputDevice.SOURCE_KEYBOARD) return 0;
            if (code != KeyEvent.KEYCODE_UNKNOWN && code != KeyEvent.KEYCODE_BACK && code != KeyEvent.KEYCODE_FORWARD
                    && (code < KeyEvent.KEYCODE_BUTTON_1 || code > KeyEvent.KEYCODE_BUTTON_16)) return 0;
        }
        // BTN_LEFT..BTN_EXTRA have fixed positions. BTN_FORWARD/BACK may be
        // aliases of the side buttons rather than distinct sixth/seventh keys.
        if (scan >= 0x110 && scan <= 0x114) return 1 << (scan - 0x110);
        if (code == KeyEvent.KEYCODE_BACK && (mouse || scan == 0x116)) return MotionEvent.BUTTON_BACK;
        if (code == KeyEvent.KEYCODE_FORWARD && (mouse || scan == 0x115)) return MotionEvent.BUTTON_FORWARD;
        return scan >= 0x115 && scan <= 0x117 ? 1 << (scan - 0x110) : 0;
    }

    void key(long nanos, int i, int bit, boolean down) {
        if (!active()) return;
        Device d = slots[i];
        d.keys = down ? d.keys | bit : d.keys & ~bit;
        emit(nanos, i, down ? d.buttons | bit : d.buttons & ~bit, 0, 0, 0, 0);
    }

    // Android keeps the window in portrait. Rotate relative movement to the panel,
    // not absolute window coordinates or the logical H/V axes of a scroll wheel.
    static float panelX(int o, float x, float y) {
        return o == 3 ? -y : o == 4 ? y : o == 2 ? -x : x;
    }

    static float panelY(int o, float x, float y) {
        return o == 3 ? x : o == 4 ? -x : o == 2 ? -y : y;
    }

    void sample(long nanos, int i, int action, int button, int state, int orientation,
                boolean relative, float x, float y, float rx, float ry, float sx, float sy) {
        if (!active()) return;
        Device d = slots[i];
        if (action == MotionEvent.ACTION_CANCEL) { release(i); return; }
        if (action == MotionEvent.ACTION_HOVER_EXIT) { d.positioned = false; return; }
        if (action == MotionEvent.ACTION_HOVER_ENTER) d.positioned = false;
        // For simultaneous presses, Android may follow the complete DOWN mask
        // with an incremental BUTTON_PRESS mask for each individual button.
        if (action == MotionEvent.ACTION_BUTTON_PRESS) state |= d.buttons | button;
        if (action == MotionEvent.ACTION_BUTTON_RELEASE) state &= ~button;
        if (action != MotionEvent.ACTION_SCROLL) sx = sy = 0;

        // Android fans one hardware sample out as MOVE (or DOWN/UP), BUTTON_*,
        // and SCROLL, each with the same deltas. Only the motion owns movement.
        boolean move = action == MotionEvent.ACTION_MOVE || action == MotionEvent.ACTION_HOVER_MOVE
                || action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_UP;
        float dx = 0, dy = 0;
        if (move) {
            if (rx != 0 || ry != 0) { dx = rx; dy = ry; }
            else if (relative) { dx = x; dy = y; }
            else if (d.positioned) { dx = x - d.lastX; dy = y - d.lastY; }
        }
        if (relative) d.positioned = false;
        else if (move || action == MotionEvent.ACTION_HOVER_ENTER) {
            d.lastX = x;
            d.lastY = y;
            d.positioned = true;
        }
        // MotionEvent bits 5 and 6 are stylus buttons, not mouse buttons 6 and 7.
        int buttons = (state & MOTION_BUTTONS) | d.keys;
        emit(nanos, i, buttons, panelX(orientation, dx, dy), panelY(orientation, dx, dy), sx, sy);
    }

    private void emit(long nanos, int i, int buttons, float x, float y, float sx, float sy) {
        Device d = slots[i];
        if (d.buttons == buttons && x == 0 && y == 0 && sx == 0 && sy == 0) return;
        int previous = d.flags();
        d.buttonCount = Math.max(d.buttonCount, Integer.SIZE - Integer.numberOfLeadingZeros(buttons));
        d.vertical |= sy != 0;
        d.horizontal |= sx != 0;
        if (!d.published || previous != d.flags()) {
            d.published = true;
            out.mouseDevice(i, d);
        }
        d.buttons = buttons;
        out.mouseReport(nanos, i, buttons, x, y, sx, sy);
    }
}
