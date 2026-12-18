// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.net.URI;
import java.net.URISyntaxException;

/**
 * Where GitHub's site says what its API does of the project's releases, and how it is read
 * (UpdateCheck). The API answers 60 requests in an hour to an address, which many share (a
 * VPN's); the site counts none. No Android here, so tests/android/UpdateSiteTest.java runs it
 * on a JVM.
 */
final class UpdateSite {
    static final String REPO = "tiann/iDroid";
    static final String BETA_TAG = "beta";  // the pre-release apk.yml keeps at the latest beta build
    private static final String SITE = "https://github.com/" + REPO;

    private UpdateSite() { }

    /** Redirects to the page of the latest release that is no pre-release: its tag is in the address it gives. */
    static String latest() {
        return SITE + "/releases/latest";
    }

    /** The releases' feed: an entry for each, a pre-release build's with its version in its title. */
    static String feed() {
        return SITE + "/releases.atom";
    }

    static String page(String tag) {
        return SITE + "/releases/tag/" + tag;
    }

    /**
     * The APK of the release of a tag, by the name the workflow gives it
     * (.github/workflows/apk.yml: "iDroid-" and the tag, its slashes as dashes), which makes
     * a pre-release build's "iDroid-beta.apk".
     */
    static String asset(String tag) {
        return SITE + "/releases/download/" + tag + "/iDroid-" + tag.replace('/', '-') + ".apk";
    }

    /**
     * The tag in the address of one of this project's release pages, as a redirect gives it
     * ("https://github.com/tiann/iDroid/releases/tag/v0.9", or the same from its slash): "v0.9".
     * Null where the address is not one.
     */
    static String tagOf(String location) {
        if (location == null) return null;
        try {
            URI uri = new URI(location);
            if (uri.isAbsolute()) {
                String authority = uri.getRawAuthority();
                // Restrict the authority to ASCII before Unicode case folding.
                if (!"https".equalsIgnoreCase(uri.getScheme())
                        || authority == null || !authority.matches("[A-Za-z0-9.:]+")
                        || !("github.com".equalsIgnoreCase(authority)
                        || "github.com:443".equalsIgnoreCase(authority))) return null;
            } else if (!location.startsWith("/") || location.startsWith("//")) {
                // Only an origin-relative path, not a network-path reference.
                return null;
            }
            String prefix = "/" + REPO + "/releases/tag/";
            String path = uri.getRawPath();
            if (path == null || !path.startsWith(prefix)) return null;
            String tag = path.substring(prefix.length());
            while (tag.endsWith("/")) tag = tag.substring(0, tag.length() - 1);
            if (tag.isEmpty()) return null;
            // Do not accept ambiguous path components, including encoded dot segments.
            String[] parts = uri.getPath().substring(prefix.length()).split("/");
            if (parts.length == 0) return null;
            for (String part : parts)
                if (part.isEmpty() || part.equals(".") || part.equals("..")) return null;
            return tag;
        } catch (URISyntaxException e) {
            return null;
        }
    }

    /** The version a release's tag names, as the API's did: "v0.9" is "0.9". */
    static String versionOfTag(String tag) {
        if (tag == null) return null;
        return tag.startsWith("v") || tag.startsWith("V") ? tag.substring(1) : tag;
    }

    /** The version a pre-release build's title names: the last word of it ("iDroid beta 0.9-86-gabc1234"). */
    static String versionOfTitle(String title) {
        if (title == null) return "";
        String t = title.trim();
        String last = t.substring(t.lastIndexOf(' ') + 1);
        return last.startsWith("v") || last.startsWith("V") ? last.substring(1) : last;
    }

    /** Whether that address is the page of the release of that tag. */
    static boolean isPage(String link, String tag) {
        return link != null && link.equals(page(tag));
    }
}
