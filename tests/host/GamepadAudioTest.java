// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import static dev.idroid.panel.GamepadAudio.identifies;
import static dev.idroid.panel.GamepadAudio.playback;

/** Host JVM: no USB devices, Android services or media playback needed. */
public final class GamepadAudioTest {
    private static void check(boolean condition, String message) {
        if (!condition) throw new AssertionError(message);
    }

    public static void main(String[] args) {
        String path = "/dev/bus/usb/001/005", card = "card=1;device=5";
        String maker = "Sony Interactive Entertainment", product = "DualSense Wireless Controller";
        check(identifies(path, "", path, null, null), "USB path without a product string");
        check(!identifies("/dev/bus/usb/001/006", product, path, maker, product), "different pad of the same model");
        check(!identifies(card, "", path, maker, product), "ALSA card/device confused with USB bus/device");
        check(identifies(card, product, path, null, product), "USB product label");
        check(identifies("", maker + " " + product, path, maker, product), "full manufacturer/product label");
        check(!identifies(card, maker + " Headset", path, maker, product), "unrelated headset by the same maker");
        check(!identifies(card, "Wireless Controller", path, maker, product), "partial product match");
        check(!identifies(card, maker, path, maker, null), "missing USB product");

        check(playback(0, 0x05), "asynchronous playback endpoint");
        check(!playback(0x80, 0x05), "capture endpoint");
        check(!playback(0, 0x11), "explicit feedback for a capture stream");
        check(!playback(0, 0x02), "bulk data endpoint");
        System.out.println("GamepadAudioTest: ok");
    }
}
