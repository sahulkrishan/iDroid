// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

public final class GamepadTouchTest {
    private static void check(boolean condition, String message) {
        if (!condition) throw new AssertionError(message);
    }

    public static void main(String[] args) {
        GamepadTouch pad = new GamepadTouch(10, 2010, -100, 900);
        pad.position(17, 1010, 400);
        check(pad.changed() && pad.mask() == 1 && pad.x[0] == 0 && pad.y[0] == 0, "center down");
        pad.position(3, 2025, -150);
        pad.position(17, 510, 650);
        check(pad.changed() && pad.mask() == 3 && pad.x[0] == -.5f && pad.y[0] == -.5f
                && pad.x[1] == 1 && pad.y[1] == 1, "axis direction or clamp");
        pad.position(5, 1010, 400);
        pad.position(17, Float.NaN, 900);
        check(!pad.changed(), "third or invalid contact replaced a finger");
        pad.lift(17);
        pad.position(3, 10, 900);
        check(pad.changed() && pad.mask() == 2 && pad.x[0] == 0 && pad.y[0] == 0
                && pad.x[1] == -1 && pad.y[1] == -1, "secondary jumped after pointer index change");
        pad.button = true;
        pad.key = true;
        check(pad.changed() && pad.mask() == 6, "touchpad click");
        pad.button = false;
        check(!pad.changed(), "key still held");
        pad.liftAll();
        check(pad.changed() && pad.mask() == 4, "lift released independent click");
        pad.position(9, 10, 900);
        check(pad.changed() && pad.mask() == 5, "reused primary");
        check(pad.clear() && !pad.changed() && pad.mask() == 0 && pad.y[0] == 0, "focus loss");
        System.out.println("GamepadTouchTest: ok");
    }
}
