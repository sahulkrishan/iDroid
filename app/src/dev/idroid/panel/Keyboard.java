// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.hardware.lights.Light;
import android.hardware.lights.LightState;
import android.hardware.lights.LightsManager;
import android.hardware.lights.LightsRequest;
import android.os.Build;
import android.util.SparseIntArray;
import android.view.InputDevice;
import android.view.KeyEvent;

import java.nio.charset.StandardCharsets;
import java.util.Arrays;
import java.util.List;
import java.util.UUID;

/** One HID keyboard per physical device. Device changes and keys come from the activity;
 * connection changes and indicator requests come from the panel link's reader. */
final class Keyboard {
    private static final int SLOTS = 8;
    private final PanelLink link;
    private Slot[] slots;
    private boolean online, focused;

    Keyboard(PanelLink link) {
        this.link = link;
    }

    // Usage page in the high half. Android key codes are the fallback where there is
    // no physical position (or the device has its own key layout).
    private static final int KEYBOARD = 7 << 16, CONSUMER = 12 << 16;
    private static final int FN = 0xff0003;  // Apple vendor top case: Keyboard Fn
    private static final int[] USAGES = new int[KeyEvent.KEYCODE_F24 + 1];
    private static final int[] SCANS = new int[0x266];  // through Linux KEY_KBDINPUTASSIST_CANCEL

    private static void map(int scan, int code, int usage) {
        SCANS[scan] = USAGES[code] = usage;
    }

    private static void row(int scan, String letters) {
        for (int i = 0; i < letters.length(); ++i) {
            int letter = letters.charAt(i) - 'a';
            map(scan + i, KeyEvent.KEYCODE_A + letter, KEYBOARD + 4 + letter);
        }
    }

    // Linux evdev codes (not USB scans), Android Generic.kl and HID usages.
    // Keep keys distinct where Android assigns the same key code to two positions.
    static {
        map(1, KeyEvent.KEYCODE_ESCAPE, KEYBOARD | 0x29);
        for (int i = 0; i < 9; ++i) map(2 + i, KeyEvent.KEYCODE_1 + i, KEYBOARD + 0x1E + i);
        map(11, KeyEvent.KEYCODE_0, KEYBOARD | 0x27);
        map(12, KeyEvent.KEYCODE_MINUS, KEYBOARD | 0x2D);
        map(13, KeyEvent.KEYCODE_EQUALS, KEYBOARD | 0x2E);
        map(14, KeyEvent.KEYCODE_DEL, KEYBOARD | 0x2A);
        map(15, KeyEvent.KEYCODE_TAB, KEYBOARD | 0x2B);
        row(16, "qwertyuiop");
        map(26, KeyEvent.KEYCODE_LEFT_BRACKET, KEYBOARD | 0x2F);
        map(27, KeyEvent.KEYCODE_RIGHT_BRACKET, KEYBOARD | 0x30);
        map(28, KeyEvent.KEYCODE_ENTER, KEYBOARD | 0x28);
        map(29, KeyEvent.KEYCODE_CTRL_LEFT, KEYBOARD | 0xE0);
        row(30, "asdfghjkl");
        map(39, KeyEvent.KEYCODE_SEMICOLON, KEYBOARD | 0x33);
        map(40, KeyEvent.KEYCODE_APOSTROPHE, KEYBOARD | 0x34);
        map(41, KeyEvent.KEYCODE_GRAVE, KEYBOARD | 0x35);
        map(42, KeyEvent.KEYCODE_SHIFT_LEFT, KEYBOARD | 0xE1);
        map(43, KeyEvent.KEYCODE_BACKSLASH, KEYBOARD | 0x31);  // Linux merges 0x31 and 0x32
        row(44, "zxcvbnm");
        map(51, KeyEvent.KEYCODE_COMMA, KEYBOARD | 0x36);
        map(52, KeyEvent.KEYCODE_PERIOD, KEYBOARD | 0x37);
        map(53, KeyEvent.KEYCODE_SLASH, KEYBOARD | 0x38);
        map(54, KeyEvent.KEYCODE_SHIFT_RIGHT, KEYBOARD | 0xE5);
        map(55, KeyEvent.KEYCODE_NUMPAD_MULTIPLY, KEYBOARD | 0x55);
        map(56, KeyEvent.KEYCODE_ALT_LEFT, KEYBOARD | 0xE2);
        map(57, KeyEvent.KEYCODE_SPACE, KEYBOARD | 0x2C);
        map(58, KeyEvent.KEYCODE_CAPS_LOCK, KEYBOARD | 0x39);
        for (int i = 0; i < 10; ++i) map(59 + i, KeyEvent.KEYCODE_F1 + i, KEYBOARD + 0x3A + i);
        map(69, KeyEvent.KEYCODE_NUM_LOCK, KEYBOARD | 0x53);
        map(70, KeyEvent.KEYCODE_SCROLL_LOCK, KEYBOARD | 0x47);
        // Keep keypad positions even when Num Lock gives them navigation codes.
        for (int i = 0; i < 3; ++i) {
            map(71 + i, KeyEvent.KEYCODE_NUMPAD_7 + i, KEYBOARD + 0x5F + i);
            map(75 + i, KeyEvent.KEYCODE_NUMPAD_4 + i, KEYBOARD + 0x5C + i);
            map(79 + i, KeyEvent.KEYCODE_NUMPAD_1 + i, KEYBOARD + 0x59 + i);
        }
        map(74, KeyEvent.KEYCODE_NUMPAD_SUBTRACT, KEYBOARD | 0x56);
        map(78, KeyEvent.KEYCODE_NUMPAD_ADD, KEYBOARD | 0x57);
        map(82, KeyEvent.KEYCODE_NUMPAD_0, KEYBOARD | 0x62);
        map(83, KeyEvent.KEYCODE_NUMPAD_DOT, KEYBOARD | 0x63);
        map(85, KeyEvent.KEYCODE_ZENKAKU_HANKAKU, KEYBOARD | 0x94);
        SCANS[86] = KEYBOARD | 0x64;  // ISO 102nd key, also reported as BACKSLASH
        map(87, KeyEvent.KEYCODE_F11, KEYBOARD | 0x44);
        map(88, KeyEvent.KEYCODE_F12, KEYBOARD | 0x45);
        map(89, KeyEvent.KEYCODE_RO, KEYBOARD | 0x87);
        SCANS[90] = KEYBOARD | 0x92;  // Katakana
        SCANS[91] = KEYBOARD | 0x93;  // Hiragana
        map(92, KeyEvent.KEYCODE_HENKAN, KEYBOARD | 0x8A);
        map(93, KeyEvent.KEYCODE_KATAKANA_HIRAGANA, KEYBOARD | 0x88);
        map(94, KeyEvent.KEYCODE_MUHENKAN, KEYBOARD | 0x8B);
        SCANS[95] = KEYBOARD | 0x8C;  // JIS keypad comma (International6), not KP comma
        map(96, KeyEvent.KEYCODE_NUMPAD_ENTER, KEYBOARD | 0x58);
        map(97, KeyEvent.KEYCODE_CTRL_RIGHT, KEYBOARD | 0xE4);
        map(98, KeyEvent.KEYCODE_NUMPAD_DIVIDE, KEYBOARD | 0x54);
        map(99, KeyEvent.KEYCODE_SYSRQ, KEYBOARD | 0x46);
        map(100, KeyEvent.KEYCODE_ALT_RIGHT, KEYBOARD | 0xE6);
        map(102, KeyEvent.KEYCODE_MOVE_HOME, KEYBOARD | 0x4A);
        map(103, KeyEvent.KEYCODE_DPAD_UP, KEYBOARD | 0x52);
        map(104, KeyEvent.KEYCODE_PAGE_UP, KEYBOARD | 0x4B);
        map(105, KeyEvent.KEYCODE_DPAD_LEFT, KEYBOARD | 0x50);
        map(106, KeyEvent.KEYCODE_DPAD_RIGHT, KEYBOARD | 0x4F);
        map(107, KeyEvent.KEYCODE_MOVE_END, KEYBOARD | 0x4D);
        map(108, KeyEvent.KEYCODE_DPAD_DOWN, KEYBOARD | 0x51);
        map(109, KeyEvent.KEYCODE_PAGE_DOWN, KEYBOARD | 0x4E);
        map(110, KeyEvent.KEYCODE_INSERT, KEYBOARD | 0x49);
        map(111, KeyEvent.KEYCODE_FORWARD_DEL, KEYBOARD | 0x4C);
        map(113, KeyEvent.KEYCODE_VOLUME_MUTE, CONSUMER | 0xE2);
        map(114, KeyEvent.KEYCODE_VOLUME_DOWN, CONSUMER | 0xEA);
        map(115, KeyEvent.KEYCODE_VOLUME_UP, CONSUMER | 0xE9);
        // Keyboard Power (0x66) belongs to the guest device lifecycle, not KEY_POWER.
        map(117, KeyEvent.KEYCODE_NUMPAD_EQUALS, KEYBOARD | 0x67);
        SCANS[118] = KEYBOARD | 0xD7;  // KP +/-
        map(119, KeyEvent.KEYCODE_BREAK, KEYBOARD | 0x48);
        map(120, KeyEvent.KEYCODE_RECENT_APPS, CONSUMER | 0x29F);
        map(121, KeyEvent.KEYCODE_NUMPAD_COMMA, KEYBOARD | 0x85);
        // Linux Hangeul/Hanja and Apple Kana/Eisu share LANG1/LANG2.
        map(122, KeyEvent.KEYCODE_KANA, KEYBOARD | 0x90);
        map(123, KeyEvent.KEYCODE_EISU, KEYBOARD | 0x91);
        map(124, KeyEvent.KEYCODE_YEN, KEYBOARD | 0x89);
        map(125, KeyEvent.KEYCODE_META_LEFT, KEYBOARD | 0xE3);
        map(126, KeyEvent.KEYCODE_META_RIGHT, KEYBOARD | 0xE7);
        map(127, KeyEvent.KEYCODE_MENU, KEYBOARD | 0x65);  // Application
        SCANS[128] = KEYBOARD | 0x78;  // Stop, not Stop CD
        SCANS[129] = KEYBOARD | 0x79;  // Again
        SCANS[130] = CONSUMER | 0x209; // Properties
        SCANS[131] = KEYBOARD | 0x7A;  // Undo
        SCANS[132] = KEYBOARD | 0x77;  // Front (Select)
        map(133, KeyEvent.KEYCODE_COPY, KEYBOARD | 0x7C);
        SCANS[134] = CONSUMER | 0x202; // Open
        map(135, KeyEvent.KEYCODE_PASTE, KEYBOARD | 0x7D);
        SCANS[136] = KEYBOARD | 0x7E;  // Find
        map(137, KeyEvent.KEYCODE_CUT, KEYBOARD | 0x7B);
        map(138, KeyEvent.KEYCODE_HELP, KEYBOARD | 0x75);
        SCANS[139] = CONSUMER | 0x40;  // Consumer Menu
        map(140, KeyEvent.KEYCODE_CALCULATOR, CONSUMER | 0x192);
        SCANS[144] = CONSUMER | 0x194; // Local file browser
        map(150, KeyEvent.KEYCODE_EXPLORER, CONSUMER | 0x196);
        map(152, KeyEvent.KEYCODE_LOCK, CONSUMER | 0x19E);
        map(155, KeyEvent.KEYCODE_ENVELOPE, CONSUMER | 0x18A);
        map(156, KeyEvent.KEYCODE_BOOKMARK, CONSUMER | 0x22A);
        map(158, KeyEvent.KEYCODE_BACK, CONSUMER | 0x224);
        map(159, KeyEvent.KEYCODE_FORWARD, CONSUMER | 0x225);
        map(161, KeyEvent.KEYCODE_MEDIA_EJECT, CONSUMER | 0xB8);
        SCANS[162] = SCANS[161];  // Eject/close CD
        map(163, KeyEvent.KEYCODE_MEDIA_NEXT, CONSUMER | 0xB5);
        map(164, KeyEvent.KEYCODE_MEDIA_PLAY_PAUSE, CONSUMER | 0xCD);
        map(165, KeyEvent.KEYCODE_MEDIA_PREVIOUS, CONSUMER | 0xB6);
        map(166, KeyEvent.KEYCODE_MEDIA_STOP, CONSUMER | 0xB7);
        map(167, KeyEvent.KEYCODE_MEDIA_RECORD, CONSUMER | 0xB2);
        map(168, KeyEvent.KEYCODE_MEDIA_REWIND, CONSUMER | 0xB4);
        SCANS[172] = CONSUMER | 0x223; // Browser home, not Android Home
        map(173, KeyEvent.KEYCODE_REFRESH, CONSUMER | 0x227);
        SCANS[174] = CONSUMER | 0x204; // Exit
        SCANS[176] = CONSUMER | 0x23D; // Edit
        SCANS[177] = CONSUMER | 0x233; // Scroll up/down, not Page Up/Down
        SCANS[178] = CONSUMER | 0x234;
        map(179, KeyEvent.KEYCODE_NUMPAD_LEFT_PAREN, KEYBOARD | 0xB6);
        map(180, KeyEvent.KEYCODE_NUMPAD_RIGHT_PAREN, KEYBOARD | 0xB7);
        map(181, KeyEvent.KEYCODE_NEW, CONSUMER | 0x201);
        SCANS[182] = CONSUMER | 0x279; // Redo
        for (int i = 0; i < 12; ++i) map(183 + i, KeyEvent.KEYCODE_F13 + i, KEYBOARD + 0x68 + i);
        map(200, KeyEvent.KEYCODE_MEDIA_PLAY, CONSUMER | 0xB0);
        map(201, KeyEvent.KEYCODE_MEDIA_PAUSE, CONSUMER | 0xB1);
        map(204, KeyEvent.KEYCODE_ALL_APPS, CONSUMER | 0x2A2);
        map(206, KeyEvent.KEYCODE_CLOSE, CONSUMER | 0x203);
        SCANS[207] = SCANS[200];  // Play
        map(208, KeyEvent.KEYCODE_MEDIA_FAST_FORWARD, CONSUMER | 0xB3);
        SCANS[209] = CONSUMER | 0xE5;  // Bass boost
        map(210, KeyEvent.KEYCODE_PRINT, CONSUMER | 0x208);
        SCANS[215] = SCANS[155];  // Email
        map(217, KeyEvent.KEYCODE_SEARCH, CONSUMER | 0x221);
        SCANS[222] = KEYBOARD | 0x99;  // Alternate erase
        SCANS[223] = KEYBOARD | 0x9B;  // Cancel
        map(224, KeyEvent.KEYCODE_BRIGHTNESS_DOWN, CONSUMER | 0x70);
        map(225, KeyEvent.KEYCODE_BRIGHTNESS_UP, CONSUMER | 0x6F);
        map(228, KeyEvent.KEYCODE_KEYBOARD_BACKLIGHT_TOGGLE, CONSUMER | 0x7C);
        map(229, KeyEvent.KEYCODE_KEYBOARD_BACKLIGHT_DOWN, CONSUMER | 0x7A);
        map(230, KeyEvent.KEYCODE_KEYBOARD_BACKLIGHT_UP, CONSUMER | 0x79);
        SCANS[231] = CONSUMER | 0x28C; // Send
        SCANS[232] = CONSUMER | 0x289; // Reply
        SCANS[233] = CONSUMER | 0x28B; // Forward mail
        SCANS[234] = CONSUMER | 0x207; // Save
        SCANS[235] = CONSUMER | 0x1A7; // Documents
        SCANS[354] = CONSUMER | 0x222; // Go to
        map(355, KeyEvent.KEYCODE_CLEAR, KEYBOARD | 0x9C);
        map(368, KeyEvent.KEYCODE_LANGUAGE_SWITCH, CONSUMER | 0x29D);
        map(370, KeyEvent.KEYCODE_CAPTIONS, CONSUMER | 0x61);
        map(372, KeyEvent.KEYCODE_FULLSCREEN, CONSUMER | 0x232);
        SCANS[374] = CONSUMER | 0x1AE; // Launch keyboard layout settings
        map(397, KeyEvent.KEYCODE_CALENDAR, CONSUMER | 0x18E);
        map(402, KeyEvent.KEYCODE_CHANNEL_UP, CONSUMER | 0x9C);
        map(403, KeyEvent.KEYCODE_CHANNEL_DOWN, CONSUMER | 0x9D);
        map(405, KeyEvent.KEYCODE_LAST_CHANNEL, CONSUMER | 0x83);
        SCANS[410] = CONSUMER | 0xB9;  // Shuffle
        map(418, KeyEvent.KEYCODE_ZOOM_IN, CONSUMER | 0x22D);
        map(419, KeyEvent.KEYCODE_ZOOM_OUT, CONSUMER | 0x22E);
        SCANS[420] = CONSUMER | 0x22F; // Zoom reset
        map(429, KeyEvent.KEYCODE_CONTACTS, CONSUMER | 0x18D);
        SCANS[432] = CONSUMER | 0x1AB; // Spell check
        map(436, KeyEvent.KEYCODE_MEDIA_STEP_BACKWARD, CONSUMER | 0xC1);
        map(437, KeyEvent.KEYCODE_MEDIA_STEP_FORWARD, CONSUMER | 0xC0);
        SCANS[438] = SCANS[127];  // Context menu
        SCANS[439] = CONSUMER | 0xBC;  // Repeat
        map(464, KeyEvent.KEYCODE_FUNCTION, FN);
        map(579, KeyEvent.KEYCODE_SETTINGS, CONSUMER | 0x19F);
        map(580, KeyEvent.KEYCODE_APP_SWITCH, CONSUMER | 0x1A2);
        map(582, KeyEvent.KEYCODE_VOICE_ASSIST, CONSUMER | 0xCF);
        map(583, KeyEvent.KEYCODE_ASSIST, CONSUMER | 0x1CB);
        SCANS[584] = SCANS[368];  // KEY_KBD_LAYOUT_NEXT (Globe)
        map(585, KeyEvent.KEYCODE_EMOJI_PICKER, CONSUMER | 0xD9);
        map(586, KeyEvent.KEYCODE_DICTATE, CONSUMER | 0xD8);
        // IME candidate previous/next, previous/next group, accept and cancel.
        for (int i = 0; i < 6; ++i) SCANS[0x260 + i] = CONSUMER + 0x2C7 + i;

        USAGES[KeyEvent.KEYCODE_SCREENSHOT] = CONSUMER | 0x65;
        USAGES[KeyEvent.KEYCODE_MEDIA_SKIP_FORWARD] = SCANS[163];
        USAGES[KeyEvent.KEYCODE_MEDIA_SKIP_BACKWARD] = SCANS[165];
        USAGES[KeyEvent.KEYCODE_MEDIA_AUDIO_TRACK] = CONSUMER | 0x173;
        USAGES[KeyEvent.KEYCODE_MUSIC] = CONSUMER | 0x1C7;
    }

    /** Android applies its own layout before delivering the key code. Prefer the
     * physical position so iOS applies the user's layout exactly once. */
    static int usage(int code, int scan) {
        if (scan >= 0 && scan < SCANS.length && SCANS[scan] != 0) return SCANS[scan];
        return code >= 0 && code < USAGES.length ? USAGES[code] : 0;
    }

    private static final int[] CAPABILITIES = {
        KeyEvent.KEYCODE_CTRL_LEFT, KeyEvent.KEYCODE_SHIFT_LEFT, KeyEvent.KEYCODE_ALT_LEFT, KeyEvent.KEYCODE_META_LEFT,
        KeyEvent.KEYCODE_CTRL_RIGHT, KeyEvent.KEYCODE_SHIFT_RIGHT, KeyEvent.KEYCODE_ALT_RIGHT, KeyEvent.KEYCODE_META_RIGHT,
        KeyEvent.KEYCODE_CAPS_LOCK, KeyEvent.KEYCODE_FUNCTION, KeyEvent.KEYCODE_LANGUAGE_SWITCH,
    };

    // IDKB: present, Globe, and the actual modifiers in HID order. Android's public
    // InputDevice API doesn't distinguish USB from Bluetooth on an external device.
    static int flags(boolean[] keys) {
        int flags = keys[10] ? 3 : 1;
        for (int i = 0; i < 10; ++i) if (keys[i]) flags |= 1 << (8 + i);
        return flags;
    }

    static String uuid(String descriptor, int duplicate) {
        if (duplicate != 0) descriptor += "\0" + duplicate;
        return UUID.nameUUIDFromBytes(descriptor.getBytes(StandardCharsets.UTF_8)).toString();
    }

    private static final class Slot {
        InputDevice device;
        final String uuid;
        int sentFlags;
        final SparseIntArray held = new SparseIntArray();  // physical key -> usage sent on key down
        int locks = -1;  // Android lock state at last key event
        int requested = -1, controlled;
        LightsManager.LightsSession lights;

        Slot(InputDevice device, String uuid) {
            this.device = device;
            this.uuid = uuid;
        }

        int capabilities() {
            return flags(device.hasKeys(CAPABILITIES));
        }
    }

    private static final int[] KEYPAD = {
        KeyEvent.KEYCODE_NUMPAD_0, KeyEvent.KEYCODE_NUMPAD_1, KeyEvent.KEYCODE_NUMPAD_2, KeyEvent.KEYCODE_NUMPAD_3,
        KeyEvent.KEYCODE_NUMPAD_4, KeyEvent.KEYCODE_NUMPAD_5, KeyEvent.KEYCODE_NUMPAD_6, KeyEvent.KEYCODE_NUMPAD_7,
        KeyEvent.KEYCODE_NUMPAD_8, KeyEvent.KEYCODE_NUMPAD_9,
    };

    private static boolean isKeyboard(InputDevice d) {
        if (d == null || d.isVirtual() || !d.supportsSource(InputDevice.SOURCE_KEYBOARD)
                || (Build.VERSION.SDK_INT >= 27 && !d.isEnabled()) || (Build.VERSION.SDK_INT >= 29 && !d.isExternal()))
            return false;
        if (d.getKeyboardType() == InputDevice.KEYBOARD_TYPE_ALPHABETIC) return true;
        // Android also labels remotes, media controls and controller buttons
        // non-alphabetic keyboards. Require actual keypad digits, not 0..9.
        if (d.getKeyboardType() != InputDevice.KEYBOARD_TYPE_NON_ALPHABETIC
                || d.supportsSource(InputDevice.SOURCE_GAMEPAD) || d.supportsSource(InputDevice.SOURCE_JOYSTICK))
            return false;
        for (boolean digit : d.hasKeys(KEYPAD)) if (!digit) return false;
        return true;
    }

    private static int find(Slot[] slots, int id) {
        for (int i = 0; i < SLOTS; ++i) if (slots[i] != null && slots[i].device.getId() == id) return i;
        return -1;
    }

    // A descriptor survives replugging. Android permits two indistinguishable devices
    // to share it; give each a distinct name without changing the surviving one's.
    private static String identity(Slot[] slots, InputDevice device) {
        for (int n = 0; ; ++n) {
            String uuid = uuid(device.getDescriptor(), n);
            boolean used = false;
            for (Slot s : slots) if (s != null && s.uuid.equals(uuid)) used = true;
            if (!used) return uuid;
        }
    }

    /** Boot and the first panel connection enumerate alike. Subsequently keep live
     * devices in their slots even if an earlier one vanished or Android added a ninth. */
    private static Slot[] devices(Slot[] previous) {
        Slot[] next = new Slot[SLOTS];
        if (previous != null) for (int i = 0; i < SLOTS; ++i) {
            Slot s = previous[i];
            if (s == null) continue;
            InputDevice d = InputDevice.getDevice(s.device.getId());
            if (!isKeyboard(d) || !d.getDescriptor().equals(s.device.getDescriptor())) continue;
            boolean same = d.getVendorId() == s.device.getVendorId() && d.getProductId() == s.device.getProductId()
                    && d.getName().equals(s.device.getName());
            if (same) s.device = d;
            next[i] = same ? s : new Slot(d, s.uuid);
        }
        int free = 0;
        int[] ids = InputDevice.getDeviceIds();
        Arrays.sort(ids);
        for (int id : ids) {
            while (free < SLOTS && next[free] != null) ++free;
            if (free == SLOTS) break;
            if (find(next, id) != -1) continue;
            InputDevice d = InputDevice.getDevice(id);
            if (isKeyboard(d)) next[free] = new Slot(d, identity(next, d));
        }
        return next;
    }

    static void bootArguments(List<String> cmd) {
        Slot[] devices = devices(null);
        for (int i = 0; i < SLOTS; ++i) {
            Slot s = devices[i];
            if (s == null) continue;
            cmd.add("--keyboard");
            cmd.add(Integer.toString(i));
            cmd.add(Integer.toString(s.device.getVendorId()));
            cmd.add(Integer.toString(s.device.getProductId()));
            cmd.add(Integer.toString(s.capabilities()));
            cmd.add(s.uuid);
            cmd.add(s.device.getName());
        }
    }

    // hasKeys queries the input service, not the identity of the cached Java object.
    // Refresh IDKB in place: changing the modifier set must not break a held chord.
    private void announce(int i, Slot s, boolean force) {
        int flags = s.capabilities();
        if (!force && flags == s.sentFlags) return;
        link.keyboardDevice(i, s.device, s.uuid, flags);
        s.sentFlags = flags;
    }

    synchronized void devicesChanged() {
        Slot[] next = devices(slots);
        for (int i = 0; i < SLOTS; ++i) {
            Slot old = slots == null ? null : slots[i];
            Slot s = next[i];
            if (old != null && old != s) {
                release(i, old);
                closeLights(old);
                if (online) link.keyboardDevice(i, null, null, 0);
            }
            if (online && s != null) announce(i, s, false);
        }
        slots = next;
    }

    synchronized void connected() {
        online = true;
        if (slots == null) return;  // no external keyboards on the watch or Mac
        // Clear boot identities that vanished before the panel connected.
        slots = devices(slots);
        for (int i = 0; i < SLOTS; ++i) {
            Slot s = slots[i];
            if (s == null) link.keyboardDevice(i, null, null, 0);
            else announce(i, s, true);
        }
    }

    synchronized void disconnected() {
        online = false;
        if (slots == null) return;
        for (Slot s : slots) if (s != null) {
            s.held.clear();
            s.requested = s.locks = -1;
            closeLights(s);
        }
    }

    /** Do not synthesize modifiers from getMetaState(): Android merges them across
     * keyboards. Match releases by physical key even if the layout changed meanwhile. */
    synchronized boolean key(KeyEvent e) {
        if (slots == null || !e.isFromSource(InputDevice.SOURCE_KEYBOARD)) return false;
        boolean down = e.getAction() == KeyEvent.ACTION_DOWN;
        if (!down && e.getAction() != KeyEvent.ACTION_UP) return false;
        int i = find(slots, e.getDeviceId());
        if (i < 0) {
            if (!isKeyboard(e.getDevice())) return false;
            devicesChanged();  // the first key can precede the device listener
            i = find(slots, e.getDeviceId());
            if (i < 0) return false;
        }
        Slot s = slots[i];
        int scan = e.getScanCode(), code = e.getKeyCode();
        int physical = scan != 0 ? scan : ~code;
        int held = s.held.get(physical);
        int key = held != 0 ? held : usage(code, scan);
        if (key == 0) return false;
        if (!online || !focused || (down && e.getRepeatCount() != 0)) return true;  // iOS repeats
        int locks = (e.isNumLockOn() ? 1 : 0) | (e.isCapsLockOn() ? 2 : 0) | (e.isScrollLockOn() ? 4 : 0);
        if (s.locks != locks) {
            boolean first = s.locks < 0;
            s.locks = locks;
            if (s.requested >= 0 && (first || !down)) reportMismatch(i, s);
        }
        if (down) {
            if (held != 0) return true;
            boolean duplicate = s.held.indexOfValue(key) >= 0;
            s.held.put(physical, key);
            if (duplicate) return true;
        } else {
            if (held == 0) return true;
            s.held.delete(physical);
            if (s.held.indexOfValue(key) >= 0) return true;
        }
        link.keyboardKey(e.getEventTime() * 1_000_000L, i, key >>> 16, key & 0xffff, down);
        return true;
    }

    private void release(int i, Slot s) {
        // Finish chords before releasing their modifiers.
        for (int pass = 0; pass < 2; ++pass) {
            for (int j = s.held.size() - 1; j >= 0; --j) {
                int key = s.held.valueAt(j);
                if (pass == 0 && (key == FN || key >= (KEYBOARD | 0xE0) && key <= (KEYBOARD | 0xE7))) continue;
                s.held.removeAt(j);
                if (s.held.indexOfValue(key) < 0) link.keyboardKey(0, i, key >>> 16, key & 0xffff, false);
            }
        }
    }

    /** While minimized or behind a dialog the panel may still receive output, but
     * the foreground app owns the indicators. Remember only iOS's latest request. */
    synchronized void focus(boolean active) {
        if (focused == active) return;
        focused = active;
        if (slots == null) return;
        for (int i = 0; i < SLOTS; ++i) {
            Slot s = slots[i];
            if (s == null) continue;
            if (!active) {
                release(i, s);
                s.locks = -1;
                closeLights(s);
            } else if (s.requested >= 0) leds(i, s.requested);
        }
    }

    // Android has no lock LED type. Some drivers expose the Linux LED function
    // (e.g. input3::capslock) as a named input light. Never use ordinal, RGB strips,
    // player indicators or keyboard backlighting as a substitute.
    static int lockBit(String name) {
        switch (name.substring(name.lastIndexOf(':') + 1)) {
            case "numlock": return 1;
            case "capslock": return 2;
            case "scrolllock": return 4;
            default: return 0;
        }
    }

    @android.annotation.TargetApi(31)
    private static int setLights(Slot s) {
        LightsManager manager = s.device.getLightsManager();
        LightsRequest.Builder request = null;
        int mask = 0;
        for (Light light : manager.getLights()) {
            if (light.getType() != Light.LIGHT_TYPE_INPUT || !light.hasBrightnessControl() || light.hasRgbControl()) continue;
            int bit = lockBit(light.getName());
            if (bit == 0) continue;
            mask |= bit;
            if (request == null) request = new LightsRequest.Builder();
            int color = (s.requested & bit) == 0 ? 0 : 0xffffffff;
            request.addLight(light, new LightState.Builder().setColor(color).build());
        }
        if (request != null) {
            if (s.lights == null) s.lights = manager.openSession();
            s.lights.requestLights(request.build());
        }
        return mask;
    }

    private static void closeLights(Slot s) {
        if (s.lights == null) return;
        try { s.lights.close(); }
        catch (SecurityException | IllegalArgumentException | IllegalStateException e) {
            android.util.Log.w("iDroid", "Cannot release keyboard indicators", e);
        }
        s.lights = null;
        s.controlled = 0;
    }

    private static void reportMismatch(int i, Slot s) {
        if (s.locks >= 0 && ((s.locks ^ s.requested) & ~s.controlled) != 0)
            android.util.Log.d("iDroid", "Keyboard " + i + " lock indicators: iOS " + s.requested
                    + ", Android " + s.locks + ", writable " + s.controlled);
    }

    synchronized void leds(int slot, int mask) {
        if (!online || slots == null || slot < 0 || slot >= SLOTS) return;
        Slot s = slots[slot];
        if (s == null) return;
        s.requested = mask & 7;
        if (!focused) return;
        if (Build.VERSION.SDK_INT >= 31) {
            try { s.controlled = setLights(s); }
            catch (SecurityException | IllegalArgumentException | IllegalStateException e) {
                android.util.Log.w("iDroid", "Keyboard indicators unavailable", e);
                closeLights(s);
            }
        }
        reportMismatch(slot, s);
    }
}
