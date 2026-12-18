// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;

/** Host JVM: Android's API jar supplies constants only. */
public final class GamepadInputTest {
    private static void check(boolean condition, String message) {
        if (!condition) throw new AssertionError(message);
    }

    private static void expect(float actual, float expected) {
        check(Math.abs(actual - expected) < 0.00001f, "expected " + expected + ", got " + actual);
    }

    private static void routing() {
        int typing = InputDevice.KEYBOARD_TYPE_ALPHABETIC;
        int pad = InputDevice.KEYBOARD_TYPE_NON_ALPHABETIC;
        int keyboard = InputDevice.SOURCE_KEYBOARD;
        int combined = keyboard | InputDevice.SOURCE_GAMEPAD | InputDevice.SOURCE_DPAD;
        check(!GamepadInput.keySource(keyboard, typing, KeyEvent.KEYCODE_DPAD_LEFT, 105), "keyboard arrow");
        check(!GamepadInput.keySource(combined, typing, KeyEvent.KEYCODE_DPAD_LEFT, 75), "keypad 4 with Num Lock off");
        check(!GamepadInput.keySource(combined, typing, KeyEvent.KEYCODE_MEDIA_RECORD, 167), "keyboard Record");
        check(GamepadInput.keySource(combined, typing, KeyEvent.KEYCODE_DPAD_LEFT, 0x222), "physical BTN_DPAD_LEFT");
        check(GamepadInput.keySource(combined, typing, KeyEvent.KEYCODE_BUTTON_L2, 0), "controller trigger");
        check(GamepadInput.keySource(keyboard, typing, KeyEvent.KEYCODE_BUTTON_A, 0x130), "controller face button");
        check(GamepadInput.keySource(InputDevice.SOURCE_DPAD, typing, KeyEvent.KEYCODE_DPAD_UP, 103), "explicit D-pad");
        check(GamepadInput.keySource(InputDevice.SOURCE_GAMEPAD, typing, KeyEvent.KEYCODE_MEDIA_RECORD, 167), "explicit Share");
        check(GamepadInput.keySource(combined, pad, KeyEvent.KEYCODE_DPAD_LEFT, 105), "pad with keyboard mapper");
        check(GamepadInput.keySource(keyboard, pad, KeyEvent.KEYCODE_MEDIA_RECORD, 167), "pad Share as Record");
        check(!GamepadInput.keySource(InputDevice.SOURCE_MOUSE, pad, KeyEvent.KEYCODE_BUTTON_A, 0x130), "mouse collision");
        check(GamepadInput.motionSource(InputDevice.SOURCE_JOYSTICK), "joystick input");
        check(!GamepadInput.motionSource(InputDevice.SOURCE_MOUSE_RELATIVE | InputDevice.SOURCE_JOYSTICK), "pointer axes");
        check(!GamepadInput.motionSource(InputDevice.SOURCE_TOUCHSCREEN | InputDevice.SOURCE_JOYSTICK), "touch axes");
    }

    private static GamepadInput layout(GamepadInput.Axis... axes) {
        return new GamepadInput(id -> {
            for (GamepadInput.Axis a : axes) if (a != null && a.id == id) return a;
            return null;
        });
    }

    private static void pairs() {
        GamepadInput.Axis z = GamepadInput.range(MotionEvent.AXIS_Z, -1, 1, 0);
        GamepadInput.Axis rz = GamepadInput.range(MotionEvent.AXIS_RZ, -1, 1, 0);
        GamepadInput.Axis rx = GamepadInput.range(MotionEvent.AXIS_RX, -1, 1, 0);
        GamepadInput.Axis ry = GamepadInput.range(MotionEvent.AXIS_RY, -1, 1, 0);
        GamepadInput a = layout(z, rx, ry);
        check(a.rx == rx && a.ry == ry, "orphan Z must not displace RX/RY");
        a = layout(z, ry);
        check(a.rx == null && a.ry == null, "unrelated axes made a stick");
        a = layout(rx, ry, rz, z);
        check(a.rx == z && a.ry == rz, "prefer Android's Z/RZ on a tie");
        a = layout(rx, ry, GamepadInput.range(MotionEvent.AXIS_Z, 0, 1, 0), GamepadInput.range(MotionEvent.AXIS_RZ, 0, 1, 0));
        check(a.rx == rx && a.ry == ry, "pedals displaced a centered pair");
    }

    private static void sticks() {
        GamepadInput.Axis signed = GamepadInput.range(MotionEvent.AXIS_X, -8, 12, 2);
        expect(signed.stick(-10), -1);
        expect(signed.stick(-5), -0.5f);
        expect(signed.stick(-2), 0);
        expect(signed.stick(2), 0);
        expect(signed.stick(7), 0.5f);
        expect(signed.stick(15), 1);
        expect(signed.stick(Float.NaN), 0);
        GamepadInput.Axis offset = GamepadInput.range(MotionEvent.AXIS_Y, 10, 110, 5);
        expect(offset.stick(10), -1);
        expect(offset.stick(57), 0);
        expect(offset.stick(65), 0);
        expect(offset.stick(110), 1);
    }

    private static void triggers() {
        GamepadInput.Axis lt = GamepadInput.range(MotionEvent.AXIS_LTRIGGER, -1, 1, 0.2f);
        expect(lt.trigger(-1), 0);
        expect(lt.trigger(-0.9f), 0);
        expect(lt.trigger(0.1f), 0.5f);
        expect(lt.trigger(2), 1);
        GamepadInput.Axis gas = GamepadInput.range(MotionEvent.AXIS_GAS, 10, 210, 0);
        expect(gas.trigger(0), 0);
        expect(gas.trigger(110), 0.5f);
        GamepadInput a = layout(lt, gas);
        check(!a.digitalLeft() && !a.digitalRight(), "duplicate buttons would override analog travel");
        a = layout(GamepadInput.range(MotionEvent.AXIS_BRAKE, 0, 0, 0), gas);
        check(a.digitalLeft() && !a.digitalRight(), "broken brake blocked digital L2 or disabled gas");
        a = layout(GamepadInput.range(MotionEvent.AXIS_BRAKE, 0, 1, 0), GamepadInput.range(MotionEvent.AXIS_RTRIGGER, 0, 1, 1));
        check(!a.digitalLeft() && a.digitalRight(), "completely flat trigger blocked digital R2");
    }

    private static void extraButtons() {
        int pad = InputDevice.KEYBOARD_TYPE_NON_ALPHABETIC;
        check(!GamepadInput.paddleCandidate(0x054c, pad, "Wireless Controller"), "Sony touch click became M1");
        check(!GamepadInput.paddleCandidate(0, pad, "DualSense Wireless Controller"), "Sony without VID");
        check(!GamepadInput.paddleCandidate(42, InputDevice.KEYBOARD_TYPE_ALPHABETIC, "Keyboard"), "typing keyboard macros");
        check(GamepadInput.paddleCandidate(42, pad, "Gamepad"), "generic gamepad with separate buttons");
        int[] grips = {0x225, 0x227, 0x224, 0x226};
        for (int i = 0; i < 4; i++) {
            int bit = 1 << (20 + i);
            check(GamepadInput.paddle(42, 1, KeyEvent.KEYCODE_BUTTON_1 + i, 0) == bit, "M" + (i + 1));
            check(GamepadInput.paddle(0x045e, 0x0b00, KeyEvent.KEYCODE_UNKNOWN, 0x2c4 + i) == bit, "Elite P" + (i + 1));
            check(GamepadInput.paddle(0x045e, 0x02e3, KeyEvent.KEYCODE_UNKNOWN, grips[i]) == bit, "grip order");
        }
        check(GamepadInput.paddle(0x045e, 0x02e3, KeyEvent.KEYCODE_BUTTON_1, 0x2c3) == 0, "D-pad mistaken for paddle");
        check(GamepadInput.paddle(42, 1, KeyEvent.KEYCODE_BUTTON_1, 0x110) == 0, "mouse click mistaken for paddle");
        check(GamepadInput.paddle(0x045e, 0x02e3, KeyEvent.KEYCODE_BUTTON_A, 0x2c5) == 1 << 21, "mapped grip scan");
        check(GamepadInput.paddle(0x045e, 0x02e3, KeyEvent.KEYCODE_BUTTON_5, 0) == 0, "M5 overwrote slot ID");
        check(GamepadInput.paddle(42, 1, KeyEvent.KEYCODE_UNKNOWN, 0x2c4) == 0, "ambiguous vendor-specific scan");
        check(GamepadInput.button(KeyEvent.KEYCODE_BUTTON_C, 0x135, true) == 1 << 19, "Nintendo Capture");
        check(GamepadInput.button(KeyEvent.KEYCODE_BUTTON_C, 0x135, false) == 0, "non-Nintendo C");
        check(GamepadInput.button(KeyEvent.KEYCODE_UNKNOWN, 0x222, true) == 1 << 14, "unmapped Joy-Con left");
        check(GamepadInput.button(KeyEvent.KEYCODE_BUTTON_THUMBL, 0, true) == 1 << 8, "left stick click");
    }

    private static void motion() {
        float[] out = new float[3];
        boolean pro = GamepadInput.nintendo(0x057e, 0x2009, "Pro Controller");
        check(pro && GamepadInput.nintendo(0x057e, 0x2006, "Joy-Con (L)")
                && GamepadInput.nintendo(0, 0, "Joy-Con (R)"), "Switch driver not identified");
        for (int sign : new int[]{1, -1}) {
            GamepadInput.motionAxes(pro, 1, new float[]{0, -sign, 0}, out);
            expect(out[0], sign); expect(out[1], 0); expect(out[2], 0);
            GamepadInput.motionAxes(pro, 1, new float[]{sign, 0, 0}, out);
            expect(out[0], 0); expect(out[1], sign); expect(out[2], 0);
            GamepadInput.motionAxes(pro, -0.1f, new float[]{3, -4, 10 * sign}, out);
            expect(out[0], -.4f); expect(out[1], -.3f); expect(out[2], -sign);
        }
        GamepadInput.motionAxes(GamepadInput.nintendo(0x054c, 0x0ce6, "Wireless Controller"), 1,
                new float[]{1, 2, 3}, out);
        expect(out[0], 1); expect(out[1], 2); expect(out[2], 3);
    }

    private static void combined() {
        GamepadInput.Controls l = new GamepadInput.Controls(), r = new GamepadInput.Controls();
        GamepadInput.Report report = new GamepadInput.Report();
        l.lx = 0.25f;
        l.ly = -0.5f;
        l.l2 = true;
        l.hat = 1 << 12;
        l.keys = 1 << 4;
        check(report.update(l, r), "left stick and buttons dropped");
        r.rx = -0.75f;
        r.ry = 0.5f;
        r.rt = 0.75f;
        r.keys = (1 << 4) | 1;
        check(report.update(l, r), "right state dropped");
        expect(report.lx, 0.25f);
        expect(report.ly, -0.5f);
        expect(report.rx, -0.75f);
        expect(report.ry, 0.5f);
        expect(report.lt, 1);
        expect(report.rt, 0.75f);
        check(report.buttons == (1 | (1 << 4) | (1 << 12)), "right key erased hat");
        r.keys = 1;
        check(!report.update(l, r), "releasing shared key on right released left");
        l.clear();
        check(report.update(l, r) && report.buttons == 1, "clearing left reset right");
        expect(report.rx, -0.75f);
        expect(report.lt, 0);
        r.clear();
        check(report.update(l, r) && report.buttons == 0, "pair did not release");
        expect(report.rx, 0);
        expect(report.rt, 0);
        l.rx = 0.25f;
        l.r2 = true;
        l.keys = 1 << 23;
        check(report.update(l, null) && report.buttons == 1 << 23, "ordinary pad lost paddle");
        expect(report.rx, 0.25f);
        expect(report.rt, 1);
    }

    private static void rightHalf() {
        GamepadInput.Axis x = GamepadInput.range(MotionEvent.AXIS_X, -1, 1, 0);
        GamepadInput.Axis y = GamepadInput.range(MotionEvent.AXIS_Y, -1, 1, 0);
        GamepadInput.Axis lt = GamepadInput.range(MotionEvent.AXIS_LTRIGGER, 0, 1, 0);
        GamepadInput.Ranges single = id -> id == x.id ? x : id == y.id ? y : id == lt.id ? lt : null;
        GamepadInput a = new GamepadInput(single);
        GamepadInput.Controls l = new GamepadInput.Controls(), r = new GamepadInput.Controls();
        r.layout = a;
        r.lx = .5f;
        r.ly = -.75f;
        r.lt = .25f;
        r.keys = GamepadInput.button(KeyEvent.KEYCODE_BUTTON_THUMBL, 0, true);
        GamepadInput.Report report = new GamepadInput.Report();
        check(report.update(l, r) && report.rx == .5f && report.ry == -.75f && report.rt == .25f
                && report.buttons == 1 << 9, "right Joy-Con single-stick layout");
        check(report.update(r, null) && report.rx == 0 && report.lx == .5f && report.buttons == 1 << 8,
                "split held stick");
        r.keys = 0;
        check(report.update(r, null) && report.buttons == 0, "release after split");
        check(a.rx == null && a.ry == null && a.digitalRight(), "mirrored left controls on ordinary pad");
        GamepadInput.Axis z = GamepadInput.range(MotionEvent.AXIS_Z, -1, 1, 0);
        GamepadInput.Axis rz = GamepadInput.range(MotionEvent.AXIS_RZ, -1, 1, 0);
        a = new GamepadInput(id -> id == z.id ? z : id == rz.id ? rz : single.get(id));
        check(a.rx == z && a.ry == rz, "native right stick displaced by X/Y");
    }

    public static void main(String[] args) {
        routing();
        extraButtons();
        motion();
        combined();
        rightHalf();
        pairs();
        sticks();
        triggers();
        System.out.println("GamepadInputTest: ok");
    }
}
