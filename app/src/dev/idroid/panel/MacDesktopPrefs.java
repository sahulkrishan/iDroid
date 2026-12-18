// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.content.SharedPreferences;
import android.media.MediaCodecInfo;
import android.media.MediaCodecList;
import android.os.Build;
import android.provider.Settings;

import java.util.Collections;
import java.util.EnumSet;
import java.util.Locale;
import java.util.Set;

/**
 * Android SharedPreferences wrapper for "Desktop on a computer" configuration and
 * synchronization with MacControls' Alt/Cmd swap preference.
 */
final class MacDesktopPrefs {
    private static final String PREFS = "mac-desktop";
    private static final String KEY_ENABLED = "enabled";
    private static final String KEY_SETUP_DONE = "setup_done";
    private static final String KEY_HOST_OS = "host_os";
    private static final String KEY_MODE = "mode";
    private static final String KEY_PRESET = "preset";
    private static final String KEY_CUSTOM_W = "custom_w";
    private static final String KEY_CUSTOM_H = "custom_h";
    private static final String KEY_FORWARD_AUDIO = "forward_audio";
    private static final String KEY_TURN_SCREEN_OFF = "turn_screen_off";
    private static final String KEY_NATURAL_SCROLL = "natural_scroll";
    private static final String KEY_HIDE_OVERLAY = "hide_overlay";
    private static final String KEY_VIDEO_CODEC = "video_codec";
    private static final String KEY_VIDEO_BIT_RATE = "video_bit_rate";
    private static final String KEY_FULL_RANGE_COLOR = "full_range_color";

    private static volatile Set<MacDesktop.VideoCodec> cachedCodecs;

    private MacDesktopPrefs() { }

    /**
     * Queries MediaCodecList once per process for hardware encoders supporting surface input
     * (used by scrcpy virtual display / screen capture). Always retains H.264 as fallback.
     */
    static Set<MacDesktop.VideoCodec> availableVideoCodecs() {
        Set<MacDesktop.VideoCodec> cached = cachedCodecs;
        if (cached != null) return cached;
        EnumSet<MacDesktop.VideoCodec> found = EnumSet.of(MacDesktop.VideoCodec.H264);
        try {
            MediaCodecInfo[] infos = new MediaCodecList(MediaCodecList.REGULAR_CODECS).getCodecInfos();
            for (MediaCodecInfo info : infos) {
                if (!info.isEncoder() || !isHardwareEncoder(info)) continue;
                for (String type : info.getSupportedTypes()) {
                    MacDesktop.VideoCodec codec = MacDesktop.VideoCodec.fromMimeType(type);
                    if (codec == null || found.contains(codec)) continue;
                    try {
                        MediaCodecInfo.CodecCapabilities caps = info.getCapabilitiesForType(type);
                        if (caps != null && supportsSurfaceInput(caps)) {
                            found.add(codec);
                        }
                    } catch (IllegalArgumentException ignored) {
                    }
                }
            }
        } catch (RuntimeException ignored) {
        }
        Set<MacDesktop.VideoCodec> result = Collections.unmodifiableSet(found);
        cachedCodecs = result;
        return result;
    }

    private static boolean isHardwareEncoder(MediaCodecInfo info) {
        if (Build.VERSION.SDK_INT >= 29) {
            return !info.isAlias() && info.isHardwareAccelerated() && !info.isSoftwareOnly();
        }
        String name = info.getName().toLowerCase(Locale.ROOT);
        return !name.startsWith("omx.google.") && !name.startsWith("c2.android.");
    }

    private static boolean supportsSurfaceInput(MediaCodecInfo.CodecCapabilities caps) {
        if (caps.colorFormats == null) return false;
        for (int fmt : caps.colorFormats) {
            if (fmt == MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface) return true;
        }
        return false;
    }

    private static SharedPreferences prefs(Context c) {
        return c.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
    }

    static MacDesktop.Config load(Context c) {
        SharedPreferences p = prefs(c);
        MacDesktop.Config cfg = new MacDesktop.Config();
        cfg.enabled = p.getBoolean(KEY_ENABLED, false);
        cfg.setupDone = p.getBoolean(KEY_SETUP_DONE, false);
        cfg.hostOs = MacDesktop.HostOs.fromName(p.getString(KEY_HOST_OS, null));
        cfg.mode = MacDesktop.Mode.fromName(p.getString(KEY_MODE, null), Build.VERSION.SDK_INT);
        cfg.preset = MacDesktop.Preset.fromName(p.getString(KEY_PRESET, null));
        int rawW = p.getInt(KEY_CUSTOM_W, MacDesktop.DEFAULT_WIDTH);
        int rawH = p.getInt(KEY_CUSTOM_H, MacDesktop.DEFAULT_HEIGHT);
        cfg.customWidth = MacDesktop.clampWidth(Math.max(rawW, rawH));
        cfg.customHeight = MacDesktop.clampHeight(Math.min(rawW, rawH));
        cfg.forwardAudio = p.getBoolean(KEY_FORWARD_AUDIO, true);
        cfg.turnScreenOff = p.getBoolean(KEY_TURN_SCREEN_OFF, true);
        cfg.naturalScroll = p.getBoolean(KEY_NATURAL_SCROLL, false);
        cfg.hideOverlay = p.getBoolean(KEY_HIDE_OVERLAY, true);
        cfg.videoCodec = MacDesktop.VideoCodec.parseSaved(p.getString(KEY_VIDEO_CODEC, null));
        cfg.videoBitRate = MacDesktop.VideoBitRate.fromName(p.getString(KEY_VIDEO_BIT_RATE, null));
        cfg.fullRangeColor = p.getBoolean(KEY_FULL_RANGE_COLOR, true);
        return cfg;
    }

    static void save(Context c, MacDesktop.Config cfg) {
        if (cfg == null) return;
        int w = MacDesktop.clampWidth(Math.max(cfg.customWidth, cfg.customHeight));
        int h = MacDesktop.clampHeight(Math.min(cfg.customWidth, cfg.customHeight));
        SharedPreferences.Editor ed = prefs(c).edit()
                .putBoolean(KEY_ENABLED, cfg.enabled)
                .putBoolean(KEY_SETUP_DONE, cfg.setupDone)
                .putString(KEY_HOST_OS, (cfg.hostOs != null ? cfg.hostOs : MacDesktop.HostOs.MACOS).name())
                .putString(KEY_MODE, (cfg.mode != null ? cfg.mode : MacDesktop.Mode.defaultModeForApi(Build.VERSION.SDK_INT)).name())
                .putString(KEY_PRESET, (cfg.preset != null ? cfg.preset : MacDesktop.Preset.AUTO).name())
                .putInt(KEY_CUSTOM_W, w)
                .putInt(KEY_CUSTOM_H, h)
                .putBoolean(KEY_FORWARD_AUDIO, cfg.forwardAudio)
                .putBoolean(KEY_TURN_SCREEN_OFF, cfg.turnScreenOff)
                .putBoolean(KEY_NATURAL_SCROLL, cfg.naturalScroll)
                .putBoolean(KEY_HIDE_OVERLAY, cfg.hideOverlay)
                .putString(KEY_VIDEO_BIT_RATE, (cfg.videoBitRate != null ? cfg.videoBitRate : MacDesktop.VideoBitRate.defaultBitRate()).name())
                .putBoolean(KEY_FULL_RANGE_COLOR, cfg.fullRangeColor);
        if (cfg.videoCodec != null) ed.putString(KEY_VIDEO_CODEC, cfg.videoCodec.name());
        else ed.remove(KEY_VIDEO_CODEC);
        ed.apply();
    }

    static boolean swapAltCmd(Context c) {
        return c.getSharedPreferences(MacControls.PREFS, Context.MODE_PRIVATE)
                .getBoolean(MacControls.PREF_SWAP_ALT_CMD, false);
    }

    static void setSwapAltCmd(Context c, boolean swap) {
        c.getSharedPreferences(MacControls.PREFS, Context.MODE_PRIVATE)
                .edit().putBoolean(MacControls.PREF_SWAP_ALT_CMD, swap).apply();
    }

    static boolean isUsbDebuggingEnabled(Context c) {
        try {
            return Settings.Global.getInt(c.getContentResolver(), Settings.Global.ADB_ENABLED, 0) == 1;
        } catch (RuntimeException e) {
            return false;
        }
    }
}
