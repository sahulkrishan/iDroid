// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;

/**
 * Each device has its own firmware (tools/fwprep/install.go lists the same members).
 * The iPhone uses files/ itself. Apple Watch, iPad and Mac use files/watch/, files/pad/
 * and files/mac/ respectively. The guide's welcome step or Settings selects one device at
 * a time and records its model in files/device, absent for the phone.
 */
enum Device {
    PHONE("iPhone14,7", "iPhone 14", "iPhone", "iOS", "27.2.1", "24B156", null,
            "https://updates.cdn-apple.com/2026FallFCS/c88fcdd7-5c0b-4f57-81f3-42fc081327fc/"
                    + "iPhone14,7_27.2.1_24B156_Restore.ipsw",
            11435790353L,
            new String[] {"Firmware/all_flash/DeviceTree.d27ap.im4p", "141-09773-235.dmg.aea", "141-10327-223.dmg.aea"},
            new long[] {51588L, 2415919104L, 8388608000L},
            new long[] {14_487_942_246L, 6_388_701_698L, 10_000_000L, 10_000_000L, 300_000_000L},
            50_000_000_000L, 1170f / 2532f, 1170),
    /** Apple Watch Series 9, 41 mm. Its firmware has no OS cryptex: the shared cache is on the System volume. */
    WATCH("Watch7,1", "Apple Watch Series 9", "Apple Watch", "watchOS", "27.2", "24S118", "watch",
            "https://updates.cdn-apple.com/2026FallFCS/fullrestores/142-48899/8300757E-0764-4393-ACB8-F3B486BF7D19/"
                    + "Watch7,1_27.2_24S118_Restore.ipsw",
            5578255034L,
            new String[] {"Firmware/all_flash/DeviceTree.n207sap.im4p", "141-08453-168.dmg.aea"},
            new long[] {39628L, 5033164800L},
            new long[] {11_201_016_522L, 0L, 10_000_000L, 10_000_000L, 300_000_000L},
            24_000_000_000L, 352f / 430f, 352),
    /**
     * iPad mini (6th generation), Wi-Fi: the phone's chip (A15) and the phone's build of the
     * system, as iPadOS. Its firmware is laid out as the phone's is, OS cryptex and all.
     */
    PAD("iPad14,1", "iPad mini (6th generation)", "iPad", "iPadOS", "27.2.1", "24B156", "pad",
            "https://updates.cdn-apple.com/2026FallFCS/3817acb0-03ca-45b0-9e74-e37622c5d7a6/"
                    + "iPad_Fall_2021_27.2.1_24B156_Restore.ipsw",
            11076975641L,
            new String[] {"Firmware/all_flash/DeviceTree.j310ap.im4p", "141-09336-234.dmg.aea", "141-10472-224.dmg.aea"},
            // The ZIP stores 40094 bytes for the tree. fwprep checks its 40079 bytes after inflation.
            new long[] {40094L, 2415919104L, 8053063680L},
            new long[] {14_487_942_246L, 6_388_701_698L, 10_000_000L, 10_000_000L, 300_000_000L},
            50_000_000_000L, 1488f / 2266f, 1488),
    /** MacBook Air (M1, J313AP). Universal macOS 27.2.1 (26B131) IPSW with OS and App cryptexes. */
    MAC("MacBookAir10,1", "MacBook Air", "Mac", "macOS", "27.2.1", "26B131", "mac",
            "https://updates.cdn-apple.com/2026FallFCS/c202a724-db7e-4d56-917b-110aa0226507/"
                    + "UniversalMac_27.2.1_26B131_Restore.ipsw",
            25595954706L,
            new String[] {
                    "Firmware/all_flash/DeviceTree.j313ap.im4p",
                    "141-12233-179.dmg",
                    "141-12293-176.dmg.aea",
                    "141-12228-174.dmg.aea"
            },
            // The tree inflates to 43208 bytes and the App cryptex (141-12233-179.dmg) to 54525952 bytes.
            new long[] {43125L, 32865328L, 2415919104L, 11274289152L},
            new long[] {18_000_000_000L, 6_440_000_000L, 10_000_000L, 10_000_000L, 300_000_000L},
            65_000_000_000L, 16f / 9f, 1920);

    /** The model, as fwprep's `-device` takes it, and what the guide calls the device and its system. */
    final String model, name, kind, system, version, build;
    private final String subdirectory;  // of files/, or null for files/ itself
    final String ipswUrl;
    final long ipswSize;
    /** The IPSW's members the app downloads, the device tree first, with their sizes in the archive. */
    final String[] members;
    final long[] sizes;
    /**
     * FirmwareInstall's weights in step order (system, cryptex, cache, registry, data).
     * The cryptex estimate uses the phone's bytes written, excluding dyld symbols and atlas.
     * Unpacking now includes rebasing. Only the final patches remain in the cache step.
     */
    final long[] installWeights;
    /** Free storage the whole installation needs (Setup.storageNeededWhole). */
    final long storageNeeded;
    /** The panel's shape until the first frame says. */
    final float aspect;
    /** The panel's width in its own pixels, likewise. */
    final int panelWidth;

    Device(String model, String name, String kind, String system, String version, String build, String subdirectory, String ipswUrl,
           long ipswSize, String[] members, long[] sizes, long[] installWeights, long storageNeeded, float aspect, int panelWidth) {
        this.model = model;
        this.name = name;
        this.kind = kind;
        this.system = system;
        this.version = version;
        this.build = build;
        this.subdirectory = subdirectory;
        this.ipswUrl = ipswUrl;
        this.ipswSize = ipswSize;
        this.members = members;
        this.sizes = sizes;
        this.installWeights = installWeights;
        this.storageNeeded = storageNeeded;
        this.aspect = aspect;
        this.panelWidth = panelWidth;
    }

    /** What is downloaded, in all. */
    long downloadTotal() {
        long n = 0;
        for (long s : sizes) n += s;
        return n;
    }

    /**
     * Whether the device's system is iOS, a phone's or an iPad's: with SpringBoard, the apps
     * of the App Store's kind, and room for iDroid's own daemons, which are built for it.
     */
    boolean ios() {
        return this == PHONE || this == PAD;
    }

    /** Whether Android's Wi-Fi state feeds this guest's Wi-Fi UI (iOS wifid, macOS airportd). */
    boolean wifiBridge() {
        return ios() || this == MAC;
    }

    /** The device tree's file name (the download keeps the base name). */
    String deviceTree() {
        return members[0].substring(members[0].lastIndexOf('/') + 1);
    }

    /** Where this device's root, firmware and logs are. */
    File home(Context c) {
        if (subdirectory == null) return c.getFilesDir();
        File d = new File(c.getFilesDir(), subdirectory);
        d.mkdirs();
        return d;
    }

    /**
     * The devices in the order the guide and Settings list them: the phone, then the others
     * from the nearest to it to the furthest.
     */
    static Device[] listed() {
        return new Device[] {PHONE, PAD, MAC, WATCH};
    }

    /** Whether this device's firmware is installed (Kernel.hasFirmware, for any device; makes no directory). */
    boolean installed(Context c) {
        File home = subdirectory == null ? c.getFilesDir() : new File(c.getFilesDir(), subdirectory);
        return new File(home, "root/sbin/launchd").exists();
    }

    /** Resolve the same physical panel for the settings preview and both guest renderers. */
    static PhoneDisplay phoneDisplay(Context c, int points, int quality) {
        android.hardware.display.DisplayManager dm = c.getSystemService(android.hardware.display.DisplayManager.class);
        android.view.Display d = dm.getDisplay(android.view.Display.DEFAULT_DISPLAY);
        android.view.Display.Mode mode = d == null ? null : d.getMode();
        int w = mode == null ? 0 : mode.getPhysicalWidth();
        int h = mode == null ? 0 : mode.getPhysicalHeight();
        android.os.PowerManager power = c.getSystemService(android.os.PowerManager.class);
        return new PhoneDisplay(points, quality, power != null && power.isPowerSaveMode(),
                Math.min(w, h), Math.max(w, h));
    }

    /** Display metrics {widthPixels, heightPixels, densityDpi} for a specific display (or resources fallback). */
    @SuppressWarnings("deprecation")
    private static int[] displayMetrics(Context c, android.view.Display disp) {
        android.util.DisplayMetrics dm = new android.util.DisplayMetrics();
        int rawW, rawH;
        if (disp != null) {
            disp.getRealMetrics(dm);
            android.view.Display.Mode mode = disp.getMode();
            if (mode != null && mode.getPhysicalWidth() > 0 && mode.getPhysicalHeight() > 0) {
                rawW = mode.getPhysicalWidth();
                rawH = mode.getPhysicalHeight();
            } else {
                rawW = dm.widthPixels;
                rawH = dm.heightPixels;
            }
        } else {
            dm = c.getResources().getDisplayMetrics();
            rawW = dm.widthPixels;
            rawH = dm.heightPixels;
        }
        return new int[] {rawW, rawH, dm.densityDpi};
    }

    /** Target display metrics {widthPixels, heightPixels, densityDpi} for macOS. */
    static int[] macTargetDisplayMetrics(Context c) {
        android.hardware.display.DisplayManager dman = c.getSystemService(android.hardware.display.DisplayManager.class);
        android.view.Display disp = MacExternalDisplay.pickBootDisplay(c);
        if (disp == null && dman != null) disp = dman.getDisplay(android.view.Display.DEFAULT_DISPLAY);
        return displayMetrics(c, disp);
    }

    /** Built-in display metrics {widthPixels, heightPixels, densityDpi} for local macOS Settings. */
    static int[] macLocalDisplayMetrics(Context c) {
        android.hardware.display.DisplayManager dman = c.getSystemService(android.hardware.display.DisplayManager.class);
        android.view.Display disp = dman != null ? dman.getDisplay(android.view.Display.DEFAULT_DISPLAY) : null;
        return displayMetrics(c, disp);
    }

    /** Optional max width cap for the local macOS display (0 = Auto / up to 2560 px). */
    enum MacResolutionCap {
        AUTO(0),
        W1920(1920),
        W1600(1600),
        W1440(1440),
        W1280(1280);

        private static final String PREF = "mac_local_max_width";
        final int maxWidth;

        MacResolutionCap(int maxWidth) {
            this.maxWidth = maxWidth;
        }

        static MacResolutionCap fromMaxWidth(int maxWidth) {
            for (MacResolutionCap cap : values()) if (cap.maxWidth == maxWidth) return cap;
            return AUTO;
        }

        static MacResolutionCap current(Context c) {
            String saved = c.getSharedPreferences("panel", Context.MODE_PRIVATE).getString(PREF, AUTO.name());
            try { return valueOf(saved); }
            catch (IllegalArgumentException e) { return AUTO; }
        }

        void save(Context c) {
            c.getSharedPreferences("panel", Context.MODE_PRIVATE).edit().putString(PREF, name()).apply();
        }
    }

    /** Landscape display geometry (w, h, ppi) for macOS matching this Android screen's aspect ratio. */
    static int[] macPanelGeometry(Context c) {
        android.view.Display external = MacExternalDisplay.pickBootDisplay(c);
        int[] dm = external != null ? displayMetrics(c, external) : macLocalDisplayMetrics(c);
        return MacDesktop.resolvePanelGeometry(
                MacDesktopPrefs.load(c), external != null, MacResolutionCap.current(c).maxWidth,
                dm[0], dm[1], dm[2]);
    }

    /**
     * The guide's words are about iOS on an iPhone; for another device they name its system
     * and it instead (styles kept).
     */
    CharSequence words(CharSequence text) {
        if (this == PHONE || text == null) return text;
        android.text.SpannableStringBuilder b = new android.text.SpannableStringBuilder(text);
        String[][] swaps = {{PHONE.name, name}, {PHONE.kind, kind}, {PHONE.system, system}};
        for (String[] swap : swaps)
            for (int at = 0; (at = b.toString().indexOf(swap[0], at)) >= 0; at += swap[1].length())
                b.replace(at, at + swap[0].length(), swap[1]);
        return b;
    }

    private static volatile Device current;

    private static File choice(Context c) {
        return new File(c.getFilesDir(), "device");
    }

    /** The device the app is now. */
    static Device current(Context c) {
        Device d = current;
        if (d != null) return d;
        d = PHONE;
        try {
            String name = new String(Files.readAllBytes(choice(c).toPath()), StandardCharsets.UTF_8).trim();
            for (Device x : values()) if (x.model.equals(name)) d = x;
        } catch (IOException e) {
            // no choice made: the phone
        }
        current = d;
        return d;
    }

    /** Makes the app this device from now on; through Kernel.switchTo, which ends the one that runs. */
    static void select(Context c, Device d) {
        try {
            if (d == PHONE) Files.deleteIfExists(choice(c).toPath());
            else Files.write(choice(c).toPath(), d.model.getBytes(StandardCharsets.UTF_8));
        } catch (IOException e) {
            android.util.Log.w("iDroid", "cannot keep the choice of device", e);
            return;
        }
        current = d;
    }
}
