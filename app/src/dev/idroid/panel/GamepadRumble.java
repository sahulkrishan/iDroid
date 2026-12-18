// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

/** One controller's output between Android vibration submissions. GameController
 * writes each motor separately, sometimes hundreds of times during one fade. */
final class GamepadRumble {
    static final int FRAME_MS = 16;
    static final int DURATION_MS = 600;
    private long renew = Long.MAX_VALUE;

    interface Sink {
        void play(int levels, int pulses);
    }

    private int levels, playing, peaks, pulses;
    private boolean pending;

    // Pointer capture can recreate Android wrappers on the same controller.
    // Keep the active handles and renewal deadline if the channel mapping survived.
    static boolean sameMotors(int channels, int[] ids, int next, int[] available) {
        return channels == next && java.util.Arrays.equals(ids, available);
    }

    // IDGV: four sustained amplitudes, plus an optional pulse on one motor.
    void offer(int motors, int pulse) {
        levels = motors;
        // Preserve a tap that starts and ends entirely between two submissions.
        peaks = maxChannels(peaks, motors);
        if ((pulse & 255) != 0) {
            int shift = ((pulse >>> 8) & 3) * 8;
            pulses = maxChannels(pulses, (pulse & 255) << shift);
        }
        pending = true;
    }

    long flush(Sink sink, long now) {
        if (!pending && now < renew) return renew;
        pending = false;
        for (int shift = 0; shift < 32; shift += 8) {
            int mask = 255 << shift;
            if (((playing | levels) & mask) == 0) pulses = maxChannels(pulses, peaks & mask);
        }
        if (playing != levels || pulses != 0 || now >= renew) {
            sink.play(levels, pulses);
            renew = levels == 0 ? Long.MAX_VALUE : now + DURATION_MS * 3 / 4;
        }
        playing = levels;
        peaks = pulses = 0;
        return renew;
    }

    // The guest suppresses unchanged levels. On focus regain only its latest
    // sustained state still applies, even if it stopped while we were away.
    boolean resume() {
        pending = levels != 0;
        renew = Long.MAX_VALUE;
        playing = peaks = pulses = 0;
        return pending;
    }

    void reset() {
        levels = 0;
        resume();
    }

    private static int maxChannels(int a, int b) {
        int result = 0;
        for (int shift = 0; shift < 32; shift += 8)
            result |= Math.max((a >>> shift) & 255, (b >>> shift) & 255) << shift;
        return result;
    }

    // Fold triggers into the corresponding handles for stereo, all motors for mono.
    static int amplitude(int values, int index, int count) {
        int level = 0;
        for (int i = index; i < 4; i += count) level = Math.max(level, (values >>> (8 * i)) & 255);
        return level;
    }
}
