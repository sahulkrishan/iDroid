// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.List;

/** Host JVM: compile with Android's API jar for constants; no framework calls. */
public final class MouseStateTest implements MouseState.Output {
    final MouseState mouse = new MouseState(this);
    private final MouseState.Device[] devices = new MouseState.Device[8];
    private final List<String> events = new ArrayList<>();
    private int snapshot;

    private static void check(boolean condition, String message) {
        if (!condition) throw new AssertionError(message);
    }

    static MouseState.Device device(int id) {
        // Two composite receivers can have identical names, VID/PID and even descriptors.
        return new MouseState.Device(id, 123, 456, "shared descriptor", "Wireless Keyboard",
                InputDevice.KEYBOARD_TYPE_NON_ALPHABETIC, true, true);
    }

    @Override public void mouseDevice(int slot, MouseState.Device device) {
        devices[slot] = device;
        snapshot |= 1 << slot;
        events.add(slot + (device == null ? " detach" : " attach " + device.id));
    }

    @Override public void mouseReport(long time, int slot, int buttons, float dx, float dy, float sx, float sy) {
        String report = slot + " buttons " + buttons + " at " + time;
        if (dx != 0 || dy != 0) report += " move " + dx + "," + dy;
        if (sx != 0 || sy != 0) report += " scroll " + sx + "," + sy;
        events.add(report);
    }

    void expect(String... wanted) {
        check(events.equals(Arrays.asList(wanted)), "expected " + Arrays.toString(wanted) + ", received " + events);
        events.clear();
    }

    private void connect() {
        snapshot = 0;
        mouse.connect(true);
        check(snapshot == 255, "reconnect must also retire stale boot devices");
        events.clear();
    }

    MouseStateTest(MouseState.Device... inventory) {
        mouse.devicesChanged(Arrays.asList(inventory));
        connect();
        mouse.focus(true);
    }

    private static void routing() {
        int other = InputDevice.SOURCE_KEYBOARD | InputDevice.SOURCE_DPAD | InputDevice.SOURCE_JOYSTICK;
        check(!MouseState.mouseSource(other), "a joystick's axes are not mouse motion");
        check(!MouseState.mouseSource(InputDevice.SOURCE_TOUCHSCREEN), "shared pointer class is not a mouse");
        check(MouseState.mouseSource(other | InputDevice.SOURCE_MOUSE), "uncaptured composite");
        check(MouseState.mouseSource(other | InputDevice.SOURCE_MOUSE_RELATIVE), "captured composite");
        check(MouseState.button(InputDevice.SOURCE_KEYBOARD, KeyEvent.KEYCODE_BACK, 158) == 0,
                "a composite's keyboard Back must stay on the keyboard");
        check(MouseState.button(InputDevice.SOURCE_MOUSE, KeyEvent.KEYCODE_BACK, 0) == MotionEvent.BUTTON_BACK,
                "synthetic mouse Back must not navigate Home");
        check(MouseState.button(InputDevice.SOURCE_MOUSE, KeyEvent.KEYCODE_BACK, 0x111) == MotionEvent.BUTTON_SECONDARY,
                "physical right-click takes precedence over Android navigation codes");
        check(MouseState.button(InputDevice.SOURCE_MOUSE_RELATIVE, KeyEvent.KEYCODE_FORWARD, 0) == MotionEvent.BUTTON_FORWARD,
                "captured mouse Forward");
        check(MouseState.button(InputDevice.SOURCE_MOUSE, KeyEvent.KEYCODE_BACK, 0x116) == MotionEvent.BUTTON_BACK
                && MouseState.button(InputDevice.SOURCE_MOUSE, KeyEvent.KEYCODE_FORWARD, 0x115) == MotionEvent.BUTTON_FORWARD,
                "aliased side buttons must not turn into buttons 6 and 7");
        check(MouseState.button(InputDevice.SOURCE_GAMEPAD, KeyEvent.KEYCODE_BUTTON_8, 0x117) == 0
                && MouseState.button(InputDevice.SOURCE_JOYSTICK, KeyEvent.KEYCODE_UNKNOWN, 0x115) == 0
                && MouseState.button(InputDevice.SOURCE_TOUCHSCREEN, KeyEvent.KEYCODE_UNKNOWN, 0x116) == 0
                && MouseState.button(InputDevice.SOURCE_KEYBOARD, KeyEvent.KEYCODE_A, 0x117) == 0,
                "composite device scan collision");
    }

    private static MouseState.Device keyboard(int id) {
        return new MouseState.Device(id, 123, 456, "shared descriptor", "Wireless Keyboard",
                InputDevice.KEYBOARD_TYPE_ALPHABETIC, false, false);
    }

    private void composite() {
        List<String> args = new ArrayList<>();
        MouseState.bootArguments(args, Collections.singletonList(keyboard(12)));
        check(args.isEmpty() && devices[0] == null && !mouse.shouldCapture(), "typing keyboard published a mouse");
        hover(0, 30, 40);
        hover(0, 30, 40);
        mouse.key(1, 0, 1, false);
        mouse.sample(2, 0, MotionEvent.ACTION_MOVE, 0, 0, 1, true, 0, 0, 0, 0, 0, 0);
        expect();
        mouse.devicesChanged(Arrays.asList(keyboard(12), device(13)));
        expect("0 attach 13");
        mouse.devicesChanged(Collections.singletonList(keyboard(12)));
        expect("0 detach");
        check(!mouse.shouldCapture(), "keyboard kept capture after mouse removal");
        mouse.sample(3, 0, MotionEvent.ACTION_MOVE, 0, 0, 1, true, 2, -3, 0, 0, 0, 0);
        expect("0 attach 12", "0 buttons 0 at 3 move 2.0,-3.0");
        mouse.devicesChanged(Collections.singletonList(keyboard(12)));
        mouse.key(4, 0, 1, true);
        expect("0 buttons 1 at 4");
        mouse.devicesChanged(Collections.emptyList());
        expect("0 buttons 0 at 0", "0 detach");
        mouse.devicesChanged(Collections.singletonList(keyboard(14)));
        mouse.key(5, 0, 2, true);
        expect("0 attach 14", "0 buttons 2 at 5");
        mouse.devicesChanged(Collections.singletonList(keyboard(15)));
        mouse.sample(6, 0, MotionEvent.ACTION_SCROLL, 0, 0, 1, false, 0, 0, 0, 0, 0, -1);
        expect("0 buttons 0 at 0", "0 detach", "0 attach 15", "0 buttons 0 at 6 scroll 0.0,-1.0");
        List<MouseState.Device> full = new ArrayList<>();
        full.add(keyboard(16));
        for (int id = 20; id < 28; id++) full.add(device(id));
        mouse.devicesChanged(full);
        check(mouse.slot(16) == -1 && mouse.slot(27) == 7, "inactive keyboard displaced eighth mouse");
    }

    private void hotplug() {
        List<String> args = new ArrayList<>();
        MouseState.bootArguments(args, Arrays.asList(device(10), device(11)));
        String first = devices[0].uuid, second = devices[1].uuid;
        check(!first.equals(second), "identical devices must not share an identity");
        String flags = Integer.toString(5 << 8 | 0x61);
        check(args.equals(Arrays.asList("--mouse", "0", "123", "456", flags, first, "Wireless Keyboard",
                "--mouse", "1", "123", "456", flags, second, "Wireless Keyboard")), "boot and panel disagree: " + args);
        mouse.key(1, 0, 1, true);
        mouse.key(2, 1, 2, true);
        mouse.devicesChanged(Collections.singletonList(device(11)));
        expect("0 buttons 1 at 1", "1 buttons 2 at 2", "0 buttons 0 at 0", "0 detach");
        mouse.devicesChanged(Arrays.asList(device(11), device(12)));
        expect("0 attach 12");
        check(first.equals(devices[0].uuid) && second.equals(devices[1].uuid), "replug renumbered a survivor");
        mouse.key(3, mouse.slot(11), 4, true);
        expect("1 buttons 6 at 3");
        List<MouseState.Device> many = new ArrayList<>();
        for (int i = 11; i <= 18; ++i) many.add(device(i));
        mouse.devicesChanged(many);
        many.add(0, device(9));
        mouse.devicesChanged(many);
        check(mouse.slot(9) == -1 && mouse.slot(11) == 1, "late device displaced a live mouse");
        events.clear();
        many.remove(1); // unplug id 11; id 9 can now take its slot
        mouse.devicesChanged(many);
        expect("1 buttons 0 at 0", "1 detach", "1 attach 9");
    }

    private void relative() {
        // One physical sample can arrive as DOWN, BUTTON_PRESS and SCROLL. Movement,
        // button edge and fractional wheel must each be delivered once, not re-summed.
        mouse.sample(1000001, 0, MotionEvent.ACTION_DOWN, 0, 63, 3, true, 60, 90, 0.5f, -2, 1, 1);
        mouse.sample(1000001, 0, MotionEvent.ACTION_BUTTON_PRESS, 1, 31, 3, true, 60, 90, 0.5f, -2, 1, 1);
        mouse.sample(1000001, 0, MotionEvent.ACTION_SCROLL, 0, 31, 1, true, 60, 90, 0.5f, -2, -0.125f, 0.25f);
        mouse.sample(1000002, 0, MotionEvent.ACTION_MOVE, 0, 31, 4, true, 4, -6, 0, 0, 0, 0);
        mouse.sample(1000003, 0, MotionEvent.ACTION_BUTTON_RELEASE, 4, 31, 4, true, 4, -6, 0, 0, 0, 0);
        expect("0 buttons 31 at 1000001 move 2.0,0.5", "0 buttons 31 at 1000001 scroll -0.125,0.25",
                "0 buttons 31 at 1000002 move -6.0,-4.0", "0 buttons 27 at 1000003");
        mouse.sample(1000004, 0, MotionEvent.ACTION_CANCEL, 0, 31, 1, true, 5, 4, 0, 0, 0, 0);
        // Back and Forward may be delivered both as keys and in buttonState.
        mouse.key(5, 0, 8, true);
        mouse.sample(6, 0, MotionEvent.ACTION_BUTTON_PRESS, 8, 8, 1, true, 0, 0, 0, 0, 0, 0);
        mouse.sample(7, 0, MotionEvent.ACTION_MOVE, 0, 0, 2, true, 3, 4, 0, 0, 0, 0);
        mouse.sample(8, 0, MotionEvent.ACTION_BUTTON_RELEASE, 8, 0, 1, true, 0, 0, 0, 0, 0, 0);
        mouse.key(9, 0, 8, false);
        expect("0 buttons 0 at 0", "0 buttons 8 at 5", "0 buttons 8 at 7 move -3.0,-4.0", "0 buttons 0 at 9");
    }

    private void extraButtons() {
        int six = MouseState.button(InputDevice.SOURCE_MOUSE, KeyEvent.KEYCODE_UNKNOWN, 0x115);
        int seven = MouseState.button(InputDevice.SOURCE_MOUSE_RELATIVE, KeyEvent.KEYCODE_UNKNOWN, 0x116);
        int eight = MouseState.button(InputDevice.SOURCE_KEYBOARD, KeyEvent.KEYCODE_BUTTON_8, 0x117);
        mouse.key(1, 0, six, true);
        mouse.key(2, 0, seven, true);
        mouse.key(3, 0, eight, true);
        mouse.sample(4, 0, MotionEvent.ACTION_MOVE, 0, 31, 1, true, 1, 0, 0, 0, 0, 0);
        mouse.key(5, 0, seven, false);
        mouse.sample(6, 0, MotionEvent.ACTION_MOVE, 0, MotionEvent.BUTTON_STYLUS_SECONDARY, 1, true, 0, 0, 0, 0, 0, 0);
        mouse.focus(false);
        check(devices[0].flags() == (8 << 8 | 0x61), "extra buttons must survive key-up");
        expect("0 attach 10", "0 buttons 32 at 1", "0 attach 10", "0 buttons 96 at 2", "0 attach 10",
                "0 buttons 224 at 3", "0 buttons 255 at 4 move 1.0,0.0",
                "0 buttons 191 at 5", "0 buttons 160 at 6", "0 buttons 0 at 0");
    }

    private void hover(int slot, float x, float y) {
        mouse.sample(10, slot, MotionEvent.ACTION_HOVER_MOVE, 0, 0, 1, false, x, y, 0, 0, 0, 0);
    }

    private void lifecycle() {
        hover(0, 300, 400);
        hover(1, 50, 60);
        hover(0, 302, 397);
        hover(1, 48, 66);
        expect("0 buttons 0 at 10 move 2.0,-3.0", "1 buttons 0 at 10 move -2.0,6.0");
        mouse.key(11, 0, 16, true);
        mouse.focus(false);
        check(!mouse.shouldCapture(), "background window retained pointer capture");
        mouse.key(12, 0, 1, true);
        hover(1, 12, 12);
        mouse.focus(true);
        hover(1, 200, 200);
        expect("0 buttons 16 at 11", "0 buttons 0 at 0");
        mouse.key(13, 1, 1, true);
        mouse.connect(false);
        check(mouse.shouldCapture(), "reconnecting exposed the Android pointer");
        mouse.key(14, 0, 1, true);
        expect("1 buttons 1 at 13");
        connect();
        hover(1, 400, 400);
        hover(1, 401, 402);
        expect("1 buttons 0 at 10 move 1.0,2.0");
    }

    private void withdrawNativeDevices() {
        mouse.key(1, 0, 1, true);
        mouse.devicesChanged(Collections.emptyList());
        expect("0 buttons 1 at 1", "0 buttons 0 at 0", "0 detach");
        check(!mouse.shouldCapture() && mouse.slot(10) == -1, "unplug must release pointer capture and native slots");
        mouse.devicesChanged(Collections.singletonList(device(10)));
        hover(0, 800, 400);
        hover(0, 799, 402);
        expect("0 attach 10", "0 buttons 0 at 10 move -1.0,2.0");
    }

    private void captureLoss() {
        mouse.sample(2, 0, MotionEvent.ACTION_SCROLL, 0, 0, 1, false, 12, 13, 0, 0, -0.5f, 0.125f);
        expect("0 buttons 0 at 2 scroll -0.5,0.125");
        hover(0, 100, 200);
        hover(0, 101, 199);
        expect("0 buttons 0 at 10 move 1.0,-1.0");
        mouse.key(11, 0, 1, true);
        mouse.reset(); // pointer capture revoked
        hover(0, 450, 250);
        expect("0 buttons 1 at 11", "0 buttons 0 at 0");
        mouse.connect(false);
        mouse.connect(true);
        expect("0 attach 10", "1 detach", "2 detach", "3 detach", "4 detach", "5 detach", "6 detach", "7 detach");
    }

    public static void main(String[] args) {
        routing();
        MouseState boot = new MouseStateTest().mouse;
        boot.connect(false);
        boot.focus(true);
        check(!boot.shouldCapture(), "no device at boot");
        boot.devicesChanged(Collections.singletonList(device(42)));
        check(boot.shouldCapture() && !boot.active(), "capture before panel handshake, without input");
        boot.devicesChanged(Collections.emptyList());
        check(!boot.shouldCapture(), "last device removed");
        new MouseStateTest(keyboard(12)).composite();
        new MouseStateTest(device(10), device(11)).hotplug();
        new MouseStateTest(device(10)).relative();
        new MouseStateTest(device(10)).extraButtons();
        new MouseStateTest(device(10), device(11)).lifecycle();
        new MouseStateTest(device(10)).captureLoss();
        new MouseStateTest(device(10)).withdrawNativeDevices();
        System.out.println("MouseStateTest: ok");
    }
}
