// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.view.InputDevice;

import java.util.ArrayList;
import java.util.Arrays;

import dev.idroid.panel.GamepadPairing.Device;

/** Inventory transitions on the host JVM; Android IDs may be reused. */
public final class GamepadPairingTest {
    private static void check(boolean value, String message) {
        if (!value) throw new AssertionError(message);
    }

    private static Device left(int id, String descriptor) {
        return new Device(null, id, 0x057e, 0x2006, "Joy-Con (L)", descriptor);
    }

    private static Device right(int id, String descriptor) {
        return new Device(null, id, 0x057e, 0x2007, "Joy-Con (R)", descriptor);
    }

    private static Device pad(int id) {
        return new Device(null, id, 0x057e, 0x2009, "Pro Controller", "pro");
    }

    private static GamepadPairing[] assign(GamepadPairing[] previous, Device... devices) {
        return GamepadPairing.assign(new ArrayList<>(Arrays.asList(devices)), previous);
    }

    private static void full() {
        Device r = right(1, "r"), l = left(5, "l"), p = pad(2), q = pad(3), t = pad(4);
        GamepadPairing[] single = assign(null, r, p, q, t);
        GamepadPairing[] fused = assign(single, r, p, q, t, l);
        check(fused[0].first == l && fused[0].right == r, "slot limit prevented pairing");
        check(fused[0].vendor() == 0x057e && fused[0].product() == 0x200e, "fused product ID");
        check(!single[0].uuid.equals(fused[0].uuid), "pair inherited a single device's identity");
        for (int i = 1; i < 4; i++) check(single[i] == fused[i], "unrelated pad replaced");
        GamepadPairing[] reversed = assign(null, left(1, "l"), right(5, "r"));
        check(fused[0].uuid.equals(reversed[0].uuid), "identity depended on enumeration order");
        GamepadPairing[] broken = assign(fused, r, p, q, t);
        check(broken[0].right == null && broken[0].uuid.equals(single[0].uuid), "right did not return to solo");
        GamepadPairing[] restored = assign(broken, r, p, q, t, left(7, "l"));
        check(restored[0].uuid.equals(fused[0].uuid), "reconnection changed pair identity");
    }

    private static void heldAcrossPairing() {
        GamepadPairing[] solo = assign(null, left(1, "l"));
        GamepadInput.Controls held = solo[0].first.controls;
        held.keys = 1 << 4;
        held.lx = .75f;
        GamepadPairing[] pair = assign(solo, left(1, "l"), right(2, "r"));
        GamepadInput.Report report = new GamepadInput.Report();
        check(report.update(pair[0].first.controls, pair[0].right.controls)
                && report.buttons == 16 && report.lx == .75f, "pair dropped held left controls");
        pair[0].right.controls.keys = 1;
        solo = assign(pair, left(1, "l"));
        report = new GamepadInput.Report();
        check(report.update(solo[0].first.controls, null) && report.buttons == 16 && report.lx == .75f,
                "split lost survivor or retained removed controls");
        solo = assign(solo, left(1, "other"));
        check(solo[0].first.controls.keys == 0, "reused ID inherited held keys");
    }

    private static void duplicates() {
        Device l1 = left(1, "l"), l2 = left(2, "l"), r1 = right(3, "r"), r2 = right(4, "r");
        GamepadPairing[] two = assign(null, l1, l2, r1, r2);
        check(two[0].right == r1 && two[1].right == r2, "non-deterministic pairing");
        check(!two[0].uuid.equals(two[1].uuid), "duplicate pair UUID");
        GamepadPairing[] one = assign(two, l2, r2);
        check(one[0] == null && one[1] == two[1], "removed pair displaced survivor");
        GamepadPairing[] again = assign(one, l1, l2, r1, r2);
        check(again[1] == two[1] && !again[0].uuid.equals(again[1].uuid), "reused a survivor's suffix");
        GamepadPairing[] lower = assign(again, right(0, "other"), l1, l2, r1, r2);
        check(lower[0] == again[0] && lower[1] == again[1], "new half stole an established partner");
        GamepadPairing[] crossed = assign(lower, l1, r2);
        check(crossed[0].first == l1 && crossed[0].right == r2 && crossed[1] == null, "orphan halves failed to pair");
        check(crossed[0] != lower[0] && crossed[0] != lower[1], "old controls survived a membership change");
    }

    private static void eligibility() {
        Device fake = new Device(null, 1, 123, 0x2007, "Joy-Con (R)", "fake");
        Device l = left(2, "l");
        GamepadPairing[] unpaired = assign(null, fake, l, left(3, "l2"));
        check(unpaired[0].right == null && unpaired[1].right == null && unpaired[2].right == null,
                "same-side or vendor collision paired");
        Device r = new Device(null, 1, 0, 0, "Joy-Con (R)", "r");
        GamepadPairing[] paired = assign(unpaired, r, l);
        check(paired[0] == null && paired[1].right == r, "reused Android id or missing VID/PID");
        GamepadPairing[] replacement = assign(paired, right(1, "different"), l);
        check(!paired[1].uuid.equals(replacement[1].uuid), "partner descriptor not in identity");
    }

    private static void feedback() {
        int motors = 0xfe030201;
        check(GamepadPairing.motors(motors, false) == 0x00030001, "left handle/trigger");
        check(GamepadPairing.motors(motors, true) == 0xfe000200, "right handle/trigger");
        for (int i = 0; i < 4; i++) {
            int pulse = (i << 8) | 0x7f;
            boolean right = i % 2 != 0;
            check(GamepadPairing.pulse(pulse, right) == pulse && GamepadPairing.pulse(pulse, !right) == 0,
                    "crossed pulse on motor " + i);
        }
        check(GamepadPairing.battery(61, 21) == 21 && GamepadPairing.battery(1, 80) == 1, "hid low battery");
        check(GamepadPairing.battery(0, 21) == 21 && GamepadPairing.battery(21, 0) == 21, "unknown reported as empty");
    }

    public static void main(String[] args) {
        int controls = InputDevice.SOURCE_GAMEPAD | InputDevice.SOURCE_JOYSTICK;
        int normal = controls | InputDevice.SOURCE_MOUSE;
        int captured = controls | InputDevice.SOURCE_MOUSE_RELATIVE;
        check(GamepadPairing.sameSources(normal, captured) && GamepadPairing.sameSources(captured, normal),
                "pointer capture or release replaced the controller");
        check(!GamepadPairing.sameSources(normal, InputDevice.SOURCE_GAMEPAD), "lost joystick ignored");
        int delayed = GamepadPairing.nextFeedbackId(2);
        int replacement = GamepadPairing.nextFeedbackId(2);
        check((replacement & 255) == 2 && delayed != replacement, "replacement accepted stale feedback");
        heldAcrossPairing();
        feedback();
        full();
        duplicates();
        eligibility();
        System.out.println("GamepadPairingTest: ok");
    }
}
