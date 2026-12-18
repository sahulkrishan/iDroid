// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

/**
 * Pure USB HID Keyboard/Keypad usage page (0x07) mapping for Android KeyCodes, Linux evdev
 * scan codes and typed characters, kept free of Android framework imports so host-side unit
 * tests run directly.
 */
final class MacKeyMap {
    static final int HID_RETURN = 0x28;
    static final int HID_ESCAPE = 0x29;
    static final int HID_BACKSPACE = 0x2A;
    static final int HID_TAB = 0x2B;
    static final int HID_SPACE = 0x2C;
    static final int HID_CAPS_LOCK = 0x39;
    static final int HID_SYSRQ = 0x46;
    static final int HID_SCROLL_LOCK = 0x47;
    static final int HID_PAUSE = 0x48;
    static final int HID_INSERT = 0x49;
    static final int HID_HOME = 0x4A;
    static final int HID_PGUP = 0x4B;
    static final int HID_DELETE = 0x4C;
    static final int HID_END = 0x4D;
    static final int HID_PGDN = 0x4E;
    static final int HID_RIGHT = 0x4F;
    static final int HID_LEFT = 0x50;
    static final int HID_DOWN = 0x51;
    static final int HID_UP = 0x52;
    static final int HID_NUM_LOCK = 0x53;
    static final int HID_KP_DIVIDE = 0x54;
    static final int HID_KP_MULTIPLY = 0x55;
    static final int HID_KP_SUBTRACT = 0x56;
    static final int HID_KP_ADD = 0x57;
    static final int HID_KP_1 = 0x59;
    static final int HID_KP_0 = 0x62;
    static final int HID_KP_DOT = 0x63;
    static final int HID_NON_US_BACKSLASH = 0x64;
    static final int HID_MENU = 0x65;
    static final int HID_KP_EQUALS = 0x67;
    static final int HID_F13 = 0x68;
    static final int HID_KP_COMMA = 0x85;
    static final int HID_JIS_RO = 0x87;
    static final int HID_JIS_KANA_HIRAGANA = 0x88;
    static final int HID_JIS_YEN = 0x89;
    static final int HID_JIS_HENKAN = 0x8A;
    static final int HID_JIS_MUHENKAN = 0x8B;
    static final int HID_LANG1_KANA = 0x90;
    static final int HID_LANG2_EISU = 0x91;
    static final int HID_LCTRL = 0xE0;
    static final int HID_LSHIFT = 0xE1;
    static final int HID_LALT = 0xE2;
    static final int HID_LGUI = 0xE3;
    static final int HID_RCTRL = 0xE4;
    static final int HID_RSHIFT = 0xE5;
    static final int HID_RALT = 0xE6;
    static final int HID_RGUI = 0xE7;

    private MacKeyMap() { }

    static boolean isModifier(int usage) {
        return usage >= HID_LCTRL && usage <= HID_RGUI;
    }

    // Terminal can consume the UTF-16 halves of a supplementary character
    // separately and silently drop them. Validate the entire commit first.
    private static boolean canType(int c) {
        return c == '\r' || c == '\n' || c == '\t' ||
                (Character.isBmpCodePoint(c) && !Character.isSurrogate((char) c) && !Character.isISOControl(c));
    }

    // Unicode Hex Input has US key positions. Layout-specific keys (e.g.
    // Cyrillic) and multi-character IME commits are never a single shortcut.
    static boolean canTypeShortcut(CharSequence text) {
        return text.length() == 1 && text.charAt(0) < 128 && charKey(text.charAt(0)) != 0;
    }

    static boolean canTypeText(CharSequence text) {
        for (int i = 0; i < text.length(); i++)
            if (!canType(text.charAt(i))) return false;
        return true;
    }

    // Use the same path for all printable BMP characters to keep WebKit
    // selection changes ordered. Positive usages are presses, negative releases.
    static int[] textKeys(int c) {
        if (!canType(c)) return null;
        if (c == '\n' || c == '\r') return new int[]{HID_RETURN, -HID_RETURN};
        if (c == '\t') return new int[]{HID_TAB, -HID_TAB};
        int[] keys = new int[10];
        int i = 0;
        keys[i++] = HID_LALT;
        for (int shift = 12; shift >= 0; shift -= 4) {
            int usage = charKey(Character.forDigit((c >>> shift) & 15, 16));
            keys[i++] = usage;
            keys[i++] = -usage;
        }
        keys[i] = -HID_LALT;
        return keys;
    }

    static int swapAltCmdUsage(int usage) {
        switch (usage) {
            case HID_LALT: return HID_LGUI;
            case HID_LGUI: return HID_LALT;
            case HID_RALT: return HID_RGUI;
            case HID_RGUI: return HID_RALT;
            default: return usage;
        }
    }

    /** Maps an Android KeyEvent.KEYCODE_* integer to USB HID usage page 0x07, or 0 if unmapped. */
    static int androidKeyCodeToHid(int code) {
        // KEYCODE_A (29) .. KEYCODE_Z (54)
        if (code >= 29 && code <= 54) return 0x04 + (code - 29);
        // KEYCODE_1 (8) .. KEYCODE_9 (16)
        if (code >= 8 && code <= 16) return 0x1E + (code - 8);
        // KEYCODE_F1 (131) .. KEYCODE_F12 (142)
        if (code >= 131 && code <= 142) return 0x3A + (code - 131);
        // KEYCODE_F13 (326) .. KEYCODE_F24 (337)
        if (code >= 326 && code <= 337) return HID_F13 + (code - 326);
        // KEYCODE_NUMPAD_1 (145) .. KEYCODE_NUMPAD_9 (153)
        if (code >= 145 && code <= 153) return HID_KP_1 + (code - 145);

        switch (code) {
            case 7: return 0x27;                 // KEYCODE_0
            case 66:                             // KEYCODE_ENTER
            case 160: return HID_RETURN;         // KEYCODE_NUMPAD_ENTER
            case 111: return HID_ESCAPE;         // KEYCODE_ESCAPE
            case 67: return HID_BACKSPACE;       // KEYCODE_DEL
            case 112: return HID_DELETE;         // KEYCODE_FORWARD_DEL
            case 61: return HID_TAB;             // KEYCODE_TAB
            case 62: return HID_SPACE;           // KEYCODE_SPACE
            case 69: return 0x2D;                // KEYCODE_MINUS
            case 70: return 0x2E;                // KEYCODE_EQUALS
            case 71: return 0x2F;                // KEYCODE_LEFT_BRACKET
            case 72: return 0x30;                // KEYCODE_RIGHT_BRACKET
            case 73: return 0x31;                // KEYCODE_BACKSLASH
            case 74: return 0x33;                // KEYCODE_SEMICOLON
            case 75: return 0x34;                // KEYCODE_APOSTROPHE
            case 68: return 0x35;                // KEYCODE_GRAVE
            case 55: return 0x36;                // KEYCODE_COMMA
            case 56: return 0x37;                // KEYCODE_PERIOD
            case 76: return 0x38;                // KEYCODE_SLASH
            case 115: return HID_CAPS_LOCK;      // KEYCODE_CAPS_LOCK
            case 22: return HID_RIGHT;           // KEYCODE_DPAD_RIGHT
            case 21: return HID_LEFT;            // KEYCODE_DPAD_LEFT
            case 20: return HID_DOWN;            // KEYCODE_DPAD_DOWN
            case 19: return HID_UP;              // KEYCODE_DPAD_UP
            case 122: return HID_HOME;           // KEYCODE_MOVE_HOME
            case 92: return HID_PGUP;            // KEYCODE_PAGE_UP
            case 123: return HID_END;            // KEYCODE_MOVE_END
            case 93: return HID_PGDN;            // KEYCODE_PAGE_DOWN
            case 124: return HID_INSERT;         // KEYCODE_INSERT
            case 120: return HID_SYSRQ;          // KEYCODE_SYSRQ
            case 116: return HID_SCROLL_LOCK;    // KEYCODE_SCROLL_LOCK
            case 121: return HID_PAUSE;          // KEYCODE_BREAK
            case 82: return HID_MENU;            // KEYCODE_MENU
            case 143: return HID_NUM_LOCK;       // KEYCODE_NUM_LOCK
            case 144: return HID_KP_0;           // KEYCODE_NUMPAD_0
            case 154: return HID_KP_DIVIDE;      // KEYCODE_NUMPAD_DIVIDE
            case 155: return HID_KP_MULTIPLY;    // KEYCODE_NUMPAD_MULTIPLY
            case 156: return HID_KP_SUBTRACT;    // KEYCODE_NUMPAD_SUBTRACT
            case 157: return HID_KP_ADD;         // KEYCODE_NUMPAD_ADD
            case 158: return HID_KP_DOT;         // KEYCODE_NUMPAD_DOT
            case 159: return HID_KP_COMMA;       // KEYCODE_NUMPAD_COMMA
            case 161: return HID_KP_EQUALS;      // KEYCODE_NUMPAD_EQUALS
            case 113: return HID_LCTRL;          // KEYCODE_CTRL_LEFT
            case 59: return HID_LSHIFT;          // KEYCODE_SHIFT_LEFT
            case 57: return HID_LALT;            // KEYCODE_ALT_LEFT
            case 117: return HID_LGUI;           // KEYCODE_META_LEFT
            case 114: return HID_RCTRL;          // KEYCODE_CTRL_RIGHT
            case 60: return HID_RSHIFT;          // KEYCODE_SHIFT_RIGHT
            case 58: return HID_RALT;            // KEYCODE_ALT_RIGHT
            case 118: return HID_RGUI;           // KEYCODE_META_RIGHT
            case 217: return HID_JIS_RO;         // KEYCODE_RO
            case 215: return HID_JIS_KANA_HIRAGANA; // KEYCODE_KATAKANA_HIRAGANA
            case 216: return HID_JIS_YEN;        // KEYCODE_YEN
            case 214:
            case 218: return HID_LANG1_KANA;     // KEYCODE_HENKAN / KEYCODE_KANA
            case 213:
            case 212: return HID_LANG2_EISU;     // KEYCODE_MUHENKAN / KEYCODE_EISU
            case 211: return 0x35;               // KEYCODE_ZENKAKU_HANKAKU
            default: return 0;
        }
    }

    /** Fallback from Linux evdev scan code to USB HID usage page 0x07 for ISO/JIS/OEM keys. */
    static int scanCodeToHid(int scanCode) {
        if (scanCode >= 183 && scanCode <= 194) return HID_F13 + (scanCode - 183); // KEY_F13..KEY_F24
        switch (scanCode) {
            case 86: return HID_NON_US_BACKSLASH;    // KEY_102ND
            case 89: return HID_JIS_RO;              // KEY_RO
            case 92: return HID_JIS_HENKAN;          // KEY_HENKAN
            case 93: return HID_JIS_KANA_HIRAGANA;   // KEY_KATAKANAHIRAGANA
            case 94: return HID_JIS_MUHENKAN;        // KEY_MUHENKAN
            case 124: return HID_JIS_YEN;            // KEY_YEN
            case 122: return HID_LANG1_KANA;         // KEY_HANGEUL
            case 123: return HID_LANG2_EISU;         // KEY_HANJA
            case 127: return HID_MENU;               // KEY_COMPOSE
            case 99: return HID_SYSRQ;               // KEY_SYSRQ
            case 70: return HID_SCROLL_LOCK;         // KEY_SCROLLLOCK
            case 119: return HID_PAUSE;              // KEY_PAUSE
            case 110: return HID_INSERT;             // KEY_INSERT
            default: return 0;
        }
    }

    private static final int SHIFT = 1 << 16;

    // ЙЦУКЕН in alphabetical order, and the QWERTY key each of its letters sits on: the first
    // row on q w e r t y u i o p, the second on a s d f g h j k l ; ', and the third on
    // z x c v b n m , . with х on [ and ъ on ].
    private static final String CYRILLIC = "абвгдеёжзийклмнопрстуфхцчшщъыьэюя";
    private static final int[] CYRILLIC_KEY = {
        0x09, 0x36, 0x07, 0x18, 0x0F, 0x17, 0x35, 0x33, 0x13, 0x05,
        0x14, 0x15, 0x0E, 0x19, 0x1C, 0x0D, 0x0A, 0x0B, 0x06, 0x11,
        0x08, 0x04, 0x2F, 0x1A, 0x1B, 0x0C, 0x12, 0x30, 0x16, 0x10,
        0x34, 0x37, 0x1D,
    };

    /** The usage of the key charKey answers with. */
    static int charUsage(int key) {
        return key & 0xFFFF;
    }

    /** Whether charKey's key is pressed with Shift held. */
    static boolean charShifted(int key) {
        return (key & SHIFT) != 0;
    }

    /**
     * The key a character is typed with over the panel link, or 0 for one that has no key.
     *
     * <p>Android's IME commits the characters of its own keyboard layout, while macOS reads the
     * usages of the keys under the input source it has selected. So a character is answered with
     * the key its own layout sits on: the Latin letters and digits with their own keys, and a
     * Cyrillic one with the key ЙЦУКЕН puts it on over QWERTY. Each side's layout then gives the
     * character it names, whichever of the two the guest happens to use.
     */
    static int charKey(char c) {
        if (c == '\n' || c == '\r') return HID_RETURN;
        if (c == '\t') return HID_TAB;
        if (c == ' ') return HID_SPACE;
        if (c >= 'a' && c <= 'z') return 0x04 + (c - 'a');
        if (c >= 'A' && c <= 'Z') return (0x04 + (c - 'A')) | SHIFT;
        if (c >= '1' && c <= '9') return 0x1E + (c - '1');
        if (c == '0') return 0x27;
        if (c == '№') return 0x20 | SHIFT;
        int i = CYRILLIC.indexOf(Character.toLowerCase(c));
        if (i >= 0) return CYRILLIC_KEY[i] | (Character.toUpperCase(c) == c ? SHIFT : 0);
        switch (c) {
            case '!': return 0x1E | SHIFT;
            case '@': return 0x1F | SHIFT;
            case '#': return 0x20 | SHIFT;
            case '$': return 0x21 | SHIFT;
            case '%': return 0x22 | SHIFT;
            case '^': return 0x23 | SHIFT;
            case '&': return 0x24 | SHIFT;
            case '*': return 0x25 | SHIFT;
            case '(': return 0x26 | SHIFT;
            case ')': return 0x27 | SHIFT;
            case '-': return 0x2D;
            case '_': return 0x2D | SHIFT;
            case '=': return 0x2E;
            case '+': return 0x2E | SHIFT;
            case '[': return 0x2F;
            case '{': return 0x2F | SHIFT;
            case ']': return 0x30;
            case '}': return 0x30 | SHIFT;
            case '\\': return 0x31;
            case '|': return 0x31 | SHIFT;
            case ';': return 0x33;
            case ':': return 0x33 | SHIFT;
            case '\'': return 0x34;
            case '"': return 0x34 | SHIFT;
            case '`': return 0x35;
            case '~': return 0x35 | SHIFT;
            case ',': return 0x36;
            case '<': return 0x36 | SHIFT;
            case '.': return 0x37;
            case '>': return 0x37 | SHIFT;
            case '/': return 0x38;
            case '?': return 0x38 | SHIFT;
            default: return 0;
        }
    }
}
