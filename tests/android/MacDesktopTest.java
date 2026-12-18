// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.util.Collections;
import java.util.EnumSet;
import java.util.Set;

public final class MacDesktopTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    private static void checkEq(Object actual, Object expected, String msg) {
        if (actual == null ? expected != null : !actual.equals(expected)) {
            throw new AssertionError(msg + ": expected [" + expected + "] got [" + actual + "]");
        }
    }

    public static void main(String[] args) {
        // Default mode per Android API level
        check(MacDesktop.Mode.defaultModeForApi(26) == MacDesktop.Mode.MIRROR_SDK, "API 26");
        check(MacDesktop.Mode.defaultModeForApi(28) == MacDesktop.Mode.MIRROR_SDK, "API 28");
        check(MacDesktop.Mode.defaultModeForApi(29) == MacDesktop.Mode.VIRTUAL_SDK, "API 29");
        check(MacDesktop.Mode.defaultModeForApi(30) == MacDesktop.Mode.MIRROR_UHID, "API 30");
        check(MacDesktop.Mode.defaultModeForApi(34) == MacDesktop.Mode.MIRROR_UHID, "API 34");
        check(MacDesktop.Mode.defaultModeForApi(35) == MacDesktop.Mode.VIRTUAL_UHID, "API 35");
        check(MacDesktop.Mode.defaultModeForApi(36) == MacDesktop.Mode.VIRTUAL_UHID, "API 36");

        // API capability & supported mode boundaries
        check(!MacDesktop.Mode.supportsVirtualDisplay(28), "no virtual display on API 28");
        check(MacDesktop.Mode.supportsVirtualDisplay(29), "virtual display on API 29");
        check(!MacDesktop.Mode.supportsUhid(29), "no UHID on API 29");
        check(MacDesktop.Mode.supportsUhid(30), "UHID on API 30");
        check(!MacDesktop.Mode.supportsAudioForward(29), "no audio forward on API 29");
        check(MacDesktop.Mode.supportsAudioForward(30), "audio forward on API 30");
        checkEq(MacDesktop.Mode.supportedModesForApi(28).length, 2, "API 28 supported modes (MIRROR_SDK, EXTERNAL_DISPLAY)");
        checkEq(MacDesktop.Mode.supportedModesForApi(29).length, 3, "API 29 supported modes (+VIRTUAL_SDK)");
        checkEq(MacDesktop.Mode.supportedModesForApi(30).length, 4, "API 30 supported modes (+MIRROR_UHID)");
        checkEq(MacDesktop.Mode.supportedModesForApi(35).length, 5, "API 35 supported modes (+VIRTUAL_UHID)");
        check(MacDesktop.Mode.fromName("VIRTUAL_UHID", 28) == MacDesktop.Mode.MIRROR_SDK, "unsupported saved mode fallback API 28");
        check(MacDesktop.Mode.fromName("VIRTUAL_UHID", 29) == MacDesktop.Mode.VIRTUAL_SDK, "unsupported saved mode fallback API 29");

        // Default preset is AUTO and desktop input gating respects enabled flag
        MacDesktop.Config cfg = new MacDesktop.Config();
        check(cfg.preset == MacDesktop.Preset.AUTO, "default preset AUTO");
        check(cfg.videoCodec == null, "unset video codec follows device capability default");
        check(cfg.videoBitRate == MacDesktop.VideoBitRate.M40, "default video bitrate 40M");
        check(cfg.fullRangeColor, "default full-range BT.709 color enabled");
        check(!cfg.enabled, "disabled by default");
        check(!MacDesktop.effectiveHideOverlay(cfg), "hideOverlay gated off by default");
        check(!MacDesktop.effectiveNaturalScroll(cfg), "naturalScroll gated off by default");
        cfg.naturalScroll = true;
        check(!MacDesktop.effectiveHideOverlay(cfg), "hideOverlay gated off while disabled");
        check(!MacDesktop.effectiveNaturalScroll(cfg), "naturalScroll gated off while disabled");
        cfg.enabled = true;
        check(MacDesktop.effectiveHideOverlay(cfg), "hideOverlay active when enabled");
        check(MacDesktop.effectiveNaturalScroll(cfg), "naturalScroll active when enabled");
        cfg.enabled = false;
        check(!MacDesktop.effectiveHideOverlay(cfg), "hideOverlay disabled again");
        check(!MacDesktop.effectiveNaturalScroll(cfg), "naturalScroll disabled again");

        checkEq(MacDesktop.Preset.fromName(null), MacDesktop.Preset.AUTO, "fromName(null)");
        checkEq(MacDesktop.Preset.fromName("UNKNOWN"), MacDesktop.Preset.AUTO, "fromName(unknown)");

        // AUTO geometry resolution
        int[] autoPhone = MacDesktop.resolveGeometry(cfg, 1080, 2400, 420);
        checkEq(MacDesktop.panelSpec(autoPhone), "2400x1080@420", "AUTO portrait phone -> landscape");
        int[] autoSmall = MacDesktop.resolveGeometry(cfg, 800, 600, 240);
        checkEq(MacDesktop.panelSpec(autoSmall), "1920x1080@240", "AUTO small fallback");
        int[] auto4k = MacDesktop.resolveGeometry(cfg, 3840, 2160, 300);
        checkEq(MacDesktop.panelSpec(auto4k), "2560x1440@300", "AUTO 4K capped keeping 16:9");

        // Local display geometry resolution with optional width cap
        checkEq(MacDesktop.panelSpec(MacDesktop.resolveLocalGeometry(0, 1800, 2880, 320)),
                "2560x1600@320", "local AUTO 16:10 tablet preserves 2560 cap and display DPI");
        checkEq(MacDesktop.panelSpec(MacDesktop.resolveLocalGeometry(1920, 1800, 2880, 320)),
                "1920x1200@160", "local 1920 cap uses 16:10 and 1.0x desktop DPI");
        checkEq(MacDesktop.panelSpec(MacDesktop.resolveLocalGeometry(1600, 1800, 2880, 320)),
                "1600x1000@144", "local 1600 cap uses 16:10 and 1.0x desktop DPI");
        checkEq(MacDesktop.panelSpec(MacDesktop.resolveLocalGeometry(1440, 1800, 2880, 320)),
                "1440x900@144", "local 1440 cap uses 16:10 and 1.0x desktop DPI");
        checkEq(MacDesktop.panelSpec(MacDesktop.resolveLocalGeometry(1280, 1800, 2880, 320)),
                "1280x800@120", "local 1280 cap uses 16:10 and 1.0x desktop DPI");
        checkEq(MacDesktop.panelSpec(MacDesktop.resolveLocalGeometry(1600, 1080, 2400, 420)),
                "1600x720@144", "local 1600 cap on tall phone keeps aspect ratio");
        checkEq(MacDesktop.panelSpec(MacDesktop.resolveLocalGeometry(0, 800, 600, 240)),
                "1920x1080@240", "local AUTO small display fallback");

        // External display ignores local cap; Desktop mode overrides local cap
        MacDesktop.Config localOff = new MacDesktop.Config();
        localOff.enabled = false;
        checkEq(MacDesktop.panelSpec(MacDesktop.resolvePanelGeometry(localOff, false, 1440, 1800, 2880, 320)),
                "1440x900@144", "local mode applies local cap on built-in display");
        checkEq(MacDesktop.panelSpec(MacDesktop.resolvePanelGeometry(localOff, true, 1440, 3840, 2160, 300)),
                "2560x1440@300", "external monitor ignores local cap");
        MacDesktop.Config desktopOn = new MacDesktop.Config();
        desktopOn.enabled = true;
        desktopOn.preset = MacDesktop.Preset.FHD_16_9;
        checkEq(MacDesktop.panelSpec(MacDesktop.resolvePanelGeometry(desktopOn, false, 1440, 1800, 2880, 320)),
                "1920x1080@160", "desktop mode overrides local cap");

        // Chooser deduplication and selection on different display sizes
        int[] allCaps = {0, 1920, 1600, 1440, 1280};
        int[] tabletChoices = MacDesktop.localResolutionChoiceCaps(allCaps, 1800, 2880, 320);
        checkEq(tabletChoices.length, 5, "2880x1800 tablet exposes all 5 caps");
        checkEq(MacDesktop.selectedLocalResolutionIndex(tabletChoices, 1440, 1800, 2880, 320), 3,
                "saved 1440 selects index 3 on tablet");
        int[] midChoices = MacDesktop.localResolutionChoiceCaps(allCaps, 900, 1440, 240);
        checkEq(midChoices.length, 3, "1440x900 display drops duplicate 1920 and 1600 caps");
        check(midChoices[0] == 0 && midChoices[1] == 1440 && midChoices[2] == 1280,
                "1440x900 keeps Auto, 1440, 1280");
        checkEq(MacDesktop.selectedLocalResolutionIndex(midChoices, 1920, 900, 1440, 240), 1,
                "saved 1920 on 1440x900 maps to matching 1440 choice");
        int[] narrowChoices = MacDesktop.localResolutionChoiceCaps(allCaps, 800, 1280, 240);
        checkEq(narrowChoices.length, 2, "1280x800 display keeps Auto and 1280 only");
        check(narrowChoices[0] == 0 && narrowChoices[1] == 1280, "1280x800 choices");
        checkEq(MacDesktop.selectedLocalResolutionIndex(narrowChoices, 1600, 800, 1280, 240), 1,
                "saved 1600 on 1280x800 maps to 1280");

        // Fixed presets
        cfg.preset = MacDesktop.Preset.FHD_16_9;
        checkEq(MacDesktop.panelSpec(MacDesktop.resolveGeometry(cfg, 1080, 2400, 420)),
                "1920x1080@160", "FHD 16:9");
        cfg.preset = MacDesktop.Preset.WQXGA_16_10;
        checkEq(MacDesktop.panelSpec(MacDesktop.resolveGeometry(cfg, 1080, 2400, 420)),
                "2560x1600@220", "WQXGA 16:10");

        // Custom resolution: portrait normalization, even rounding, bounds clamping
        cfg.preset = MacDesktop.Preset.CUSTOM;
        cfg.customWidth = 769;
        cfg.customHeight = 1365;
        int[] customLandscape = MacDesktop.resolveGeometry(cfg, 0, 0, 0);
        check(customLandscape[0] == 1364 && customLandscape[1] == 768,
                "custom portrait-to-landscape & even rounding");

        cfg.customWidth = 100;
        cfg.customHeight = 9999;
        int[] customClamped = MacDesktop.resolveGeometry(cfg, 0, 0, 0);
        check(customClamped[0] == MacDesktop.MAX_WIDTH && customClamped[1] == MacDesktop.MIN_HEIGHT,
                "custom landscape clamping");

        // Install commands per host OS (macOS includes adb prerequisite)
        checkEq(MacDesktop.HostOs.MACOS.installCommand(),
                "brew install scrcpy && brew install --cask android-platform-tools", "macOS install");
        checkEq(MacDesktop.HostOs.WINDOWS.installCommand(), "winget install Genymobile.scrcpy", "Windows install");
        checkEq(MacDesktop.HostOs.LINUX.installCommand(), "sudo apt install scrcpy", "Linux install");

        // Video codec MIME mapping, encoder capability sets, and fallback behavior
        check(MacDesktop.VideoCodec.fromMimeType("video/hevc") == MacDesktop.VideoCodec.H265, "mime hevc");
        check(MacDesktop.VideoCodec.fromMimeType("video/avc") == MacDesktop.VideoCodec.H264, "mime avc");
        check(MacDesktop.VideoCodec.fromMimeType("video/av01") == MacDesktop.VideoCodec.AV1, "mime av01");
        check(MacDesktop.VideoCodec.fromMimeType("VIDEO/HEVC") == MacDesktop.VideoCodec.H265, "mime uppercase");
        check(MacDesktop.VideoCodec.fromMimeType("video/vp9") == null, "unknown mime");
        check(MacDesktop.VideoCodec.fromMimeType(null) == null, "null mime");

        Set<MacDesktop.VideoCodec> avcOnly = Collections.singleton(MacDesktop.VideoCodec.H264);
        Set<MacDesktop.VideoCodec> emptySet = EnumSet.noneOf(MacDesktop.VideoCodec.class);
        Set<MacDesktop.VideoCodec> hevcCapable = EnumSet.of(MacDesktop.VideoCodec.H264, MacDesktop.VideoCodec.H265);
        Set<MacDesktop.VideoCodec> allCodecs = EnumSet.of(
                MacDesktop.VideoCodec.H264, MacDesktop.VideoCodec.H265, MacDesktop.VideoCodec.AV1);
        Set<MacDesktop.VideoCodec> av1NoHevc = EnumSet.of(MacDesktop.VideoCodec.H264, MacDesktop.VideoCodec.AV1);

        // AVC-only / empty capability sets always fall back to H.264
        check(MacDesktop.VideoCodec.defaultCodec(avcOnly) == MacDesktop.VideoCodec.H264, "AVC-only default H264");
        check(MacDesktop.VideoCodec.defaultCodec(emptySet) == MacDesktop.VideoCodec.H264, "empty set default H264");
        checkEq(MacDesktop.VideoCodec.supportedCodecs(avcOnly).length, 1, "AVC-only supported count");
        check(MacDesktop.VideoCodec.supportedCodecs(avcOnly)[0] == MacDesktop.VideoCodec.H264, "AVC-only codec");
        checkEq(MacDesktop.VideoCodec.supportedCodecs(emptySet).length, 1, "empty set still retains H264");
        check(MacDesktop.VideoCodec.fromName(null, avcOnly) == MacDesktop.VideoCodec.H264, "AVC-only null fallback");
        check(MacDesktop.VideoCodec.fromName("H265", avcOnly) == MacDesktop.VideoCodec.H264, "AVC-only H265 fallback");
        check(MacDesktop.VideoCodec.fromName("AV1", avcOnly) == MacDesktop.VideoCodec.H264, "AVC-only AV1 fallback");

        // Saved-preference parsing and absent vs unavailable resolution
        check(MacDesktop.VideoCodec.parseSaved("H265") == MacDesktop.VideoCodec.H265, "parseSaved H265");
        check(MacDesktop.VideoCodec.parseSaved("H264") == MacDesktop.VideoCodec.H264, "parseSaved H264");
        check(MacDesktop.VideoCodec.parseSaved("AV1") == MacDesktop.VideoCodec.AV1, "parseSaved AV1");
        check(MacDesktop.VideoCodec.parseSaved(null) == null, "parseSaved null");
        check(MacDesktop.VideoCodec.parseSaved("UNKNOWN") == null, "parseSaved unknown");

        check(MacDesktop.VideoCodec.resolve(null, hevcCapable) == MacDesktop.VideoCodec.H265, "absent -> H265 on HEVC");
        check(MacDesktop.VideoCodec.resolve(null, avcOnly) == MacDesktop.VideoCodec.H264, "absent -> H264 on AVC-only");
        check(MacDesktop.VideoCodec.resolve(MacDesktop.VideoCodec.AV1, hevcCapable) == MacDesktop.VideoCodec.H264,
                "unavailable saved AV1 -> H264 (not HEVC)");
        check(MacDesktop.VideoCodec.resolve(MacDesktop.VideoCodec.H265, avcOnly) == MacDesktop.VideoCodec.H264,
                "unavailable saved H265 -> H264");
        check(MacDesktop.VideoCodec.resolve(MacDesktop.VideoCodec.H265, av1NoHevc) == MacDesktop.VideoCodec.H264,
                "unavailable saved H265 on AV1+AVC -> H264");
        check(MacDesktop.VideoCodec.resolve(MacDesktop.VideoCodec.AV1, allCodecs) == MacDesktop.VideoCodec.AV1,
                "available saved AV1 preserved");

        // HEVC + AVC capable device
        check(MacDesktop.VideoCodec.defaultCodec(hevcCapable) == MacDesktop.VideoCodec.H265, "HEVC default H265");
        checkEq(MacDesktop.VideoCodec.supportedCodecs(hevcCapable).length, 2, "HEVC+AVC supported count");
        check(MacDesktop.VideoCodec.supportedCodecs(hevcCapable)[0] == MacDesktop.VideoCodec.H265, "HEVC first");
        check(MacDesktop.VideoCodec.supportedCodecs(hevcCapable)[1] == MacDesktop.VideoCodec.H264, "H264 second");
        check(MacDesktop.VideoCodec.fromName(null, hevcCapable) == MacDesktop.VideoCodec.H265, "HEVC null -> H265");
        check(MacDesktop.VideoCodec.fromName("AV1", hevcCapable) == MacDesktop.VideoCodec.H264,
                "unavailable AV1 -> H264 on HEVC+AVC");
        check(MacDesktop.VideoCodec.fromName("H264", hevcCapable) == MacDesktop.VideoCodec.H264, "explicit H264 kept");
        check(MacDesktop.VideoCodec.fromName("UNKNOWN", hevcCapable) == MacDesktop.VideoCodec.H265, "unknown -> H265");

        // AV1 + HEVC + AVC capable device
        checkEq(MacDesktop.VideoCodec.supportedCodecs(allCodecs).length, 3, "all codecs supported count");
        check(MacDesktop.VideoCodec.fromName("AV1", allCodecs) == MacDesktop.VideoCodec.AV1, "AV1 preserved");

        // AV1 + AVC without HEVC
        check(MacDesktop.VideoCodec.defaultCodec(av1NoHevc) == MacDesktop.VideoCodec.H264, "AV1+AVC default H264");
        check(MacDesktop.VideoCodec.fromName("H265", av1NoHevc) == MacDesktop.VideoCodec.H264, "H265 -> H264 without HEVC");
        check(MacDesktop.VideoCodec.fromName("AV1", av1NoHevc) == MacDesktop.VideoCodec.AV1, "AV1 kept without HEVC");

        check(MacDesktop.VideoBitRate.defaultBitRate() == MacDesktop.VideoBitRate.M40, "default bitrate M40");
        check(MacDesktop.VideoBitRate.fromName("M24") == MacDesktop.VideoBitRate.M24, "fromName M24");
        check(MacDesktop.VideoBitRate.fromName("M60") == MacDesktop.VideoBitRate.M60, "fromName M60");
        check(MacDesktop.VideoBitRate.fromName("M80") == MacDesktop.VideoBitRate.M80, "fromName M80");
        check(MacDesktop.VideoBitRate.fromName(null) == MacDesktop.VideoBitRate.M40, "null bitrate fallback");
        check(MacDesktop.VideoBitRate.fromName("UNKNOWN") == MacDesktop.VideoBitRate.M40, "unknown bitrate fallback");

        // Command generation on an AVC-only device omits --video-codec even if H265/AV1 was saved
        cfg.preset = MacDesktop.Preset.FHD_16_9;
        cfg.mode = MacDesktop.Mode.VIRTUAL_UHID;
        cfg.hostOs = MacDesktop.HostOs.MACOS;
        cfg.forwardAudio = true;
        cfg.videoCodec = MacDesktop.VideoCodec.H265;
        checkEq(MacDesktop.buildCommand(cfg, 1080, 2400, 420, 35, avcOnly),
                "scrcpy --new-display=1920x1080/160 --start-app=dev.idroid.panel --no-vd-system-decorations --fullscreen --keyboard=uhid --mouse=uhid --video-bit-rate=40M --video-codec-options=color-range=1,color-standard=1,color-transfer=3 --shortcut-mod=ralt --stay-awake",
                "AVC-only falls back to H264 for saved H265");
        cfg.videoCodec = MacDesktop.VideoCodec.AV1;
        checkEq(MacDesktop.buildCommand(cfg, 1080, 2400, 420, 35, avcOnly),
                "scrcpy --new-display=1920x1080/160 --start-app=dev.idroid.panel --no-vd-system-decorations --fullscreen --keyboard=uhid --mouse=uhid --video-bit-rate=40M --video-codec-options=color-range=1,color-standard=1,color-transfer=3 --shortcut-mod=ralt --stay-awake",
                "AVC-only falls back to H264 for saved AV1");
        // Default 5-arg overload uses conservative AVC-only fallback
        cfg.videoCodec = MacDesktop.VideoCodec.H265;
        checkEq(MacDesktop.buildCommand(cfg, 1080, 2400, 420, 35),
                "scrcpy --new-display=1920x1080/160 --start-app=dev.idroid.panel --no-vd-system-decorations --fullscreen --keyboard=uhid --mouse=uhid --video-bit-rate=40M --video-codec-options=color-range=1,color-standard=1,color-transfer=3 --shortcut-mod=ralt --stay-awake",
                "5-arg overload defaults to AVC-only");

        // Command generation across OSes, modes, codecs, bitrates, and API levels on HEVC-capable device
        cfg.videoCodec = MacDesktop.VideoCodec.fromName(null, hevcCapable);
        checkEq(MacDesktop.buildCommand(cfg, 1080, 2400, 420, 35, hevcCapable),
                "scrcpy --new-display=1920x1080/160 --start-app=dev.idroid.panel --no-vd-system-decorations --fullscreen --keyboard=uhid --mouse=uhid --video-codec=h265 --video-bit-rate=40M --video-codec-options=color-range=1,color-standard=1,color-transfer=3 --shortcut-mod=ralt --stay-awake",
                "macOS VIRTUAL_UHID");

        cfg.hostOs = MacDesktop.HostOs.WINDOWS;
        cfg.forwardAudio = false;
        checkEq(MacDesktop.buildCommand(cfg, 1080, 2400, 420, 35, hevcCapable),
                "scrcpy.exe --new-display=1920x1080/160 --start-app=dev.idroid.panel --no-vd-system-decorations --fullscreen --keyboard=uhid --mouse=uhid --video-codec=h265 --video-bit-rate=40M \"--video-codec-options=color-range=1,color-standard=1,color-transfer=3\" --shortcut-mod=rctrl --stay-awake --no-audio",
                "Windows VIRTUAL_UHID no-audio");

        cfg.hostOs = MacDesktop.HostOs.LINUX;
        cfg.mode = MacDesktop.Mode.MIRROR_UHID;
        cfg.turnScreenOff = true;
        cfg.forwardAudio = true;
        checkEq(MacDesktop.buildCommand(cfg, 1080, 2400, 420, 30, hevcCapable),
                "scrcpy --fullscreen --keyboard=uhid --mouse=uhid --turn-screen-off --video-codec=h265 --video-bit-rate=40M --video-codec-options=color-range=1,color-standard=1,color-transfer=3 --shortcut-mod=rctrl --stay-awake",
                "Linux MIRROR_UHID");

        cfg.turnScreenOff = false;
        checkEq(MacDesktop.buildCommand(cfg, 1080, 2400, 420, 30, hevcCapable),
                "scrcpy --fullscreen --keyboard=uhid --mouse=uhid --video-codec=h265 --video-bit-rate=40M --video-codec-options=color-range=1,color-standard=1,color-transfer=3 --shortcut-mod=rctrl --stay-awake",
                "Linux MIRROR_UHID screen-on");

        cfg.mode = MacDesktop.Mode.VIRTUAL_SDK;
        cfg.forwardAudio = false;
        checkEq(MacDesktop.buildCommand(cfg, 1080, 2400, 420, 29, hevcCapable),
                "scrcpy --new-display=1920x1080/160 --start-app=dev.idroid.panel --no-vd-system-decorations --fullscreen --video-codec=h265 --video-bit-rate=40M --video-codec-options=color-range=1,color-standard=1,color-transfer=3 --shortcut-mod=rctrl --stay-awake",
                "Linux VIRTUAL_SDK API 29 omits --no-audio");

        cfg.mode = MacDesktop.Mode.MIRROR_SDK;
        cfg.turnScreenOff = true;
        cfg.forwardAudio = false;
        checkEq(MacDesktop.buildCommand(cfg, 1080, 2400, 420, 28, hevcCapable),
                "scrcpy --fullscreen --turn-screen-off --video-codec=h265 --video-bit-rate=40M --video-codec-options=color-range=1,color-standard=1,color-transfer=3 --shortcut-mod=rctrl --stay-awake",
                "Linux MIRROR_SDK API 28 omits --no-audio");

        // H.264 compatibility, 24M bitrate, and default encoder color behavior
        cfg.mode = MacDesktop.Mode.VIRTUAL_UHID;
        cfg.hostOs = MacDesktop.HostOs.MACOS;
        cfg.forwardAudio = true;
        cfg.videoCodec = MacDesktop.VideoCodec.H264;
        cfg.videoBitRate = MacDesktop.VideoBitRate.M24;
        cfg.fullRangeColor = false;
        checkEq(MacDesktop.buildCommand(cfg, 1080, 2400, 420, 35, hevcCapable),
                "scrcpy --new-display=1920x1080/160 --start-app=dev.idroid.panel --no-vd-system-decorations --fullscreen --keyboard=uhid --mouse=uhid --video-bit-rate=24M --shortcut-mod=ralt --stay-awake",
                "H264 24M without color options");

        // AV1 when hardware encoder available vs fallback to H264 when unavailable
        cfg.videoCodec = MacDesktop.VideoCodec.AV1;
        cfg.videoBitRate = MacDesktop.VideoBitRate.M60;
        cfg.fullRangeColor = true;
        checkEq(MacDesktop.buildCommand(cfg, 1080, 2400, 420, 34, allCodecs),
                "scrcpy --new-display=1920x1080/160 --start-app=dev.idroid.panel --no-vd-system-decorations --fullscreen --keyboard=uhid --mouse=uhid --video-codec=av1 --video-bit-rate=60M --video-codec-options=color-range=1,color-standard=1,color-transfer=3 --shortcut-mod=ralt --stay-awake",
                "AV1 60M when AV1 available");
        checkEq(MacDesktop.buildCommand(cfg, 1080, 2400, 420, 34, hevcCapable),
                "scrcpy --new-display=1920x1080/160 --start-app=dev.idroid.panel --no-vd-system-decorations --fullscreen --keyboard=uhid --mouse=uhid --video-bit-rate=60M --video-codec-options=color-range=1,color-standard=1,color-transfer=3 --shortcut-mod=ralt --stay-awake",
                "saved AV1 falls back to H264 when AV1 unavailable");

        cfg.videoCodec = MacDesktop.VideoCodec.H265;
        cfg.videoBitRate = MacDesktop.VideoBitRate.M80;
        checkEq(MacDesktop.buildCommand(cfg, 1080, 2400, 420, 35, hevcCapable),
                "scrcpy --new-display=1920x1080/160 --start-app=dev.idroid.panel --no-vd-system-decorations --fullscreen --keyboard=uhid --mouse=uhid --video-codec=h265 --video-bit-rate=80M --video-codec-options=color-range=1,color-standard=1,color-transfer=3 --shortcut-mod=ralt --stay-awake",
                "H265 80M");

        cfg.mode = MacDesktop.Mode.EXTERNAL_DISPLAY;
        checkEq(MacDesktop.buildCommand(cfg, 1080, 2400, 420, 35, allCodecs), "", "EXTERNAL_DISPLAY empty command");
    }
}
