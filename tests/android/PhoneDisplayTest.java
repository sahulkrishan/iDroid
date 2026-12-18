// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

public final class PhoneDisplayTest {
    public static void main(String[] args) throws Exception {
        java.nio.file.Path root = java.nio.file.Files.createTempDirectory("phone-scale");
        java.nio.file.Path cache = root.resolve("private/var/containers/Shared/SystemGroup/"
                + "systemgroup.com.apple.mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.plist");
        try {
            java.nio.file.Files.createDirectories(cache.getParent());
            for (int from : new int[]{0, 2, 3}) for (int to : new int[]{2, 3}) {
                java.nio.file.Files.write(cache, new byte[]{1});
                if (!PhoneDisplay.refreshScale(root.toFile(), from, to)
                        || java.nio.file.Files.exists(cache) != (from == to))
                    throw new AssertionError(from + " -> " + to);
            }
        } finally {
            for (java.nio.file.Path p = cache; p.startsWith(root); p = p.getParent())
                java.nio.file.Files.deleteIfExists(p);
        }
        if (!new PhoneDisplay(-1, 0).standard()) throw new AssertionError();
        if (!new PhoneDisplay(390, 3).mode().equals("1170x2532")) throw new AssertionError();
        if (!new PhoneDisplay(390, 2).mode().equals("780x1688")) throw new AssertionError();
        PhoneDisplay tall = new PhoneDisplay(390, 3, false, 1200, 2670);
        if (!tall.spec().equals("1170x2604@3") || tall.standard()) throw new AssertionError(tall.spec());
        if (!new PhoneDisplay(390, 3, true, 1200, 2670).spec().equals(tall.spec()))
            throw new AssertionError("manual 3x in saver");
        if (!tall.effective(java.util.Arrays.asList("--phone-display", tall.spec())).spec().equals(tall.spec()))
            throw new AssertionError("tall override");
        if (!new PhoneDisplay(390, 3, false, 1600, 2400).standard()) throw new AssertionError("tablet fallback");
        if (!new PhoneDisplay(406, 3).spec().equals("1218x2634@3")) throw new AssertionError();
        if (!new PhoneDisplay(406, 2).spec().equals("812x1756@2")) throw new AssertionError();
        if (!new PhoneDisplay(406, 3, false, 1220, 2712).spec().equals("1218x2706@3"))
            throw new AssertionError("406 pt on a tall phone");
        // A 1080 x 2340 panel (Galaxy A56 / S25): 360 pt at 3x is its own pixels, 390 pt draws more.
        PhoneDisplay a56 = new PhoneDisplay(360, 3, false, 1080, 2340);
        if (!a56.spec().equals("1080x2340@3") || !a56.nativeFit()) throw new AssertionError(a56.spec());
        PhoneDisplay a56Auto = new PhoneDisplay(PhoneDisplay.AUTO, 3, false, 1080, 2340);
        if (a56Auto.requestedWidth != PhoneDisplay.AUTO || !a56Auto.spec().equals("1080x2340@3")
                || !a56Auto.nativeFit() || a56Auto.autoFit() != PhoneDisplay.AutoFit.NATIVE)
            throw new AssertionError(a56Auto.spec());
        PhoneDisplay fhd20x9Auto = new PhoneDisplay(PhoneDisplay.AUTO, 3, false, 1080, 2400);
        if (!fhd20x9Auto.spec().equals("1080x2400@3") || !fhd20x9Auto.nativeFit()
                || fhd20x9Auto.autoFit() != PhoneDisplay.AutoFit.NATIVE)
            throw new AssertionError(fhd20x9Auto.spec());
        PhoneDisplay qhdAuto = new PhoneDisplay(PhoneDisplay.AUTO, 3, false, 1440, 3120);
        if (!qhdAuto.spec().equals("1170x2538@3") || qhdAuto.autoFit() != PhoneDisplay.AutoFit.FITS)
            throw new AssertionError(qhdAuto.spec());
        PhoneDisplay hdAuto2x = new PhoneDisplay(PhoneDisplay.AUTO, 2, false, 720, 1600);
        if (!hdAuto2x.spec().equals("720x1600@2") || !hdAuto2x.nativeFit()
                || hdAuto2x.autoFit() != PhoneDisplay.AutoFit.NATIVE)
            throw new AssertionError(hdAuto2x.spec());
        // No supported width fits 720p at 3x: preserve 3x quality, fall back to 320 pt (MIN_WIDTH).
        PhoneDisplay hdAuto3x = new PhoneDisplay(PhoneDisplay.AUTO, 3, false, 720, 1600);
        if (hdAuto3x.points != 320 || hdAuto3x.scale != 3 || !hdAuto3x.spec().equals("960x2136@3")
                || hdAuto3x.nativeFit() || hdAuto3x.autoFit() != PhoneDisplay.AutoFit.MIN_WIDTH)
            throw new AssertionError(hdAuto3x.spec());
        // Auto width + Auto quality: 3x normally (360 pt on 1080p), 2x under Battery Saver (390 pt).
        PhoneDisplay autoBothNormal = new PhoneDisplay(PhoneDisplay.AUTO, PhoneDisplay.AUTO, false, 1080, 2340);
        if (autoBothNormal.quality != PhoneDisplay.AUTO || !autoBothNormal.spec().equals("1080x2340@3")
                || autoBothNormal.autoFit() != PhoneDisplay.AutoFit.NATIVE)
            throw new AssertionError(autoBothNormal.spec());
        PhoneDisplay autoBothSaver = new PhoneDisplay(PhoneDisplay.AUTO, PhoneDisplay.AUTO, true, 1080, 2340);
        if (autoBothSaver.quality != PhoneDisplay.AUTO || !autoBothSaver.spec().equals("780x1692@2")
                || autoBothSaver.autoFit() != PhoneDisplay.AutoFit.FITS)
            throw new AssertionError(autoBothSaver.spec());
        // Stock aspect-ratio fallback below 844/390 (e.g. 1080x2280): uses 390 pt neutral FALLBACK, not MIN_WIDTH.
        PhoneDisplay shortAspectAuto = new PhoneDisplay(PhoneDisplay.AUTO, 3, false, 1080, 2280);
        if (shortAspectAuto.points != 390 || !shortAspectAuto.standard()
                || shortAspectAuto.autoFit() != PhoneDisplay.AutoFit.FALLBACK)
            throw new AssertionError(shortAspectAuto.spec() + " " + shortAspectAuto.autoFit());
        // Tablet (1600x2400): 1170x2532 exceeds height 2400, so it is FALLBACK, not FITS.
        PhoneDisplay tabletAuto = new PhoneDisplay(PhoneDisplay.AUTO, 3, false, 1600, 2400);
        if (!tabletAuto.standard() || tabletAuto.autoFit() != PhoneDisplay.AutoFit.FALLBACK)
            throw new AssertionError(tabletAuto.spec() + " " + tabletAuto.autoFit());
        // Unknown panel dimensions (0x0): neutral FALLBACK.
        PhoneDisplay unknownAuto = new PhoneDisplay(PhoneDisplay.AUTO, 3, false, 0, 0);
        if (!unknownAuto.standard() || unknownAuto.autoFit() != PhoneDisplay.AutoFit.FALLBACK)
            throw new AssertionError(unknownAuto.spec() + " " + unknownAuto.autoFit());
        PhoneDisplay a56Stock = new PhoneDisplay(390, 3, false, 1080, 2340);
        if (!a56Stock.spec().equals("1170x2538@3") || a56Stock.nativeFit()) throw new AssertionError(a56Stock.spec());
        if (new PhoneDisplay(360, 3).nativeFit()) throw new AssertionError("no panel, no native fit");
        // ikernel refuses a --phone-display width it does not know, and iOS does not boot: these
        // are the widths kernel/identity.cpp accepts and tests/host/identitytest.cpp checks.
        if (!java.util.Arrays.equals(PhoneDisplay.WIDTHS, new int[] {320, 346, 360, 390, 406, 460, 520}))
            throw new AssertionError("PhoneDisplay.WIDTHS changed: change kernel/identity.cpp too");
        checkNativeRim();
        PhoneDisplay stock = new PhoneDisplay(390, 3);
        if (stock.effective(java.util.Collections.emptyList()) != null) throw new AssertionError();
        if (!stock.effective(java.util.Arrays.asList("--phone-display", stock.spec(),
                "--phone-display", "780x1688@2")).mode().equals("780x1688")) throw new AssertionError();
        try {
            stock.effective(java.util.Arrays.asList("--phone-display", "123x456@2"));
            throw new AssertionError();
        } catch (IllegalArgumentException expected) { }
        for (int w : PhoneDisplay.WIDTHS) {
            for (int side : new int[]{2600, 2670, 2800, 2801}) {
                PhoneDisplay other = new PhoneDisplay(w, 3, false, 1200, side);
                PhoneDisplay base = new PhoneDisplay(390, 3, false, 1200, side);
                if (!base.effective(java.util.Arrays.asList("--phone-display", other.spec())).spec().equals(other.spec()))
                    throw new AssertionError(other.spec());
                if (side > 2800 && !other.spec().equals(new PhoneDisplay(w, 3).spec()))
                    throw new AssertionError("above 21:9");
            }
            PhoneDisplay fast = new PhoneDisplay(w, 2), full = new PhoneDisplay(w, 3);
            if (fast.height * 3 != full.height * 2 || fast.width * 3 != full.width * 2
                    || full.height % 2 != 0 || full.width % 2 != 0) throw new AssertionError(w);
            for (boolean saving : new boolean[]{false, true}) {
                PhoneDisplay auto = new PhoneDisplay(w, PhoneDisplay.AUTO, saving);
                if (auto.quality != PhoneDisplay.AUTO || !auto.spec().equals((saving ? fast : full).spec()))
                    throw new AssertionError(auto.spec());
                if (!new PhoneDisplay(w, 3, saving).spec().equals(full.spec())
                        || !new PhoneDisplay(w, 2, saving).spec().equals(fast.spec()))
                    throw new AssertionError("manual");
                if (auto.effective(java.util.Arrays.asList("--panel", "1170x2532@460")) != null)
                    throw new AssertionError("explicit panel");
                PhoneDisplay forced = saving ? full : fast;
                if (!auto.effective(java.util.Arrays.asList("--phone-display", forced.spec()))
                        .spec().equals(forced.spec())) throw new AssertionError("override");
                if ((auto.effective(java.util.Collections.emptyList()) == null) != (w == 390 && !saving))
                    throw new AssertionError("standard");
            }
            for (PhoneDisplay p : new PhoneDisplay[]{fast, full})
                System.out.println(p.mode() + "@" + p.scale);
        }
    }

    private static void checkNativeRim() {
        float band = 5f / 25.4f * 500;
        // A centered 780 x 1688 frame in a 1440 x 3120 host at 500 dpi.
        if (PhoneDisplay.snapToHostRim(806, 3120, 716, 2404, band) != 806
                || PhoneDisplay.snapToHostRim(2314, 3120, 716, 2404, band) != 2314)
            throw new AssertionError("taps inside the frame keep their positions");
        if (PhoneDisplay.snapToHostRim(50, 3120, 716, 2404, band) != 716
                || PhoneDisplay.snapToHostRim(3060, 3120, 716, 2404, band) != 2404)
            throw new AssertionError("touches at the host rim reach the frame edge");
        if (PhoneDisplay.snapToHostRim(2613, 2712, 3, 2709, band) != 2613)
            throw new AssertionError("the band starts at the host edge with thin black bars");
    }
}
