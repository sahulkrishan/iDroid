// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Activity;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.PackageManager;
import android.net.Uri;
import android.os.Handler;
import android.os.Looper;
import android.widget.TextView;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.Locale;

/**
 * New versions of the app: the project's latest release on GitHub (drafts and pre-releases
 * are not "latest"), compared with this one's version name. At a start (onLaunch) a newer one
 * is offered in a dialog, unless the user put it off (a day) or skipped it; the settings'
 * check (SettingsActivity) offers it always. The download is the release's APK, in the
 * browser: Android installs it over this one (same signing key).
 *
 * With beta builds on (the settings' switch), the pre-release "beta" is asked as well: the
 * latest main, built at every change to it (.github/workflows/apk.yml), its version in
 * the release's name. A beta build and a release are then put in the order they were built
 * (compareBuild), and the newer of the two is offered.
 *
 * GitHub is asked at its site, not its API (UpdateSite): the API answers 60 requests in an
 * hour to an address, which many share (a VPN's), and 403 past them; the site counts none.
 * Where the site's answer is not read, the API is asked all the same.
 */
final class UpdateCheck {
    static final String REPO = UpdateSite.REPO;
    // Gone to where the site's answer is not read: with a count of answers to an address.
    private static final String API = "https://api.github.com/repos/" + REPO + "/releases/";
    static final String BETA_TAG = UpdateSite.BETA_TAG;  // the pre-release apk.yml keeps at the latest beta build
    private static final String PREFS = "update", SKIPPED = "skipped", LATER = "later-version", LATER_UNTIL = "later-until",
            BETA = "beta";
    private static final long LATER_FOR = 24 * 3600 * 1000L;
    private static boolean launched;  // one check a process (a start of the app)
    // A start's offer not answered yet, and the activity to show it on: an activity made anew
    // (a configuration change at the start) loses its dialog, and the new one shows it again.
    private static Release pending;
    private static java.lang.ref.WeakReference<Activity> showOn = new java.lang.ref.WeakReference<>(null);

    /**
     * A release: its version ("0.3", no "v"; a beta build's as scripts/build-apk.sh names it,
     * "0.3-2-gabc1234"), notes for this language, and where to get it.
     */
    static final class Release {
        final String version, name, notes, download, page;
        final boolean beta;

        Release(String version, String name, String notes, String download, String page, boolean beta) {
            this.version = version;
            this.name = name;
            this.notes = notes;
            this.download = download;
            this.page = page;
            this.beta = beta;
        }
    }

    interface Result {
        /** On the main thread: the newer release, null if this is the latest, or failed with the reason. */
        void done(Release newer, String error);
    }

    private UpdateCheck() {}

    /** At a start of the app (an activity's onCreate): a newer release the user has not put off is offered. */
    static void onLaunch(Activity a) {
        showOn = new java.lang.ref.WeakReference<>(a);
        if (launched) {
            showPending();
            return;
        }
        launched = true;
        final Context app = a.getApplicationContext();
        check(app, (newer, error) -> {
            if (newer == null) return;
            SharedPreferences p = prefs(app);
            if (newer.version.equals(p.getString(SKIPPED, null))) return;
            // "Later" puts off that version, and a beta build any beta build: there is a new one at every change.
            boolean putOff = newer.beta || newer.version.equals(p.getString(LATER, null));
            if (putOff && System.currentTimeMillis() < p.getLong(LATER_UNTIL, 0)) return;
            pending = newer;
            showPending();
        });
    }

    private static void showPending() {
        Activity a = showOn.get();
        if (pending == null || a == null || a.isFinishing() || a.isDestroyed()) return;
        offer(a, pending, true);
    }

    /** Whether beta builds are offered as well as releases (the settings' switch). */
    static boolean beta(Context c) {
        return prefs(c).getBoolean(BETA, false);
    }

    static void setBeta(Context c, boolean on) {
        prefs(c).edit().putBoolean(BETA, on).apply();
    }

    /** Asks GitHub on a thread of its own; the answer comes on the main thread. */
    static void check(Context c, Result result) {
        final String current = currentVersion(c);
        final boolean chinese = AppLanguage.locale(c).getLanguage().equals("zh");
        final boolean beta = beta(c);
        Handler main = new Handler(Looper.getMainLooper());
        new Thread(() -> {
            Release newer = null;
            String error = null;
            boolean ofApi = false;
            try {
                newer = site(c, current, chinese, beta);
            } catch (IOException | RuntimeException e) {
                // Not read, or not there: the API then, where the count of answers to an address may be used up.
                ofApi = true;
                android.util.Log.w("iDroid", "update check: the site's answer is not read (" + e + "); the API is asked");
                try {
                    newer = api(current, chinese, beta);
                } catch (Limited x) {
                    error = c.getString(R.string.update_rate_limited);
                } catch (Exception x) {
                    error = reason(x);
                }
            }
            android.util.Log.i("iDroid", "update check: " + (newer == null ? "the latest" : newer.version + " is newer")
                    + (ofApi ? " (asked of the API)" : " (asked of the site)"));
            if (error != null) android.util.Log.w("iDroid", "update check: " + error);
            final Release n = newer;
            final String err = error;
            main.post(() -> result.done(n, err));
        }, "update-check").start();
    }

    /**
     * What GitHub's site says of the releases asked for (UpdateSite; nothing is counted): the
     * newer of them, or null where this is the latest. The latest release by where its page
     * redirects, its notes, where it is newer, from the feed. A pre-release build by the
     * feed's entry of its tag, whose title has its version: the feed is asked again each time,
     * for it changes with every build, and a 304 says it is the one read before, of which what
     * was kept serves.
     */
    private static Release site(Context c, String current, boolean chinese, boolean beta) throws IOException {
        String tag = UpdateSite.tagOf(redirect(UpdateSite.latest(), current));
        String version = UpdateSite.versionOfTag(tag);
        if (version == null || version.isEmpty()) throw new IOException("the latest release is not named");
        Release newer = null;
        if (compare(version, current) > 0) {
            Cached cached = kept(c, tag);
            UpdateFeed.Entry e = cached == null ? null : cached.entry;
            if (e == null) {  // a new release: what the feed says of it is read once
                FeedAnswer answer = feed(c, null, current);
                e = answer == null ? null : answer.feed.of(tag);
                if (e != null) keep(c, tag, e, answer.etag);
            }
            newer = release(version, e == null ? "" : UpdateFeed.notes(e.html, chinese), tag, false, current);
        }
        if (beta) {
            // The ETag is read from the file before the request, not from preferences after it:
            // what the request asks about is the entry that file holds.
            Cached before = kept(c, BETA_TAG);
            FeedAnswer answer = feed(c, before == null ? null : before.etag, current);  // again: a new build is a changed feed
            UpdateFeed.Entry e = answer != null ? answer.feed.of(BETA_TAG) : before == null ? null : before.entry;
            if (answer == null && e == null) {  // said to be as read before, of which nothing was kept
                answer = feed(c, null, current);
                e = answer == null ? null : answer.feed.of(BETA_TAG);
            }
            if (answer != null && e != null) keep(c, BETA_TAG, e, answer.etag);
            Release build = e == null ? null : build(e, current, chinese);
            if (build != null && compareBuild(build.version, current) > 0
                    && (newer == null || compareBuild(build.version, newer.version) > 0)) newer = build;
        }
        // Only for the one offered: a HEAD of its APK, or its page where the file is not there.
        if (newer != null) {
            String apk = newer.download;
            if (apk.endsWith(".apk") && !exists(apk, current)) newer = new Release(newer.version, newer.name, newer.notes, newer.page, newer.page, newer.beta);
        }
        return newer;
    }

    /** A pre-release build as the feed's entry of it says: its version is the last word of its title. */
    private static Release build(UpdateFeed.Entry e, String current, boolean chinese) throws IOException {
        String version = UpdateSite.versionOfTitle(e.title);
        if (version.isEmpty() || !Character.isDigit(version.charAt(0)))
            throw new IOException("beta without a version: " + e.title);
        return release(version, UpdateFeed.notes(e.html, chinese), BETA_TAG, true, current);
    }

    /** A release of a tag as the site gives it: the APK by the name the workflow gives it, in the browser as before. */
    private static Release release(String version, String notes, String tag, boolean beta, String current) {
        return new Release(version, "iDroid " + version, notes, UpdateSite.asset(tag), UpdateSite.page(tag), beta);
    }

    /** Whether the address has the file (a HEAD, not the file). */
    private static boolean exists(String url, String current) {
        try {
            HttpURLConnection h = open(url, current);
            h.setRequestMethod("HEAD");
            try {
                return h.getResponseCode() == 200;
            } finally {
                h.disconnect();
            }
        } catch (IOException e) {
            return false;
        }
    }

    /** Where the address redirects to, which is not followed: it is the answer. */
    private static String redirect(String url, String current) throws IOException {
        HttpURLConnection h = open(url, current);
        h.setInstanceFollowRedirects(false);
        try {
            int code = h.getResponseCode();
            if (code != 302 && code != 301 && code != 307) throw new IOException("HTTP " + code);
            return h.getHeaderField("Location");
        } finally {
            h.disconnect();
        }
    }

    /** The feed, and the ETag its response gave, to be kept with the entry that was read of it. */
    private static final class FeedAnswer {
        final UpdateFeed feed;
        final String etag;

        FeedAnswer(UpdateFeed feed, String etag) {
            this.feed = feed;
            this.etag = etag;
        }
    }

    /** The releases' feed; null where it is the one read before (304, by the ETag kept of it). */
    private static FeedAnswer feed(Context c, String etag, String current) throws IOException {
        HttpURLConnection h = open(UpdateSite.feed(), current);
        if (etag != null) h.setRequestProperty("If-None-Match", etag);
        try {
            int code = h.getResponseCode();
            if (code == 304 && etag != null) return null;
            if (code != 200) throw new IOException("HTTP " + code);
            UpdateFeed feed;
            try (InputStream in = h.getInputStream()) {
                feed = UpdateFeed.read(in);
            } catch (IOException e) {
                throw e;
            } catch (Exception e) {  // the parser's word for a feed that is not one
                throw new IOException("the feed is not read", e);
            }
            // Only once the feed is read: the ETag then names the entry that is kept of it.
            String answer = h.getHeaderField("ETag");
            return new FeedAnswer(feed, answer);
        } finally {
            h.disconnect();
        }
    }

    /** One lock for the cache's reads and writes: a reader sees the entry and its ETag whole. */
    private static final Object cacheLock = new Object();

    /** The cached entry and the ETag it was read with, in one critical section. */
    private static final class Cached {
        final UpdateFeed.Entry entry;
        final String etag;

        Cached(UpdateFeed.Entry entry, String etag) {
            this.entry = entry;
            this.etag = etag;
        }
    }

    /** What the feed said of the release of a tag, as it was read (keep); null where nothing was. */
    private static Cached kept(Context c, String tag) throws IOException {
        synchronized (cacheLock) {
            File f = new File(new File(Kernel.home(c), "update-feed"), tag.replace('/', '_') + ".txt");
            if (!f.isFile()) return null;
            String all = new String(Files.readAllBytes(f.toPath()), StandardCharsets.UTF_8);
            int etag = all.indexOf('\n'), title = all.indexOf('\n', etag + 1), link = all.indexOf('\n', title + 1);
            if (etag < 0 || title < 0 || link < 0) return null;
            // The ETag is kept with the entry it was read with, so a 304 names the same thing.
            return new Cached(new UpdateFeed.Entry(all.substring(title + 1, link), all.substring(etag + 1, title), all.substring(link + 1)),
                    all.substring(0, etag));
        }
    }

    private static void keep(Context c, String tag, UpdateFeed.Entry e, String etag) throws IOException {
        synchronized (cacheLock) {
            File dir = new File(Kernel.home(c), "update-feed");
            Files.createDirectories(dir.toPath());
            File f = new File(dir, tag.replace('/', '_') + ".txt"),
                    next = new File(f.getPath() + "." + Thread.currentThread().getId() + ".new");
            // Written whole or not at all: a reader never sees a half-written entry and its ETag.
            Files.write(next.toPath(), (etag + "\n" + e.title + "\n" + e.link + "\n" + e.html).getBytes(StandardCharsets.UTF_8));
            if (!next.renameTo(f)) {
                next.delete();
                throw new IOException("cannot rename " + next);
            }
        }
    }

    private static HttpURLConnection open(String url, String current) throws IOException {
        HttpURLConnection h = (HttpURLConnection) new URL(url).openConnection();
        h.setConnectTimeout(10_000);
        h.setReadTimeout(15_000);
        h.setRequestProperty("User-Agent", "iDroid/" + current);  // github.com answers 403 to a request without one
        return h;
    }

    /** What the API says of the releases asked for, where the site's answer was not read: the newer, or null where this is the latest. */
    private static Release api(String current, boolean chinese, boolean beta) throws Exception {
        if (!beta) {
            Release latest = fetch("latest", false, current, chinese);
            return compare(latest.version, current) > 0 ? latest : null;
        }
        // Either one is enough to answer: the beta may not be there, or the release may not be
        // yet. Where both are newer, the beta build only if it is the later.
        Release newer = null;
        Exception failure = null;
        int answered = 0;
        for (boolean b : new boolean[] {false, true}) {
            try {
                Release r = fetch(b ? "tags/" + BETA_TAG : "latest", b, current, chinese);
                answered++;
                if (compareBuild(r.version, current) > 0 && (newer == null || compareBuild(r.version, newer.version) > 0))
                    newer = r;
            } catch (Exception e) {
                if (failure == null) failure = e;
            }
        }
        if (answered == 0 && failure != null) throw failure;
        return newer;
    }

    /**
     * GitHub answered 403 with nothing left of its 60 checks in an hour for an address, which
     * many share behind one (a VPN's): said to the user in words, as "HTTP 403" says nothing.
     */
    private static final class Limited extends Exception { }

    private static String reason(Exception e) {
        return e.getMessage() != null ? e.getMessage() : e.getClass().getSimpleName();
    }

    /**
     * The dialog that offers a newer release; with "skip this version" at a start's (a beta
     * build's has the release page instead: skipped, the next change's would be offered).
     */
    static void offer(Activity a, Release r, boolean atLaunch) {
        TextView notes = new TextView(a);
        notes.setText(r.notes.isEmpty() ? a.getString(R.string.update_no_notes) : r.notes);
        notes.setTextSize(14);
        notes.setTextColor(a.getColor(R.color.dialog_message));
        notes.setLineSpacing(0f, 1.4f);
        notes.setTextIsSelectable(true);
        int pad = (int) (24 * a.getResources().getDisplayMetrics().density);
        notes.setPadding(pad, pad / 3, pad, 0);
        Dialogs.Builder b = Dialogs.builder(a)
                .setTitle(a.getString(r.beta ? R.string.update_title_beta : R.string.update_title, r.version, currentVersion(a)))
                .setView(notes);
        if (atLaunch) {
            // Answered (a button, or back): not shown again in this process.
            b.setPositiveButton(R.string.update_download, (d, w) -> {
                pending = null;
                open(a, r.download);
            });
            b.setOnCancelListener(d -> pending = null);
            b.setNegativeButton(R.string.update_later, (d, w) -> {
                pending = null;
                prefs(a).edit().putString(LATER, r.version).putLong(LATER_UNTIL, System.currentTimeMillis() + LATER_FOR).apply();
            });
            if (r.beta) {
                b.setNeutralButton(R.string.update_page, (d, w) -> {
                    pending = null;
                    open(a, r.page);
                });
            } else {
                b.setNeutralButton(R.string.update_skip, (d, w) -> {
                    pending = null;
                    prefs(a).edit().putString(SKIPPED, r.version).apply();
                });
            }
        } else {
            b.setPositiveButton(R.string.update_download, (d, w) -> open(a, r.download));
            b.setNegativeButton(R.string.update_later, null);
            b.setNeutralButton(R.string.update_page, (d, w) -> open(a, r.page));
        }
        b.show();
    }

    static String currentVersion(Context c) {
        try {
            String v = c.getPackageManager().getPackageInfo(c.getPackageName(), 0).versionName;
            return v != null ? v : "0";
        } catch (PackageManager.NameNotFoundException e) {
            return "0";
        }
    }

    static void open(Context c, String url) {
        try {
            c.startActivity(new Intent(Intent.ACTION_VIEW, Uri.parse(url)).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
        } catch (RuntimeException e) {
            android.widget.Toast.makeText(c, url, android.widget.Toast.LENGTH_LONG).show();
        }
    }

    private static SharedPreferences prefs(Context c) {
        return c.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
    }

    /**
     * A release: "latest", or "tags/NAME". A beta build's version is the last word of the
     * release's name ("iDroid beta 0.3-2-gabc1234"), its tag being always the same.
     */
    private static Release fetch(String which, boolean beta, String current, boolean chinese) throws Exception {
        HttpURLConnection h = (HttpURLConnection) new URL(API + which).openConnection();
        h.setConnectTimeout(10_000);
        h.setReadTimeout(15_000);
        h.setRequestProperty("Accept", "application/vnd.github+json");
        h.setRequestProperty("User-Agent", "iDroid/" + current);
        try {
            int code = h.getResponseCode();
            if ((code == 403 || code == 429) && "0".equals(h.getHeaderField("X-RateLimit-Remaining"))) throw new Limited();
            if (code != 200) throw new java.io.IOException("HTTP " + code);
            JSONObject j = new JSONObject(read(h.getInputStream()));
            String tag = j.getString("tag_name");
            String page = j.optString("html_url", "https://github.com/" + REPO + "/releases/latest");
            String download = page;
            JSONArray assets = j.optJSONArray("assets");
            for (int i = 0; assets != null && i < assets.length(); i++) {
                JSONObject asset = assets.getJSONObject(i);
                if (asset.optString("name").toLowerCase(Locale.ROOT).endsWith(".apk")) {
                    download = asset.optString("browser_download_url", page);
                    break;
                }
            }
            String name = j.optString("name", tag);
            String version = beta ? lastWord(name) : tag;
            if (version.startsWith("v") || version.startsWith("V")) version = version.substring(1);
            if (beta && (version.isEmpty() || !Character.isDigit(version.charAt(0))))
                throw new java.io.IOException("beta without a version: " + name);
            return new Release(version, name, notes(j.optString("body", ""), chinese), download, page, beta);
        } finally {
            h.disconnect();
        }
    }

    private static String lastWord(String s) {
        String t = s.trim();
        return t.substring(t.lastIndexOf(' ') + 1);
    }

    private static String read(InputStream in) throws java.io.IOException {
        try (InputStream i = in) {
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            byte[] buf = new byte[8192];
            for (int n; (n = i.read(buf)) > 0; ) out.write(buf, 0, n);
            return out.toString("UTF-8");
        }
    }

    /**
     * The release notes, in this language and as plain text. The project's notes are English,
     * then a line "---", then Chinese; the Markdown is taken out (headings, emphasis, links,
     * quotes, GitHub's [!NOTE] marks), lists become bullets.
     */
    static String notes(String body, boolean chinese) {
        body = body.replace("\r\n", "\n");
        String[] halves = body.split("\n---+\n");
        String part = halves[0];
        if (halves.length > 1) {
            for (String h : halves) {
                if (hasHan(h) == chinese) { part = h; break; }
            }
        }
        StringBuilder out = new StringBuilder();
        for (String line : part.split("\n")) {
            String l = line.trim();
            if (l.matches(">?\\s*\\[![A-Z]+\\]")) continue;
            l = l.replaceFirst("^>\\s?", "")
                    .replaceFirst("^#{1,6}\\s+", "")
                    .replaceFirst("^[-*]\\s+", "• ")
                    .replaceAll("\\[([^\\]]+)\\]\\([^)]+\\)", "$1")
                    .replace("**", "")
                    .replace("`", "");
            if (l.isEmpty() && (out.length() == 0 || out.toString().endsWith("\n\n"))) continue;
            out.append(l).append('\n');
        }
        return out.toString().trim();
    }

    private static boolean hasHan(String s) {
        for (int i = 0; i < s.length(); i++)
            if (Character.UnicodeScript.of(s.charAt(i)) == Character.UnicodeScript.HAN) return true;
        return false;
    }

    /**
     * Versions compared by their numbers: "0.10" after "0.9", "1.0" the same as "1". What follows
     * a "-" is not compared: a build after a tag (scripts/build-apk.sh: "0.2-3-gabc1234") is
     * that tag's version, so the next release is offered to it and the same one is not.
     */
    static int compare(String a, String b) {
        String[] x = release(a).split("[^0-9]+"), y = release(b).split("[^0-9]+");
        for (int i = 0; i < Math.max(x.length, y.length); i++) {
            long p = i < x.length && !x[i].isEmpty() ? Long.parseLong(x[i]) : 0;
            long q = i < y.length && !y[i].isEmpty() ? Long.parseLong(y[i]) : 0;
            if (p != q) return p < q ? -1 : 1;
        }
        return 0;
    }

    private static String release(String version) {
        int dash = version.indexOf('-');
        return dash < 0 ? version : version.substring(0, dash);
    }

    /**
     * Builds in the order they were made: by the release they follow, then by the commits
     * since it ("0.3-2-gabc1234" after "0.3-1-gdef5678", which is after "0.3"). On main's
     * history, the order of their version codes (the number of commits), which Android
     * installs by.
     */
    static int compareBuild(String a, String b) {
        int c = compare(a, b);
        return c != 0 ? c : Long.compare(commitsAfter(a), commitsAfter(b));
    }

    private static long commitsAfter(String version) {
        String[] parts = version.split("-");
        return parts.length > 1 && parts[1].matches("[0-9]{1,18}") ? Long.parseLong(parts[1]) : 0;
    }
}
