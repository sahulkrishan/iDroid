// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

/** One local boot. All timestamps are elapsedRealtime milliseconds. */
final class BootStats {
    final long start;
    long launched = -1, connected = -1, ready = -1, first = -1, last = -1;
    long sampled = -1, fps = -1;
    int displayHz;
    boolean failed, gpu, serviceGpu;
    Process child;

    // A long boot is a reason to offer help, never to decide the guest has hung.
    // First boot builds the LaunchServices database and Home Screen layout.
    enum Waiting { PREPARATION, PANEL, FRAME, HOME }
    private long offerAt = -1;
    private boolean restarting;

    synchronized void watchPhone(boolean firstBoot) {
        offerAt = start + (firstBoot ? 180_000 : 60_000);
    }

    synchronized void dismissHelp() {
        offerAt = -1;
    }

    synchronized Waiting waiting(long now) {
        if (offerAt < 0 || now < offerAt || ready >= 0 || ended()) return null;
        if (launched < 0) return Waiting.PREPARATION;
        if (connected < 0) return Waiting.PANEL;
        return first < 0 ? Waiting.FRAME : Waiting.HOME;
    }

    // A restart may still be in the worker while its replacement is preparing the next boot.
    synchronized Waiting help(long now) {
        return restarting ? null : waiting(now);
    }

    synchronized boolean beginRestart(long now) {
        Waiting stage = help(now);
        if (stage == null || stage == Waiting.PREPARATION) return false;
        restarting = true;
        return true;
    }

    synchronized void endRestart() { restarting = false; }

    static boolean decoderFlag(String option) {
        return "--avc-decoder".equals(option) || "--hevc-decoder".equals(option)
                || "--vp9-decoder".equals(option) || "--av1-decoder".equals(option);
    }

    // Value-less ikernel flags from kernel/main.cpp; every other option takes one value.
    static int optionWidth(String arg) {
        return "--no-qos-nice".equals(arg) || "--sileo".equals(arg)
                || "--tweaks".equals(arg) || decoderFlag(arg) || "--pacga-trap".equals(arg) ? 1 : 2;
    }

    /** Keep developer arguments intact while excluding iPhone-only flags on other guests. */
    static java.util.List<String> withoutPhonePackageFlags(java.util.List<String> args) {
        java.util.List<String> result = new java.util.ArrayList<>();
        for (int i = 0; i < args.size(); ) {
            String option = args.get(i++);
            if (!option.startsWith("-")) {
                result.add(option);
                result.addAll(args.subList(i, args.size()));
                break;
            }
            if ("--sileo".equals(option) || "--tweaks".equals(option)) continue;
            result.add(option);
            if (optionWidth(option) == 2 && i < args.size()) result.add(args.get(i++));
        }
        return result;
    }

    private static int[] parsePanelSpec(String spec) {
        if (spec == null) return null;
        int n = spec.length();
        int i = 0;
        while (i < n && Character.isWhitespace(spec.charAt(i))) i++;
        long w = 0;
        int start = i;
        while (i < n && spec.charAt(i) >= '0' && spec.charAt(i) <= '9') {
            w = Math.min(1_000_001, w * 10 + (spec.charAt(i++) - '0'));
        }
        if (i == start || i >= n || spec.charAt(i) != 'x') return null;
        i++;
        long h = 0;
        start = i;
        while (i < n && spec.charAt(i) >= '0' && spec.charAt(i) <= '9') {
            h = Math.min(1_000_001, h * 10 + (spec.charAt(i++) - '0'));
        }
        if (i == start || w < 320 || w > 4096 || h < 320 || h > 4096) return null;
        long ppi = 0;
        if (i < n && spec.charAt(i) == '@') {
            i++;
            start = i;
            while (i < n && spec.charAt(i) >= '0' && spec.charAt(i) <= '9') {
                ppi = Math.min(1_000_001, ppi * 10 + (spec.charAt(i++) - '0'));
            }
            if (i == start) ppi = 0;
        }
        return new int[] {(int) w, (int) h, (int) ppi};
    }

    /**
     * Resolves the macOS panel spec ikernel actually boots with: the app's default
     * "WxH@PPI" followed by the last valid --panel in ikernel.args, matching
     * kernel/main.cpp (options stop at the guest executable; a valid width/height
     * overrides the dimensions, a valid PPI in 120..1000 overrides the PPI, and an
     * omitted or invalid PPI keeps the previous one). fwprep generates the macOS display
     * override from this spec before GuestFiles.install, so a developer --panel whose
     * aspect differs from the Android display gets the matching override.
     */
    static String resolvePanelSpec(String defaultSpec, java.util.List<String> extra) {
        int[] spec = parsePanelSpec(defaultSpec);
        if (spec == null) return defaultSpec;
        if (extra != null) {
            for (int i = 0; i < extra.size(); ) {
                String option = extra.get(i++);
                if (option == null || !option.startsWith("-")) break;
                if (optionWidth(option) == 1) continue;
                if (i >= extra.size()) break;
                String value = extra.get(i++);
                if (!"--panel".equals(option)) continue;
                int[] next = parsePanelSpec(value);
                if (next == null) continue;
                spec[0] = next[0];
                spec[1] = next[1];
                if (next[2] >= 120 && next[2] <= 1000) spec[2] = next[2];
            }
        }
        return spec[0] + "x" + spec[1] + "@" + spec[2];
    }

    /** Whether macOS is running with a known panel spec different from the next boot's. */
    static boolean macDesktopRestartNeeded(String runningSpec, String effectiveSpec) {
        return runningSpec != null && !runningSpec.equals(effectiveSpec);
    }

    // ikernel takes option/value pairs up to the guest executable (kernel/main.cpp),
    // except the value-less flags listed in optionWidth.
    static boolean requestsGpu(java.util.List<String> command) {
        boolean gpu = false;
        for (int i = 1; i + 1 < command.size(); ) {
            String option = command.get(i++);
            if (!option.startsWith("-")) break;
            if (optionWidth(option) == 1) continue;
            String value = command.get(i++);
            if ("--gpu".equals(option)) gpu = !value.isEmpty();
        }
        return gpu;
    }

    synchronized boolean ended() {
        return failed || (child != null && !child.isAlive());
    }
    private long frames, since;

    BootStats(long now, long baseline) {
        start = since = now;
        frames = baseline;
    }

    synchronized void sample(long now, long count, int hz) {
        if (now <= since) return;
        if (count > frames) {
            if (first < 0) first = now;
            last = now;
        }
        if (now - since >= 500 && count >= frames) {
            fps = Math.round((count - frames) * 1000.0 / (now - since));
            sampled = now;
            displayHz = hz;
        }
        frames = count;
        since = now;
    }

    synchronized void resume(long now, long count) {
        // Never pair frames from before a background interval with a new display.
        sampled = fps = -1;
        displayHz = 0;
        since = now;
        frames = count;
    }

    synchronized void connection(long now) {
        if (connected < 0) connected = now;
    }

    synchronized void home(long now) {
        if (ready < 0) ready = now;
    }
}
