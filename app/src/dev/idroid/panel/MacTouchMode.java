// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.SharedPreferences;

/** The key bar temporarily switches the selected direct mode to a relative trackpad. */
enum MacTouchMode {
    TOUCHSCREEN(R.string.settings_mac_touchscreen),
    TRACKPAD(R.string.settings_mac_trackpad),
    MOUSE(R.string.settings_mac_mouse);

    private static final String PAD = "mac_trackpad";
    private static final String DIRECT_MOUSE = "mac_touch_mouse";
    final int label;

    MacTouchMode(int label) {
        this.label = label;
    }

    static boolean changed(String key) {
        return key == null || PAD.equals(key) || DIRECT_MOUSE.equals(key);
    }

    static MacTouchMode direct(SharedPreferences prefs) {
        return prefs.getBoolean(DIRECT_MOUSE, false) ? MOUSE : TOUCHSCREEN;
    }

    static MacTouchMode get(SharedPreferences prefs) {
        return prefs.getBoolean(PAD, false) ? TRACKPAD : direct(prefs);
    }

    static void choose(Ui ui, SharedPreferences prefs) {
        MacTouchMode[] modes = values();
        String[] labels = new String[modes.length];
        for (int i = 0; i < modes.length; ++i) labels[i] = ui.a.getString(modes[i].label);
        ui.choose(ui.a.getString(R.string.settings_mac_touch), labels, get(prefs).ordinal(),
                which -> modes[which].select(prefs));
    }

    void select(SharedPreferences prefs) {
        SharedPreferences.Editor edit = prefs.edit().putBoolean(PAD, this == TRACKPAD);
        if (this != TRACKPAD) edit.putBoolean(DIRECT_MOUSE, this == MOUSE);
        edit.apply();
    }
}
