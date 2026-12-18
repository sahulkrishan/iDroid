// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.LocaleManager;
import android.content.Context;
import android.content.res.Configuration;
import android.os.Build;
import android.os.LocaleList;

import java.util.Locale;

/**
 * The language choices in Settings. The app language changes only this app's resources
 * through wrapped contexts; it leaves the guest's preferences alone. The guest language
 * defaults to following Android and, when set explicitly, overrides iOS's
 * AppleLanguages/AppleLocale through Locales.apply before each boot.
 */
final class AppLanguage {
    private static final String PREFS = "panel";
    private static final String KEY = "language";
    private static final String GUEST_KEY = "guest-language";

    /** BCP 47 tags offered in Settings; "" follows Android (or the app's default). */
    static final String[] TAGS = {"", "en-US", "es-ES", "id-ID", "tr-TR", "ja-JP", "zh-CN"};
    /** Each language's name in itself; the first is replaced by a translated resource. */
    private static final String[] NATIVE_NAMES = {null, "English", "Español", "Bahasa Indonesia", "Türkçe", "日本語", "简体中文"};

    private AppLanguage() { }

    static String saved(Context c) {
        String tag = c.getSharedPreferences(PREFS, Context.MODE_PRIVATE).getString(KEY, "");
        return indexOf(tag) >= 0 ? tag : "";
    }

    static int selected(Context c) {
        return Math.max(0, indexOf(saved(c)));
    }

    static void save(Context c, String tag) {
        int i = indexOf(tag);
        c.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit()
                .putString(KEY, i >= 0 ? tag : "").apply();
    }

    static String[] labels(Context c) {
        String[] labels = new String[TAGS.length];
        labels[0] = c.getString(R.string.settings_language_system);
        for (int i = 1; i < TAGS.length; i++) labels[i] = NATIVE_NAMES[i];
        return labels;
    }

    static String summary(Context c) {
        return labels(c)[selected(c)];
    }

    static String guest(Context c) {
        String tag = c.getSharedPreferences(PREFS, Context.MODE_PRIVATE).getString(GUEST_KEY, "");
        return indexOf(tag) >= 0 ? tag : "";
    }

    static int guestSelected(Context c) {
        return Math.max(0, indexOf(guest(c)));
    }

    static void saveGuest(Context c, String tag) {
        int i = indexOf(tag);
        c.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit()
                .putString(GUEST_KEY, i >= 0 ? tag : "").apply();
    }

    static String[] guestLabels(Context c) {
        String[] labels = new String[TAGS.length];
        labels[0] = c.getString(R.string.settings_language_guest_system);
        for (int i = 1; i < TAGS.length; i++) labels[i] = NATIVE_NAMES[i];
        return labels;
    }

    static String guestSummary(Context c) {
        return guestLabels(c)[guestSelected(c)];
    }

    /** The languages for the guest; Android's system list unless a guest language is set. */
    static LocaleList guestLocales(Context c) {
        String tag = guest(c);
        if (!tag.isEmpty()) return new LocaleList(Locale.forLanguageTag(tag));
        if (Build.VERSION.SDK_INT >= 33) {
            LocaleList system = systemLocales33(c);
            if (system != null && !system.isEmpty()) return system;
        }
        LocaleList list = LocaleList.getDefault();
        return list.isEmpty() ? new LocaleList(Locale.getDefault()) : list;
    }

    @android.annotation.TargetApi(33)
    private static LocaleList systemLocales33(Context c) {
        LocaleManager lm = c.getSystemService(LocaleManager.class);
        return lm == null ? null : lm.getSystemLocales();
    }

    /**
     * The locale the saved app language selects. With no saved language, the unwrapped
     * application context holds the system-resolved locale even when this screen still carries
     * the configuration of a language override that was just cleared.
     */
    static Locale locale(Context c) {
        String tag = saved(c);
        if (!tag.isEmpty()) return Locale.forLanguageTag(tag);
        Context app = c.getApplicationContext();
        Context base = app instanceof android.content.ContextWrapper
                ? ((android.content.ContextWrapper) app).getBaseContext() : app;
        LocaleList all = (base != null ? base : c).getResources().getConfiguration().getLocales();
        return all.isEmpty() ? Locale.getDefault() : all.get(0);
    }

    /** A context whose resources use the chosen language, or base for the system default. */
    static Context wrap(Context base) {
        return wrap(base, saved(base));
    }

    static Context wrap(Context base, String tag) {
        if (tag == null || tag.isEmpty()) return base;
        Locale locale = Locale.forLanguageTag(tag);
        Configuration config = new Configuration(base.getResources().getConfiguration());
        config.setLocales(new LocaleList(locale));
        config.setLayoutDirection(locale);
        return base.createConfigurationContext(config);
    }

    /** Whether a screen made before a language change needs to be made again. */
    static boolean needsRefresh(Context c) {
        Locale want = locale(c);
        Locale have = c.getResources().getConfiguration().getLocales().get(0);
        return !have.getLanguage().equals(want.getLanguage())
                || !have.getCountry().equals(want.getCountry());
    }

    private static int indexOf(String tag) {
        if (tag == null) return 0;
        for (int i = 0; i < TAGS.length; i++) if (TAGS[i].equals(tag)) return i;
        return -1;
    }
}
