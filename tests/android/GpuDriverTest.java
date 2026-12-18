// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.File;
import java.nio.file.Files;
import java.util.Arrays;
import java.util.List;

public class GpuDriverTest {
    private static void checkAttempt(Gpu.Attempt a, Gpu.Driver driver, boolean small, boolean adapt, Gpu.Probe mode) {
        if (a.driver != driver || a.small != small || a.adapt != adapt || a.probe != mode)
            throw new AssertionError(a.name() + " / small=" + a.small + " / " + a.probe);
    }

    private static void checkAttempts() {
        List<Gpu.Driver> system = Arrays.asList(Gpu.Driver.SYSTEM);
        List<Gpu.Driver> bundled = Arrays.asList(Gpu.Driver.TURNIP, Gpu.Driver.SYSTEM, Gpu.Driver.PANVK);
        // All normal drivers, in the requested order, before any small-floor attempt.
        List<Gpu.Attempt> phone = Gpu.attempts(Device.PHONE, bundled, true, false);
        checkAttempt(phone.get(0), Gpu.Driver.TURNIP, false, false, Gpu.Probe.YES);
        checkAttempt(phone.get(1), Gpu.Driver.SYSTEM, false, false, Gpu.Probe.YES);
        checkAttempt(phone.get(2), Gpu.Driver.PANVK, false, false, Gpu.Probe.EXPERIMENTAL);
        // Native Vulkan 1.3+ small-floor system drivers get full GPU before the 1.1/1.2 adapter.
        checkAttempt(phone.get(3), Gpu.Driver.SYSTEM, true, false, Gpu.Probe.YES);
        checkAttempt(phone.get(4), Gpu.Driver.SYSTEM, true, true, Gpu.Probe.APPS);
        checkAttempt(phone.get(5), Gpu.Driver.TURNIP, true, false, Gpu.Probe.SERVICES);
        checkAttempt(phone.get(6), Gpu.Driver.PANVK, true, false, Gpu.Probe.EXPERIMENTAL);
        // A package without the shim still tries the native small floor on Vulkan 1.3+ drivers.
        List<Gpu.Attempt> bare = Gpu.attempts(Device.PHONE, system, false, false);
        if (bare.size() != 2) throw new AssertionError("unexpected attempt without shim");
        checkAttempt(bare.get(1), Gpu.Driver.SYSTEM, true, false, Gpu.Probe.YES);
        List<Gpu.Attempt> appsOnlyPhone = Gpu.attempts(Device.PHONE, system, true, true);
        checkAttempt(appsOnlyPhone.get(0), Gpu.Driver.SYSTEM, false, false, Gpu.Probe.APPS);
        checkAttempt(appsOnlyPhone.get(1), Gpu.Driver.SYSTEM, true, false, Gpu.Probe.APPS);
        // Drawing on the CPU is a developer's: no attempt that leaves iOS to it otherwise.
        List<Gpu.Attempt> gpuOnly = Gpu.attempts(Device.PHONE, bundled, true, false, false);
        if (gpuOnly.size() != 6) throw new AssertionError("attempts without CPU drawing");
        for (Gpu.Attempt a : gpuOnly)
            if (a.probe.cpuRendering()) throw new AssertionError(a.name() + " draws on the CPU");
        if (Gpu.attempts(Device.PHONE, bundled, true, false, true).size() != phone.size())
            throw new AssertionError("attempts with CPU drawing allowed");
        List<Gpu.Attempt> watch = Gpu.attempts(Device.WATCH, system, true, false);
        checkAttempt(watch.get(1), Gpu.Driver.SYSTEM, true, false, Gpu.Probe.APPS);
        checkAttempt(watch.get(2), Gpu.Driver.SYSTEM, true, true, Gpu.Probe.APPS);
        List<Gpu.Attempt> pad = Gpu.attempts(Device.PAD, system, false, false);
        if (pad.size() != 2) throw new AssertionError("iPad without adapter");
        checkAttempt(pad.get(0), Gpu.Driver.SYSTEM, false, false, Gpu.Probe.YES);
        checkAttempt(pad.get(1), Gpu.Driver.SYSTEM, true, false, Gpu.Probe.YES);
        // Native small-floor Vulkan 1.3+ runs full GPU before the Vulkan 1.1/1.2 adapter fallback.
        List<Gpu.Attempt> adapted = Gpu.attempts(Device.PAD, system, true, false);
        if (adapted.size() != 3) throw new AssertionError("iPad with adapter");
        checkAttempt(adapted.get(1), Gpu.Driver.SYSTEM, true, false, Gpu.Probe.YES);
        checkAttempt(adapted.get(2), Gpu.Driver.SYSTEM, true, true, Gpu.Probe.APPS);
        checkAttempt(Gpu.attempts(Device.MAC, system, true, false).get(1),
                Gpu.Driver.SYSTEM, true, true, Gpu.Probe.YES);

        // Remembered small/adapt attempts jump ahead of full-floor probes on the next boot.
        List<Gpu.Attempt> panvkSmall = Gpu.attempts(Device.PHONE,
                Arrays.asList(Gpu.Driver.PANVK, Gpu.Driver.SYSTEM, Gpu.Driver.TURNIP), true, false);
        Gpu.promoteRemembered(panvkSmall, Arrays.asList("panvk", "current", "small"), "current");
        checkAttempt(panvkSmall.get(0), Gpu.Driver.PANVK, true, false, Gpu.Probe.EXPERIMENTAL);
        checkAttempt(panvkSmall.get(1), Gpu.Driver.PANVK, false, false, Gpu.Probe.EXPERIMENTAL);

        List<Gpu.Attempt> systemSmall = Gpu.attempts(Device.PHONE, system, true, false);
        Gpu.promoteRemembered(systemSmall, Arrays.asList("system", "current", "small"), "current");
        checkAttempt(systemSmall.get(0), Gpu.Driver.SYSTEM, true, false, Gpu.Probe.YES);

        List<Gpu.Attempt> systemAdapt = Gpu.attempts(Device.PHONE, system, true, false);
        Gpu.promoteRemembered(systemAdapt, Arrays.asList("system", "current", "adapt"), "current");
        checkAttempt(systemAdapt.get(0), Gpu.Driver.SYSTEM, true, true, Gpu.Probe.APPS);

        // Stale stamps or an explicit/preferred driver ahead of the saved one are not overridden.
        List<Gpu.Attempt> stale = Gpu.attempts(Device.PHONE,
                Arrays.asList(Gpu.Driver.PANVK, Gpu.Driver.SYSTEM), true, false);
        Gpu.promoteRemembered(stale, Arrays.asList("panvk", "old", "small"), "current");
        checkAttempt(stale.get(0), Gpu.Driver.PANVK, false, false, Gpu.Probe.EXPERIMENTAL);

        List<Gpu.Attempt> overridden = Gpu.attempts(Device.PHONE,
                Arrays.asList(Gpu.Driver.SYSTEM, Gpu.Driver.PANVK), true, false);
        Gpu.promoteRemembered(overridden, Arrays.asList("panvk", "current", "small"), "current");
        checkAttempt(overridden.get(0), Gpu.Driver.SYSTEM, false, false, Gpu.Probe.YES);

        // A transient startup timeout does not persist a reduced mode, so the next boot
        // retries the full floor and recovers once the temporary failure clears.
        Gpu.Attempt adaptedAttempt = systemAdapt.get(0);
        if (!Gpu.formatRecord(adaptedAttempt, "current", true).equals("system\ncurrent\nadapt\n"))
            throw new AssertionError("expected persisted adapt mode");
        String afterTimeout = Gpu.formatRecord(adaptedAttempt, "current", false);
        if (!afterTimeout.equals("system\ncurrent\n"))
            throw new AssertionError("timeout must not persist reduced mode: " + afterTimeout);
        List<Gpu.Attempt> recovered = Gpu.attempts(Device.PHONE, system, true, false);
        Gpu.promoteRemembered(recovered, Arrays.asList(afterTimeout.trim().split("\n")), "current");
        checkAttempt(recovered.get(0), Gpu.Driver.SYSTEM, false, false, Gpu.Probe.YES);
    }

    private static void checkAdapterCompositor(File home, File log) throws Exception {
        Gpu.Attempt adapter = new Gpu.Attempt(Gpu.Driver.SYSTEM, true, true, Gpu.Probe.APPS);
        if (adapter.effectiveProbe(Device.PHONE, home, log, 0) != Gpu.Probe.APPS)
            throw new AssertionError("missing log must keep apps only");
        Files.write(log.toPath(), Arrays.asList("ordered attachment access bridged"));
        if (adapter.effectiveProbe(Device.PHONE, home, log, 0) != Gpu.Probe.YES)
            throw new AssertionError("bridged adapter must enable phone compositing");
        long from = log.length();
        Files.write(log.toPath(), Arrays.asList("other probe"), java.nio.file.StandardOpenOption.APPEND);
        if (adapter.effectiveProbe(Device.PHONE, home, log, from) != Gpu.Probe.APPS)
            throw new AssertionError("a previous attempt's capability must not promote the current one");
        if (adapter.effectiveProbe(Device.PAD, home, log, 0) != Gpu.Probe.APPS
                || adapter.effectiveProbe(Device.WATCH, home, log, 0) != Gpu.Probe.APPS)
            throw new AssertionError("adapter promotion is for phones");
        Gpu.Attempt unadapted = new Gpu.Attempt(Gpu.Driver.SYSTEM, true, false, Gpu.Probe.APPS);
        if (unadapted.effectiveProbe(Device.PHONE, home, log, 0) != Gpu.Probe.APPS)
            throw new AssertionError("unadapted attempt must keep apps only");
        File appsOnly = new File(home, "gpu-apps-only");
        Files.createFile(appsOnly.toPath());
        try {
            if (adapter.effectiveProbe(Device.PHONE, home, log, 0) != Gpu.Probe.APPS)
                throw new AssertionError("apps-only override must be respected");
        } finally {
            Files.delete(appsOnly.toPath());
            Files.delete(log.toPath());
        }
    }

    private static void checkDriverOrder() {
        List<Gpu.Driver> bundled = Arrays.asList(
                Gpu.Driver.SYSTEM, Gpu.Driver.TURNIP, Gpu.Driver.PANVK);
        // Auto tries the device's own driver first on a first boot or after a stale record.
        if (!Gpu.orderDrivers(bundled, Gpu.DriverMode.AUTO, false,
                java.util.Collections.emptyList(), "current")
                .equals(Arrays.asList(Gpu.Driver.SYSTEM, Gpu.Driver.TURNIP, Gpu.Driver.PANVK)))
            throw new AssertionError("auto system first");
        if (!Gpu.orderDrivers(bundled, Gpu.DriverMode.AUTO, false,
                Arrays.asList("panvk", "old"), "current")
                .equals(Arrays.asList(Gpu.Driver.SYSTEM, Gpu.Driver.TURNIP, Gpu.Driver.PANVK)))
            throw new AssertionError("stale PanVK record");
        // A driver that took the device with this package and system goes first, PanVK included.
        if (!Gpu.orderDrivers(bundled, Gpu.DriverMode.AUTO, false,
                Arrays.asList("panvk", "current"), "current")
                .equals(Arrays.asList(Gpu.Driver.PANVK, Gpu.Driver.SYSTEM, Gpu.Driver.TURNIP)))
            throw new AssertionError("remembered PanVK");
        if (!Gpu.orderDrivers(bundled, Gpu.DriverMode.AUTO, false,
                Arrays.asList("panvk", "current", "small"), "current")
                .equals(Arrays.asList(Gpu.Driver.PANVK, Gpu.Driver.SYSTEM, Gpu.Driver.TURNIP)))
            throw new AssertionError("remembered PanVK with a saved mode");
        // The remembered reduced mode still becomes the first attempt on the next boot.
        List<Gpu.Attempt> rememberedPanvk = Gpu.attempts(Device.PHONE,
                Gpu.orderDrivers(bundled, Gpu.DriverMode.AUTO, false,
                        Arrays.asList("panvk", "current", "small"), "current"),
                true, false);
        Gpu.promoteRemembered(rememberedPanvk, Arrays.asList("panvk", "current", "small"), "current");
        checkAttempt(rememberedPanvk.get(0), Gpu.Driver.PANVK, true, false, Gpu.Probe.EXPERIMENTAL);
        // A stale record does not promote a reduced mode over the device's own driver.
        List<Gpu.Attempt> stalePanvk = Gpu.attempts(Device.PHONE,
                Gpu.orderDrivers(bundled, Gpu.DriverMode.AUTO, false,
                        Arrays.asList("panvk", "old", "small"), "current"),
                true, false);
        Gpu.promoteRemembered(stalePanvk, Arrays.asList("panvk", "old", "small"), "current");
        checkAttempt(stalePanvk.get(0), Gpu.Driver.SYSTEM, false, false, Gpu.Probe.YES);
        if (!Gpu.orderDrivers(bundled, Gpu.DriverMode.PANVK, false,
                Arrays.asList("system", "current"), "current")
                .equals(Arrays.asList(Gpu.Driver.PANVK, Gpu.Driver.SYSTEM, Gpu.Driver.TURNIP)))
            throw new AssertionError("chosen PanVK");
        if (!Gpu.orderDrivers(bundled, Gpu.DriverMode.SYSTEM, true,
                Arrays.asList("panvk", "current"), "current")
                .equals(Arrays.asList(Gpu.Driver.SYSTEM, Gpu.Driver.TURNIP, Gpu.Driver.PANVK)))
            throw new AssertionError("chosen system");
        if (!Gpu.orderDrivers(bundled, Gpu.DriverMode.AUTO, true,
                java.util.Collections.emptyList(), "current")
                .equals(Arrays.asList(Gpu.Driver.TURNIP, Gpu.Driver.SYSTEM, Gpu.Driver.PANVK)))
            throw new AssertionError("Turnip SoC preference");
        if (!Gpu.orderDrivers(bundled, Gpu.DriverMode.AUTO, true,
                Arrays.asList("panvk", "current", "small"), "current")
                .equals(Arrays.asList(Gpu.Driver.TURNIP, Gpu.Driver.SYSTEM, Gpu.Driver.PANVK)))
            throw new AssertionError("Turnip SoC preference over remembered PanVK");

        // Auto offers PanVK only on a Mali kbase (or when the user chose it), and never
        // without a packaged driver.
        if (!Gpu.includePanvk(true, true, Gpu.DriverMode.AUTO)) throw new AssertionError("Mali auto");
        if (Gpu.includePanvk(true, false, Gpu.DriverMode.AUTO)) throw new AssertionError("non-Mali auto");
        if (!Gpu.includePanvk(true, false, Gpu.DriverMode.PANVK)) throw new AssertionError("chosen PanVK");
        if (Gpu.includePanvk(false, true, Gpu.DriverMode.AUTO)) throw new AssertionError("unpackaged PanVK");
    }

    private static void checkCacheReset(File home) throws Exception {
        File cache = new File(home, ".cache"), marker = new File(home, ".cache-version");
        File records = ShaderPrecompile.dir(home), force = new File(records, "force");
        File kept = new File(records, "record");
        Files.createDirectories(records.toPath());
        Files.createFile(kept.toPath());
        Files.write(marker.toPath(), Arrays.asList("old"));
        Files.createFile(cache.toPath());
        try {
            Gpu.updateCaches(home, marker, Files.readAllLines(marker.toPath()), "new", "key");
            throw new AssertionError("invalid cache root accepted");
        } catch (java.io.IOException expected) {
            if (marker.exists()) throw new AssertionError("failed cleanup left a reusable marker");
            if (force.exists()) throw new AssertionError("failed cleanup requested replay");
        }
        Files.delete(cache.toPath());
        File rt = new File(cache, "reims-vgpu-rt"), mesa = new File(cache, "mesa");
        for (File f : Arrays.asList(rt, mesa)) {
            Files.createDirectories(f.toPath());
            Files.createFile(new File(f, "stale").toPath());
        }
        Gpu.updateCaches(home, marker, java.util.Collections.emptyList(), "new", "key");
        if (rt.exists() || mesa.exists() || !Files.readAllLines(marker.toPath()).equals(Arrays.asList("new", "key")))
            throw new AssertionError("cache retry");
        if (!force.isFile() || !kept.isFile()) throw new AssertionError("retry lost shader replay");
        Files.delete(force.toPath());
        Files.createDirectory(rt.toPath());
        Files.createDirectory(mesa.toPath());
        Gpu.updateCaches(home, marker, Files.readAllLines(marker.toPath()), "again", "key");
        if (!rt.exists() || !mesa.exists() || !Files.readAllLines(marker.toPath()).equals(Arrays.asList("again", "key")))
            throw new AssertionError("same GPU inputs lost the cache on reinstall");
        if (force.exists()) throw new AssertionError("unchanged GPU inputs requested replay");
        Gpu.updateCaches(home, marker, Files.readAllLines(marker.toPath()), "changed", "other");
        if (rt.exists() || mesa.exists()) throw new AssertionError("different GPU inputs kept stale cache");
        if (!force.isFile() || !kept.isFile()) throw new AssertionError("GPU change lost shader replay");
        Files.delete(force.toPath());
        Files.createDirectory(rt.toPath());
        Gpu.updateCaches(home, marker, Files.readAllLines(marker.toPath()), "unknown", null);
        if (marker.exists() || rt.exists()) throw new AssertionError("unknown GPU inputs accepted");
        if (!force.isFile()) throw new AssertionError("cache wipe without a key missed replay");
        Files.delete(force.toPath());
        Files.delete(kept.toPath());
        Files.delete(records.toPath());
        Files.delete(cache.toPath());
    }

    private static void checkRenderBoxGpu() {
        if (!Gpu.supportsRenderBoxGpu(new Gpu.Attempt(Gpu.Driver.SYSTEM, false, false, Gpu.Probe.YES)))
            throw new AssertionError("expected RenderBox GPU enabled on full-floor system driver");
        Gpu.Attempt[] disabled = {
            null,
            new Gpu.Attempt(Gpu.Driver.SYSTEM, true, false, Gpu.Probe.YES),
            new Gpu.Attempt(Gpu.Driver.SYSTEM, true, true, Gpu.Probe.APPS),
            new Gpu.Attempt(Gpu.Driver.SYSTEM, false, false, Gpu.Probe.APPS),
            new Gpu.Attempt(Gpu.Driver.SYSTEM, true, false, Gpu.Probe.SERVICES),
            new Gpu.Attempt(Gpu.Driver.TURNIP, false, false, Gpu.Probe.YES),
            new Gpu.Attempt(Gpu.Driver.PANVK, false, false, Gpu.Probe.EXPERIMENTAL),
            new Gpu.Attempt(Gpu.Driver.PANVK, true, false, Gpu.Probe.EXPERIMENTAL),
        };
        for (Gpu.Attempt a : disabled) {
            if (Gpu.supportsRenderBoxGpu(a))
                throw new AssertionError("expected RenderBox GPU disabled for " + (a == null ? "null" : a.name() + "/" + a.probe));
        }
    }

    private static void checkVibrancy(Device device, Gpu.Attempt attempt, boolean expected) {
        List<String> options = new java.util.ArrayList<>();
        Gpu.addRenderingEnvironment(options, device, attempt);
        boolean clamped = java.util.Collections.indexOfSubList(options,
                Arrays.asList("--system-env", "CA_VIBRANT_CLAMP_LIMIT=1")) >= 0;
        if (clamped != expected)
            throw new AssertionError("vibrancy clamp for " + device + "/" + attempt.probe);
    }

    public static void main(String[] args) throws Exception {
        checkAttempts();
        checkDriverOrder();
        checkRenderBoxGpu();
        Gpu.Attempt system = new Gpu.Attempt(Gpu.Driver.SYSTEM, false, false, Gpu.Probe.YES);
        checkVibrancy(Device.PHONE, system, true);
        checkVibrancy(Device.PAD, new Gpu.Attempt(Gpu.Driver.PANVK, true, false, Gpu.Probe.EXPERIMENTAL), true);
        checkVibrancy(Device.PHONE, new Gpu.Attempt(Gpu.Driver.SYSTEM, true, true, Gpu.Probe.APPS), false);
        checkVibrancy(Device.MAC, system, false);
        checkVibrancy(Device.WATCH, system, false);
        // At 8 GB there is no memory warning. The CPU result alone keeps the notice.
        if (!Gpu.Probe.SERVICES.cpuRendering() || !Gpu.Probe.NO_HOST.cpuRendering()
                || !Gpu.Probe.REFUSED.cpuRendering() || Gpu.Probe.YES.cpuRendering()
                || Gpu.Probe.EXPERIMENTAL.cpuRendering()
                || Gpu.Probe.APPS.cpuRendering()) throw new AssertionError("CPU performance notice");
        File home = Files.createTempDirectory("gpu-driver").toFile();
        File driver = new File(home, "gpu-driver"), log = new File(home, "gpu-host.log");
        File isp = new File(home, "root/System/Library/MediaCapture/ISP.mediacapture");
        try {
            checkCacheReset(home);
            checkAdapterCompositor(home, log);
            List<String> expected = new java.util.ArrayList<>(Arrays.asList(
                    "--gpu", "@dev.idroid.panel.gpu", "--gpu-only", "MercuryPosterExtension",
                    "--gpu-only", "CollectionsPoster"));
            if (!Gpu.serviceOptions(home, true, true).equals(expected)) throw new AssertionError("no ISP");
            List<String> noCapture = Arrays.asList("--gpu", "@dev.idroid.panel.gpu",
                    "--gpu-not", "cameracaptured");
            if (!Gpu.serviceOptions(home, false, true).equals(noCapture)) throw new AssertionError("no ISP, full");
            Files.createDirectories(isp.getParentFile().toPath());
            Files.createFile(isp.toPath());
            if (!Gpu.serviceOptions(home, true, false).equals(expected)) throw new AssertionError("off, restricted");
            if (!Gpu.serviceOptions(home, false, false).equals(noCapture)) throw new AssertionError("off, full");
            if (!Gpu.serviceOptions(home, false, true).equals(Arrays.asList("--gpu", "@dev.idroid.panel.gpu")))
                throw new AssertionError("on again, full");
            expected.addAll(Arrays.asList("--gpu-only", "cameracaptured"));
            if (!Gpu.serviceOptions(home, true, true).equals(expected)) throw new AssertionError("ISP preview");
            if (!Gpu.preferTurnip(null, "current", Device.PHONE, true)) throw new AssertionError("unstamped null home");
            if (!Gpu.preferTurnip(home, "current", Device.PHONE, true)) throw new AssertionError("unstamped soc");
            Files.write(driver.toPath(), Arrays.asList("system", "old"));
            if (!Gpu.preferTurnip(home, "current", Device.PHONE, true)) throw new AssertionError("upgrade from old system stamp");
            Files.write(driver.toPath(), Arrays.asList("system", "current"));
            if (Gpu.preferTurnip(home, "current", Device.PHONE, true)) throw new AssertionError("explicit system overrides soc");
            if (Gpu.preferTurnip(home, "current", Device.MAC)) throw new AssertionError("no log");
            Files.write(log.toPath(), Arrays.asList("reims-vgpu: device lost (rt-device-lost)"));
            if (!Gpu.preferTurnip(home, "current", Device.MAC)) throw new AssertionError("lost GPU");
            if (Gpu.preferTurnip(home, "new", Device.MAC)) throw new AssertionError("update");
            if (Gpu.preferTurnip(home, "current", Device.PHONE)) throw new AssertionError("phone");
            Files.write(driver.toPath(), Arrays.asList("turnip", "current"));
            if (!Gpu.preferTurnip(home, "current", Device.PHONE)) throw new AssertionError("remembered");
            Files.write(driver.toPath(), Arrays.asList("turnip", "current", "small"));
            if (!Gpu.preferTurnip(home, "current", Device.PHONE)) throw new AssertionError("remembered small");
            Files.write(driver.toPath(), Arrays.asList("system", "current", "adapt"));
            if (!Gpu.preferTurnip(home, "current", Device.MAC)) throw new AssertionError("lost adapted GPU");
            Files.write(driver.toPath(), Arrays.asList("panvk", "current"));
            if (Gpu.preferTurnip(home, "current", Device.PHONE)) throw new AssertionError("panvk");
            if (!Gpu.hostFlags(home).isEmpty()) throw new AssertionError("missing gpu-host.args");
            if (!Gpu.needsIdentityPanel(Device.PAD, null))
                throw new AssertionError("iPad must wait for identity before GPU mode");
            if (!Gpu.needsIdentityPanel(Device.PHONE, null))
                throw new AssertionError("phone without display must wait for identity");
            if (Gpu.needsIdentityPanel(Device.PHONE, new PhoneDisplay(390, 3)))
                throw new AssertionError("phone with PhoneDisplay should overlap GPU startup");
            if (Gpu.needsIdentityPanel(Device.WATCH, null))
                throw new AssertionError("watch does not read identity panel");
            if (Gpu.needsIdentityPanel(Device.MAC, null))
                throw new AssertionError("mac does not read identity panel");
            File argsFile = new File(home, "gpu-host.args");
            try {
                Files.write(argsFile.toPath(), Arrays.asList(""));
                if (!Gpu.hostFlags(home).isEmpty()) throw new AssertionError("empty gpu-host.args");
                Files.write(argsFile.toPath(), Arrays.asList("-v", "--trace"));
                if (!Gpu.hostFlags(home).equals(Arrays.asList("-v", "--trace")))
                    throw new AssertionError("populated gpu-host.args");
            } finally {
                Files.deleteIfExists(argsFile.toPath());
            }
        } finally {
            for (File f = isp; !f.equals(home); f = f.getParentFile()) Files.deleteIfExists(f.toPath());
            Files.deleteIfExists(log.toPath());
            Files.deleteIfExists(driver.toPath());
            Files.delete(home.toPath());
        }
    }
}
