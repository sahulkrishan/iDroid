// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.view.KeyEvent;

/** Physical Linux key positions take priority over Android layout and Num Lock remapping. */
public final class KeyboardUsageTest {
    private static void expect(int code, int scan, int usage) {
        int got = Keyboard.usage(code, scan);
        if (got != usage) throw new AssertionError("code " + code + ", scan " + scan + ": expected "
                + Integer.toHexString(usage) + ", got " + Integer.toHexString(got));
    }

    public static void main(String[] args) {
        expect(KeyEvent.KEYCODE_A, 16, 0x070014);  // AZERTY position Q
        expect(KeyEvent.KEYCODE_A, 0, 0x070004);
        expect(KeyEvent.KEYCODE_ESCAPE, 58, 0x070039);  // remapped Caps Lock
        expect(KeyEvent.KEYCODE_ALT_LEFT, 100, 0x0700e6);  // AltGr
        expect(KeyEvent.KEYCODE_UNKNOWN, 125, 0x0700e3);
        expect(KeyEvent.KEYCODE_UNKNOWN, 68, 0x070043);
        expect(KeyEvent.KEYCODE_UNKNOWN, 87, 0x070044);
        expect(KeyEvent.KEYCODE_UNKNOWN, 88, 0x070045);
        expect(KeyEvent.KEYCODE_UNKNOWN, 183, 0x070068);
        expect(KeyEvent.KEYCODE_UNKNOWN, 194, 0x070073);
        expect(KeyEvent.KEYCODE_F24, 0, 0x070073);

        expect(KeyEvent.KEYCODE_MOVE_HOME, 71, 0x07005f);
        expect(KeyEvent.KEYCODE_DPAD_LEFT, 75, 0x07005c);
        expect(KeyEvent.KEYCODE_MOVE_END, 79, 0x070059);
        expect(KeyEvent.KEYCODE_INSERT, 82, 0x070062);
        expect(KeyEvent.KEYCODE_FORWARD_DEL, 83, 0x070063);
        expect(KeyEvent.KEYCODE_ENTER, 96, 0x070058);
        expect(KeyEvent.KEYCODE_NUMPAD_ENTER, 28, 0x070028);
        expect(KeyEvent.KEYCODE_DPAD_LEFT, 105, 0x070050);
        expect(KeyEvent.KEYCODE_UNKNOWN, 118, 0x0700d7);
        expect(KeyEvent.KEYCODE_NUMPAD_COMMA, 95, 0x07008c);
        expect(KeyEvent.KEYCODE_NUMPAD_COMMA, 121, 0x070085);
        expect(KeyEvent.KEYCODE_NUMPAD_COMMA, 0, 0x070085);

        // ISO, JIS and Korean keys sharing Android codes or missing from Generic.kl.
        expect(KeyEvent.KEYCODE_BACKSLASH, 43, 0x070031);
        expect(KeyEvent.KEYCODE_BACKSLASH, 86, 0x070064);
        expect(KeyEvent.KEYCODE_BACKSLASH, 89, 0x070087);
        expect(KeyEvent.KEYCODE_BACKSLASH, 124, 0x070089);
        expect(KeyEvent.KEYCODE_GRAVE, 85, 0x070094);
        expect(KeyEvent.KEYCODE_KATAKANA_HIRAGANA, 90, 0x070092);
        expect(KeyEvent.KEYCODE_KATAKANA_HIRAGANA, 91, 0x070093);
        expect(KeyEvent.KEYCODE_UNKNOWN, 92, 0x07008a);
        expect(KeyEvent.KEYCODE_UNKNOWN, 93, 0x070088);
        expect(KeyEvent.KEYCODE_UNKNOWN, 94, 0x07008b);
        expect(KeyEvent.KEYCODE_UNKNOWN, 122, 0x070090);
        expect(KeyEvent.KEYCODE_UNKNOWN, 123, 0x070091);
        expect(KeyEvent.KEYCODE_KANA, 0, 0x070090);
        expect(KeyEvent.KEYCODE_EISU, 0, 0x070091);
        expect(KeyEvent.KEYCODE_UNKNOWN, 368, 0x0c029d);
        expect(KeyEvent.KEYCODE_UNKNOWN, 584, 0x0c029d);
        expect(KeyEvent.KEYCODE_UNKNOWN, 0x260, 0x0c02c7);
        expect(KeyEvent.KEYCODE_UNKNOWN, 0x265, 0x0c02cc);
        expect(KeyEvent.KEYCODE_UNKNOWN, 464, 0xff0003);

        expect(KeyEvent.KEYCODE_MENU, 127, 0x070065);
        expect(KeyEvent.KEYCODE_MENU, 139, 0x0c0040);
        expect(KeyEvent.KEYCODE_MEDIA_STOP, 128, 0x070078);
        expect(KeyEvent.KEYCODE_UNKNOWN, 166, 0x0c00b7);
        expect(KeyEvent.KEYCODE_UNKNOWN, 130, 0x0c0209);
        expect(KeyEvent.KEYCODE_UNKNOWN, 133, 0x07007c);
        expect(KeyEvent.KEYCODE_UNKNOWN, 234, 0x0c0207);
        expect(KeyEvent.KEYCODE_PAGE_UP, 177, 0x0c0233);
        expect(KeyEvent.KEYCODE_PAGE_UP, 104, 0x07004b);
        expect(KeyEvent.KEYCODE_UNKNOWN, 113, 0x0c00e2);
        expect(KeyEvent.KEYCODE_UNKNOWN, 164, 0x0c00cd);
        expect(KeyEvent.KEYCODE_UNKNOWN, 229, 0x0c007a);
        expect(KeyEvent.KEYCODE_UNKNOWN, 437, 0x0c00c0);
        expect(KeyEvent.KEYCODE_UNKNOWN, 585, 0x0c00d9);
        expect(KeyEvent.KEYCODE_UNKNOWN, 586, 0x0c00d8);
        expect(KeyEvent.KEYCODE_MEDIA_SKIP_BACKWARD, 0, 0x0c00b6);

        // No keyboard Power, microphone-as-speaker mute, or made-up usages.
        expect(KeyEvent.KEYCODE_POWER, 116, 0);
        expect(KeyEvent.KEYCODE_MUTE, 248, 0);
        expect(KeyEvent.KEYCODE_UNKNOWN, 0, 0);
        expect(KeyEvent.KEYCODE_UNKNOWN, 0x266, 0);
        expect(-1, -1, 0);
        expect(Integer.MAX_VALUE, Integer.MAX_VALUE, 0);
        expect(KeyEvent.KEYCODE_COPY, Integer.MAX_VALUE, 0x07007c);
        expect(Integer.MAX_VALUE, 133, 0x07007c);
        System.out.println("KeyboardUsageTest: ok");
    }
}
