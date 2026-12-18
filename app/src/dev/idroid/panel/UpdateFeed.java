// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import org.w3c.dom.Document;
import org.w3c.dom.Element;
import org.w3c.dom.NodeList;
import org.xml.sax.InputSource;

import java.io.InputStream;
import java.util.ArrayList;
import java.util.List;

import javax.xml.parsers.DocumentBuilderFactory;

/**
 * GitHub's feed of the project's releases (UpdateSite.feed), read: of each release its page's
 * address (of its tag), its title and its notes as the site shows them. No Android here, so
 * tests/android/UpdateFeedTest.java runs it on a JVM.
 */
final class UpdateFeed {
    /** A release as the feed has it. `html` is its notes rendered (both languages, a rule between). */
    static final class Entry {
        final String link, title, html;

        Entry(String link, String title, String html) {
            this.link = link;
            this.title = title;
            this.html = html;
        }
    }

    final List<Entry> entries = new ArrayList<>();

    /** The feed's entries, in its order (the first few: a feed is long, its notes are). */
    static UpdateFeed read(InputStream in) throws Exception {
        DocumentBuilderFactory factory = DocumentBuilderFactory.newInstance();
        try {  // no document type in a feed: none is followed
            factory.setFeature("http://apache.org/xml/features/disallow-doctype-decl", true);
        } catch (Exception ignored) {
            // a parser without that switch: a feed has no document type to guard against
        }
        Document document = factory.newDocumentBuilder().parse(new InputSource(in));
        UpdateFeed feed = new UpdateFeed();
        NodeList entries = document.getDocumentElement().getElementsByTagName("entry");
        for (int i = 0; i < entries.getLength() && i < 20; i++) {
            Element e = (Element) entries.item(i);
            String link = null;
            NodeList links = e.getElementsByTagName("link");
            for (int j = 0; j < links.getLength(); j++) {
                Element l = (Element) links.item(j);
                if ("alternate".equals(l.getAttribute("rel"))) link = l.getAttribute("href");
            }
            feed.entries.add(new Entry(link, text(e, "title"), text(e, "content")));
        }
        return feed;
    }

    private static String text(Element e, String name) {
        NodeList nodes = e.getElementsByTagName(name);
        return nodes.getLength() == 0 ? "" : nodes.item(0).getTextContent().trim();
    }

    /** The release of that tag (UpdateSite.isPage), or null where the feed has none. */
    Entry of(String tag) {
        for (Entry e : entries) if (UpdateSite.isPage(e.link, tag)) return e;
        return null;
    }

    /**
     * A release's notes in this language, as plain text. The project's are English, then a
     * rule, then Chinese; what has no rule is given as it is. Lists become bullets.
     */
    static String notes(String html, boolean chinese) {
        String[] halves = html == null ? new String[0] : html.split("(?i)<hr[^>]*>");
        String part = halves.length > 0 ? halves[0] : "";
        if (halves.length > 1) for (String h : halves) if (hasHan(plain(h)) == chinese) part = h;
        return plain(part);
    }

    /** HTML as the words in it, a line for each of its paragraphs, list items and headings. */
    private static String plain(String html) {
        final String line = "\u0001", bullet = "\u0002";
        String t = html.replaceAll("(?i)<br\\s*/?>", line)
                .replaceAll("(?i)<li\\s*>", " " + bullet)
                .replaceAll("(?i)</(p|li|ul|ol|h[1-6]|div|pre|blockquote)>", line)
                .replaceAll("<[^>]+>", "")
                .replace("&nbsp;", " ").replace("&lt;", "<").replace("&gt;", ">")
                .replace("&quot;", "\"").replace("&#39;", "'").replace("&amp;", "&")
                .replaceAll("[ \\t\\r\\n]+", " ")
                .replace(bullet, "• ")
                .replaceAll("•\\s+", "• ");  // one space after each, whatever lay between the tags
        StringBuilder out = new StringBuilder();
        for (String l : t.split(line)) {
            String s = l.trim();
            if (s.isEmpty() && (out.length() == 0 || out.toString().endsWith("\n\n"))) continue;
            out.append(s).append('\n');
        }
        return out.toString().trim();
    }

    static boolean hasHan(String s) {
        for (int i = 0; i < s.length(); i++)
            if (Character.UnicodeScript.of(s.charAt(i)) == Character.UnicodeScript.HAN) return true;
        return false;
    }
}
