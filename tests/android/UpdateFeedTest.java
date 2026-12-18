// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.ByteArrayInputStream;
import java.nio.charset.StandardCharsets;

public class UpdateFeedTest {
    private static final String NOTES = "<p>Built from main at <a href=\"https://github.com/tiann/iDroid/commit/b8ea481\">b8ea481</a>."
            + " Published without being tested.</p>\n<hr>\n"
            + "<p>由 main 的 <a href=\"https://github.com/tiann/iDroid/commit/b8ea481\">b8ea481</a> 构建，未经测试。</p>\n"
            + "<ul>\n<li>\n<a href=\"#2559\">#2559</a> gpu: blurs\n</li>\n<li>第二个条目</li>\n</ul>";

    public static void main(String[] args) throws Exception {
        String feed = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                + "<feed xmlns=\"http://www.w3c.org/2005/Atom\" xmlns:media=\"http://search.yahoo.com/mrss/\">\n"
                + "  <link type=\"text/html\" rel=\"alternate\" href=\"https://github.com/tiann/iDroid\"/>\n"
                + "  <link type=\"application/atom+xml\" rel=\"self\" href=\"https://github.com/tiann/iDroid/releases.atom\"/>\n"
                + "  <title>Release notes from iDroid</title>\n  <updated>2026-12-16T09:54:22Z</updated>\n"
                + "  <id>tag:github.com,2008:Repository/1489890511/iDroid</id>\n"
                + entry(UpdateSite.BETA_TAG, "iDroid beta 0.9-86-gb8ea481", NOTES)
                + entry("v0.9", "iDroid 0.9", "<p>Only English &amp; &lt;b&gt;bold&lt;/b&gt;.</p><ul><li>One</li><li>Two</li></ul>")
                + entry("v0.8", "iDroid 0.8", "")
                + "</feed>\n";
        UpdateFeed read = UpdateFeed.read(new ByteArrayInputStream(feed.getBytes(StandardCharsets.UTF_8)));

        // The entries, by their pages' tags; the feed's own title and links are no entry's.
        if (read.entries.size() != 3) throw new AssertionError(read.entries.size());
        UpdateFeed.Entry beta = read.of(UpdateSite.BETA_TAG), release = read.of("v0.9");
        if (beta == null || release == null || read.of("v0.8") == null || read.of("v0.7") != null)
            throw new AssertionError();
        if (!beta.link.equals(UpdateSite.page(UpdateSite.BETA_TAG)) || !release.link.equals(UpdateSite.page("v0.9")))
            throw new AssertionError();
        if (!"0.9-86-gb8ea481".equals(UpdateSite.versionOfTitle(beta.title)) || !"".equals(read.of("v0.8").html))
            throw new AssertionError(beta.title);
        if (!NOTES.equals(beta.html)) throw new AssertionError(beta.html);

        // The notes, in either language: a list's items are bullets, a line for each paragraph.
        if (!UpdateFeed.notes(beta.html, false).equals("Built from main at b8ea481. Published without being tested."))
            throw new AssertionError(UpdateFeed.notes(beta.html, false));
        if (!UpdateFeed.notes(beta.html, true).equals("由 main 的 b8ea481 构建，未经测试。\n• #2559 gpu: blurs\n• 第二个条目"))
            throw new AssertionError(UpdateFeed.notes(beta.html, true));
        // With no rule in them, both languages have the same; a tag written as words stays words.
        String once = "Only English & <b>bold</b>.\n• One\n• Two";
        if (!UpdateFeed.notes(release.html, false).equals(once) || !UpdateFeed.notes(release.html, true).equals(once))
            throw new AssertionError(UpdateFeed.notes(release.html, false));
        if (!UpdateFeed.notes(null, false).equals("") || !UpdateFeed.notes("<h2>Title</h2><p>a<br>b &amp; c</p>", false)
                .equals("Title\na\nb & c"))
            throw new AssertionError(UpdateFeed.notes("<h2>Title</h2><p>a<br>b &amp; c</p>", false));

        // A document type is not read.
        try {
            UpdateFeed.read(new ByteArrayInputStream(("<!DOCTYPE foo [<!ENTITY xxe SYSTEM \"file:///nope\">]>" + feed)
                    .getBytes(StandardCharsets.UTF_8)));
            throw new AssertionError("a document type was read");
        } catch (org.xml.sax.SAXException expected) {
            // refused before anything in it is followed
        }
        System.out.println("UpdateFeed OK");
    }

    /** An entry as GitHub writes one: its notes' HTML escaped a second time in the XML. */
    private static String entry(String tag, String title, String html) {
        return "  <entry>\n    <id>tag:github.com,2008:Repository/1489890511/" + tag + "</id>\n"
                + "    <link rel=\"alternate\" type=\"text/html\" href=\"" + UpdateSite.page(tag) + "\"/>\n"
                + "    <title>" + title + "</title>\n    <content type=\"html\">"
                + html.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;") + "</content>\n"
                + "    <author><name>tiann</name></author>\n  </entry>\n";
    }
}
