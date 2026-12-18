// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

/** Host JVM. Feed individual motor updates on a deterministic millisecond clock. */
public final class GamepadRumbleTest implements GamepadRumble.Sink {
    final GamepadRumble output = new GamepadRumble();
    int calls, levels, pulses;

    @Override public void play(int sustained, int transientLevels) {
        calls++;
        levels = sustained;
        pulses = transientLevels;
    }

    private static void check(boolean ok, String message) {
        if (!ok) throw new AssertionError(message);
    }

    private void expect(int expectedCalls, int expectedLevels, int expectedPulses) {
        output.flush(this, 0);
        check(calls == expectedCalls && levels == expectedLevels && pulses == expectedPulses,
                "calls=" + calls + " levels=" + Integer.toHexString(levels) + " pulses=" + Integer.toHexString(pulses));
    }

    private void identify() {
        // Two writes per step, a decay to rest, then a brief and a sustained hit.
        for (int ms = 0; ms < 160; ms++) {
            int value = 160 - ms;
            output.offer(value | (value + 1) << 8, 0);
            output.offer(value | value << 8, 0);
            if ((ms + 1) % GamepadRumble.FRAME_MS == 0) {
                output.flush(this, 0);
                check(levels == value * 257 && pulses == 0, "partial or stale stereo frame");
            }
        }
        output.offer(0, 0);
        output.flush(this, 0);
        check(levels == 0 && pulses == 0 && calls > 1 && calls <= 11, "fade did not stop or flooded Android");
        System.out.println("identify fade: 321 updates -> " + calls + " submissions including stop");
        int stopped = calls;
        output.offer(0xa3a3, 0);
        output.offer(0, 0);
        expect(stopped + 1, 0, 0xa3a3);
        output.offer(0xa3a3, 0);
        expect(stopped + 2, 0xa3a3, 0);
        output.offer(0xa3a3, 0);
        expect(stopped + 2, 0xa3a3, 0);
        output.offer(0, 0);
        expect(stopped + 3, 0, 0);
    }

    private void capture() {
        int[] ids = {3, 7};
        output.offer(0x5100, 0x132);
        long due = output.flush(this, 10);
        for (int i = 0; i < 2; i++) { // capture and release
            if (!GamepadRumble.sameMotors(2, ids, 2, new int[] {3, 7})) output.reset();
            check(output.flush(this, due - 1) == due && calls == 1, "capture interrupted vibration");
        }
        output.flush(this, due);
        check(calls == 2 && levels == 0x5100 && pulses == 0, "capture lost sustain or replayed pulse");
        check(GamepadRumble.sameMotors(1, null, 1, null), "legacy vibrator replaced");
        check(!GamepadRumble.sameMotors(2, ids, 2, new int[] {7, 3}), "motor remapping ignored");
        check(!GamepadRumble.sameMotors(1, null, 0, null), "motor removal ignored");
    }

    private void sustained() {
        output.offer(0x5100, 0x132);
        long due = output.flush(this, 10);
        check(due > 10 && due < 10 + GamepadRumble.DURATION_MS, "renew before hardware timeout");
        output.flush(this, due - 1);
        check(calls == 1 && pulses == 0x3200, "early restart");
        long again = output.flush(this, due);
        check(calls == 2 && levels == 0x5100 && pulses == 0 && again > due, "lost sustain or repeated transient");
        output.offer(0, 0);
        check(output.flush(this, again) == Long.MAX_VALUE && calls == 3 && levels == 0, "stop raced renewal");
        output.offer(0x5511, 0);
        long stale = output.flush(this, again + 1);
        output.reset();
        check(output.flush(this, stale) == Long.MAX_VALUE && calls == 4, "old motor restarted after disconnect");
    }

    private void focus() {
        output.offer(0x5100, 0x132);
        expect(1, 0x5100, 0x3200);
        check(output.resume(), "unchanged sustain lost");
        expect(2, 0x5100, 0);
        output.offer(0x44, 0x123);
        output.offer(0x5500, 0x211);
        check(output.resume(), "background update lost");
        expect(3, 0x5500, 0);
        output.offer(0, 0x88);
        check(!output.resume(), "background stop or pulse replayed");
        check(output.flush(this, 1000) == Long.MAX_VALUE && calls == 3, "stale renewal");
        output.offer(0x42, 0);
        output.reset();
        check(!output.resume(), "disconnected motor resumed");
    }

    public static void main(String[] args) {
        new GamepadRumbleTest().focus();
        new GamepadRumbleTest().capture();
        new GamepadRumbleTest().identify();
        new GamepadRumbleTest().sustained();
        GamepadRumbleTest a = new GamepadRumbleTest(), b = new GamepadRumbleTest();
        a.output.offer(0x1234, 0x2ef);
        a.output.offer(0x1234, 0x3ab);
        a.output.offer(0x1234, 0x220);
        b.output.offer(0x4321, 0x1cd);
        a.expect(1, 0x1234, 0xabef0000);
        b.expect(1, 0x4321, 0xcd00);
        a.output.offer(0x8080, 0xff);
        a.output.reset(); // disconnect before the next frame
        a.expect(1, 0x1234, 0xabef0000);
        a.output.offer(0x1234, 0);
        a.expect(2, 0x1234, 0);
        b.output.offer(0, 0);
        b.expect(2, 0, 0);
        int motors = 0xfa3212ab;
        check(GamepadRumble.amplitude(motors, 0, 1) == 250, "mono peak");
        check(GamepadRumble.amplitude(motors, 0, 2) == 171 && GamepadRumble.amplitude(motors, 1, 2) == 250, "stereo routing");
        check(GamepadRumble.amplitude(motors, 2, 4) == 50 && GamepadRumble.amplitude(motors, 1, 4) == 18, "independent motors");
        System.out.println("GamepadRumbleTest: ok");
    }
}
