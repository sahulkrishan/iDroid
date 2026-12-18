// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

public class BootStatsTest {
    private static void expect(BootStats b, long at, BootStats.Waiting expected) {
        if (b.help(at) != expected)
            throw new AssertionError("at " + at + " expected " + expected + " got " + b.help(at));
    }

    private static void slowBoot() {
        BootStats phone = new BootStats(100, 70);
        expect(phone, 999999, null);  // other devices and custom programs never opt in
        phone.watchPhone(false);
        expect(phone, 60099, null);
        expect(phone, 60100, BootStats.Waiting.PREPARATION);
        phone.launched = 61000;
        expect(phone, 62000, BootStats.Waiting.PANEL);
        phone.connection(63000);
        phone.sample(64000, 70, 60);  // frames of an earlier guest do not count
        expect(phone, 64000, BootStats.Waiting.FRAME);
        phone.sample(65000, 71, 60);
        expect(phone, 65000, BootStats.Waiting.HOME);
        phone.home(66000);
        phone.sample(300000, 71, 60);  // a static Home Screen
        expect(phone, 300000, null);

        BootStats first = new BootStats(100, 0);
        first.watchPhone(true);
        first.launched = 1000;
        first.resume(179000, 99);
        expect(first, 180099, null);
        expect(first, 180100, BootStats.Waiting.PANEL);
        if (!first.beginRestart(180100) || first.beginRestart(180100)) throw new AssertionError();
        expect(first, 180101, null);
        BootStats replacement = new BootStats(181000, 0);
        replacement.watchPhone(false);
        expect(replacement, 241000, BootStats.Waiting.PREPARATION);
        if (replacement.beginRestart(241000)) throw new AssertionError("cannot stop preparation");
        expect(first, 241000, null);
        first.endRestart();
        expect(first, 241001, BootStats.Waiting.PANEL);
        first.dismissHelp();
        expect(first, 500000, null);

        BootStats next = new BootStats(500000, 0);
        next.watchPhone(false);
        expect(next, 560000, BootStats.Waiting.PREPARATION);
        next.failed = true;
        expect(next, 560001, null);
    }

    private static void checkPanelSpec(String base, java.util.List<String> extra, String expected) {
        String got = BootStats.resolvePanelSpec(base, extra);
        if (!expected.equals(got))
            throw new AssertionError("panel spec for " + extra + ": expected " + expected + " got " + got);
    }

    public static void main(String[] args) {
        slowBoot();
        java.util.List<String> filtered = BootStats.withoutPhonePackageFlags(java.util.Arrays.asList(
                "--sileo", "--guest-env", "VALUE=--tweaks", "--tweaks", "--gpu", "@host",
                "/bin/example", "--sileo"));
        if (!filtered.equals(java.util.Arrays.asList("--guest-env", "VALUE=--tweaks",
                "--gpu", "@host", "/bin/example", "--sileo")))
            throw new AssertionError("phone-only flags must not leak to iPad or consume option values");
        for (String flag : new String[]{"--avc-decoder", "--hevc-decoder", "--vp9-decoder", "--av1-decoder", "--pacga-trap"}) {
            filtered = BootStats.withoutPhonePackageFlags(java.util.Arrays.asList(
                    flag, "--sileo", "--tweaks", "--gpu", "@host"));
            if (!filtered.equals(java.util.Arrays.asList(flag, "--gpu", "@host")))
                throw new AssertionError("package flags after " + flag + " must be removed");
        }
        if (!BootStats.requestsGpu(java.util.Arrays.asList("ikernel", "--root", "dir", "--gpu", "@host")))
            throw new AssertionError("GPU host");
        if (!BootStats.requestsGpu(java.util.Arrays.asList("ikernel", "--sileo", "--gpu", "@host")))
            throw new AssertionError("GPU after package flag");
        if (!BootStats.requestsGpu(java.util.Arrays.asList("ikernel", "--sileo", "--tweaks", "--gpu", "@host")))
            throw new AssertionError("GPU after tweak flag");
        for (String flag : new String[]{"--no-qos-nice", "--pacga-trap", "--avc-decoder", "--hevc-decoder",
                "--vp9-decoder", "--av1-decoder"}) {
            if (BootStats.optionWidth(flag) != 1) throw new AssertionError("expected width 1 for " + flag);
            if (!BootStats.requestsGpu(java.util.Arrays.asList("ikernel", flag, "--gpu", "@host")))
                throw new AssertionError("GPU host after " + flag);
            if (!BootStats.requestsGpu(java.util.Arrays.asList("ikernel", "--only", flag, "--gpu", "@host")))
                throw new AssertionError("GPU host after value " + flag);
            for (String[] command : new String[][]{
                    {"ikernel", flag, "--only", "--gpu", "--refresh", "60"},
                    {"ikernel", "--only", flag, "/bin/example", "--gpu", "socket"},
                    {"ikernel", flag, "/bin/example", "--gpu", "socket"},
                    {"ikernel", "--gpu", "@host", flag, "--gpu", ""}
            }) {
                if (BootStats.requestsGpu(java.util.Arrays.asList(command)))
                    throw new AssertionError("CPU mode with " + flag);
            }
        }
        for (String opt : new String[]{"--gpu", "--serial", "--only", null}) {
            if (BootStats.optionWidth(opt) != 2) throw new AssertionError("expected width 2 for " + opt);
        }
        for (String[] command : new String[][]{
                {"ikernel", "--root", "dir", "/bin/example", "--gpu", "socket"},
                {"ikernel", "--only", "--gpu", "--refresh", "60"},
                {"ikernel", "--gpu-not", "camera", "--gpu-record", "file"},
                {"ikernel", "--gpu"},
                {"ikernel", "--gpu", ""}
        }) {
            if (BootStats.requestsGpu(java.util.Arrays.asList(command))) throw new AssertionError("CPU mode");
        }
        BootStats b = new BootStats(100, 500);
        if (b.ended()) throw new AssertionError();
        BootStats failure = new BootStats(100, 0);
        failure.failed = true;
        if (!failure.ended() || b.ended()) throw new AssertionError();
        b.sample(1100, 500, 60);
        if (b.first != -1 || b.fps != 0) throw new AssertionError();
        b.connection(1200);
        b.home(1400);
        b.sample(2100, 560, 120);
        if (b.first != 2100 || b.fps != 60 || b.displayHz != 120) throw new AssertionError();
        b.sample(3100, 560, 120);
        b.home(3200);
        b.connection(3300);
        if (b.last != 2100 || b.fps != 0 || b.ready != 1400 || b.connected != 1200)
            throw new AssertionError();
        b.resume(9000, 20);
        b.sample(9100, 20, 60);
        if (b.sampled != -1 || b.fps != -1 || b.displayHz != 0 || b.last != 2100)
            throw new AssertionError("stale sample after resume");
        b.sample(11100, 60, 60);
        if (b.fps != 20 || b.displayHz != 60 || b.first != 2100) throw new AssertionError();

        // Effective macOS panel spec: last valid --panel before the program wins, like kernel/main.cpp.
        String base = "2560x1920@440";
        checkPanelSpec(base, java.util.Collections.<String>emptyList(), base);
        checkPanelSpec(base, java.util.Arrays.asList("--panel", "1920x1080@160"), "1920x1080@160");
        checkPanelSpec(base, java.util.Arrays.asList(
                "--panel", "1920x1080@160", "--panel", "2560x1600@227"), "2560x1600@227");
        checkPanelSpec(base, java.util.Arrays.asList(
                "--panel", "1920x1080@160", "--panel", "10x10@160"), "1920x1080@160");
        checkPanelSpec(base, java.util.Arrays.asList("--panel", "1920x1080"), "1920x1080@440");
        checkPanelSpec(base, java.util.Arrays.asList("--panel", "1920x1080@50"), "1920x1080@440");
        checkPanelSpec(base, java.util.Arrays.asList("--panel", "1920x1080@abc"), "1920x1080@440");
        checkPanelSpec(base, java.util.Arrays.asList("--panel", "5000x1080@160"), base);
        checkPanelSpec(base, java.util.Arrays.asList("--panel"), base);
        checkPanelSpec(base, java.util.Arrays.asList(
                "--sileo", "--panel", "1920x1080@160"), "1920x1080@160");
        checkPanelSpec(base, java.util.Arrays.asList(
                "--only", "--panel", "1920x1080@160"), base);
        checkPanelSpec(base, java.util.Arrays.asList(
                "/bin/example", "--panel", "1920x1080@160"), base);

        // Restart comparison: an unchanged persistent override must not prompt a restart.
        java.util.List<String> persistentOverride =
                java.util.Arrays.asList("--panel", "1920x1080@160");
        String runningOverride = BootStats.resolvePanelSpec(base, persistentOverride);
        String nextOverride = BootStats.resolvePanelSpec(base, persistentOverride);
        if (BootStats.macDesktopRestartNeeded(runningOverride, nextOverride))
            throw new AssertionError("unchanged persistent --panel override prompted a restart");
        if (!BootStats.macDesktopRestartNeeded(runningOverride, base))
            throw new AssertionError("changing the desktop preset must prompt a restart");
        if (BootStats.macDesktopRestartNeeded(null, base))
            throw new AssertionError("not running: open without a restart prompt");
        if (!BootStats.macDesktopRestartNeeded("", base))
            throw new AssertionError("unknown running spec: offer the restart prompt");
        System.out.println("BootStats OK");
    }
}
