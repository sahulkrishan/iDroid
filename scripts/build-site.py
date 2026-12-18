#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Makes idroid.run from site/: what .github/workflows/site.yml publishes.

A page in site/ is an index.html (site/index.html is /, site/devices/index.html is /devices/)
that holds both of its languages: an element whose class is "en" or "zh" is in that language
alone, and an attribute data-zh-NAME gives attribute NAME its Chinese value. The build writes
the English page at the page's address and the Chinese one under /zh/, each without the other
language, and puts in what every page shares:

  <!--#head-->    the head: canonical address, hreflang, Open Graph, the redirect of a reader
                  whose browser (or whose earlier choice) asks for the other language
  <!--#nav-->     site/_partials/nav.html
  <!--#footer-->  site/_partials/footer.html
  <!--#crumbs-->  the way back to the home page

and the structured data a page's content gives: its WebPage, its breadcrumbs, and an FAQPage
of its <details> questions, in its language. {{version}} and the like are the latest
release's (CONTEXT below).

The download page and the release notes come from GitHub's releases: /download/ offers the
latest release's APK, and /releases/VERSION/ has each release's notes, its English and its
Chinese half (the notes are English, a rule, then Chinese, as the app's UpdateFeed reads them).

Names beginning with "_" in site/ are the build's own and are not published. The build ends by
checking that every address a page links to on the site is there.

  scripts/build-site.py [--out build/site] [--releases FILE] [--save-releases FILE]

--out is a new or empty directory, or one the script made before (it leaves a file named
.build-site there): it is cleared and filled again, and any other is refused.

GH_TOKEN or GITHUB_TOKEN, where set, is sent to GitHub's API. --releases reads the releases from
a file --save-releases wrote, to build again without asking GitHub.
"""

import argparse
import datetime
import hashlib
import html
import json
import os
import re
import shutil
import subprocess
import sys
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SRC = ROOT / "site"
BASE = "https://idroid.run"
REPO = "tiann/iDroid"

LANGS = ("en", "zh")
OTHER = {"en": "zh", "zh": "en"}
HTML_LANG = {"en": "en", "zh": "zh-Hans"}
OG_LOCALE = {"en": "en_US", "zh": "zh_CN"}
OG_IMAGE = {"en": "/og.jpg", "zh": "/og-zh.jpg"}
OG_ALT = {
    "en": "iDroid: Run iOS on Android. Open an app, you're in iOS. No flashing, no root, no emulation, open source.",
    "zh": "iDroid：在安卓上运行 iOS。打开 App，就是 iOS。不刷机、不 root、没有模拟器、开源。",
}
HOME = {"en": "Home", "zh": "首页"}
RELEASES = {"en": "Releases", "zh": "版本"}
MARK = ".build-site"  # in an output directory: this script made it, and may clear it
MONTHS = ("January", "February", "March", "April", "May", "June", "July", "August",
          "September", "October", "November", "December")


def fail(msg):
    sys.exit(f"build-site: {msg}")


# ---------- one language of a page ----------

TAG = re.compile(r"<!--.*?-->|<(/?)([a-zA-Z][a-zA-Z0-9-]*)((?:[^>\"']|\"[^\"]*\"|'[^']*')*)>", re.S)
RAW = {"script", "style"}
VOID = {"area", "base", "br", "col", "embed", "hr", "img", "input", "link", "meta", "source", "track", "wbr"}


def lang_of(attrs):
    m = re.search(r'\bclass="([^"]*)"', attrs)
    if not m:
        return None
    classes = m.group(1).split()
    return "en" if "en" in classes else "zh" if "zh" in classes else None


def raw_end(text, name, start):
    end = text.lower().find("</" + name, start)
    if end < 0:
        fail(f"<{name}> without its end")
    return text.index(">", end) + 1


def only(text, lang):
    """The text without the elements of the other language."""
    other, out, kept, pos = OTHER[lang], [], 0, 0
    while True:
        m = TAG.search(text, pos)
        if not m:
            break
        if m.group(0).startswith("<!--") or m.group(1):
            pos = m.end()
            continue
        name, attrs = m.group(2).lower(), m.group(3)
        if name in RAW:
            end = raw_end(text, name, m.end())
        elif lang_of(attrs) == other and (name in VOID or attrs.rstrip().endswith("/")):
            end = m.end()
        elif lang_of(attrs) == other:
            depth, end = 1, m.end()
            while depth:
                n = TAG.search(text, end)
                if not n:
                    fail(f"<{name}> at {text[:m.start()].count(chr(10)) + 1} without its end")
                end = n.end()
                if n.group(2) and n.group(2).lower() == name:
                    depth += -1 if n.group(1) else 1
        else:
            pos = m.end()
            continue
        if lang_of(attrs) == other:
            out.append(text[kept:m.start()])
            kept = end
        pos = end
    out.append(text[kept:])
    return "".join(out)


def outside_raw(text, fn):
    """fn applied to the text outside <script> and <style> elements."""
    parts, pos = [], 0
    for m in re.finditer(r"<(script|style)\b.*?</\1>", text, re.S | re.I):
        parts.append(fn(text[pos:m.start()]))
        parts.append(m.group(0))
        pos = m.end()
    parts.append(fn(text[pos:]))
    return "".join(parts)


def zh_attributes(text, lang):
    """data-zh-NAME="value": NAME's value in a Chinese page; gone from both."""
    def tag(m):
        t = m.group(0)
        zh = re.findall(r'\sdata-zh-([a-z-]+)="([^"]*)"', t)
        if not zh:
            return t
        t = re.sub(r'\sdata-zh-[a-z-]+="[^"]*"', "", t)
        if lang == "zh":
            for name, value in zh:
                t, n = re.subn(r'(\s' + name + r'=")[^"]*"', lambda a: a.group(1) + value + '"', t, count=1)
                if not n:
                    fail(f"data-zh-{name} on a tag without {name}: {t[:80]}")
        return t
    return outside_raw(text, lambda s: re.sub(r"<[a-zA-Z][^>]*>", tag, s))


def zh_links(text, zh_paths):
    """The site's own pages, in a Chinese page, are their Chinese ones."""
    def link(m):
        path, frag = m.group(1), m.group(2) or ""
        return f'href="/zh{path}{frag}"' if path in zh_paths else m.group(0)
    return outside_raw(text, lambda s: re.sub(r'href="(/[^"#?]*)(#[^"]*)?"', link, s))


def text_of(fragment):
    return re.sub(r"\s+", " ", html.unescape(re.sub(r"<[^>]+>", "", fragment))).strip()


def address(path, lang):
    return BASE + (path if lang == "en" else "/zh" + path)


def day(iso, lang):
    d = datetime.date.fromisoformat(iso[:10])
    return f"{MONTHS[d.month - 1]} {d.day}, {d.year}" if lang == "en" else f"{d.year} 年 {d.month} 月 {d.day} 日"


def git_date(*paths):
    """The date of the last commit that changed any of the paths."""
    r = subprocess.run(["git", "-C", str(ROOT), "log", "-1", "--format=%cs", "--", *map(str, paths)],
                       capture_output=True, text=True)
    return r.stdout.strip() or datetime.date.today().isoformat()


# ---------- what every page shares ----------

def head(page, lang, title, description):
    url = address(page["path"], lang)
    both = OTHER[lang] in page["langs"]
    h = [
        '<meta charset="utf-8">',
        '<meta name="viewport" content="width=device-width, initial-scale=1">',
        '<meta name="theme-color" content="#000000">',
        '<link rel="icon" href="/idroid-logo.svg" type="image/svg+xml">',
        '<link rel="stylesheet" href="/site.css">',
        f'<link rel="canonical" href="{url}">',
    ]
    if both:
        h += [f'<link rel="alternate" hreflang="en" href="{address(page["path"], "en")}">',
              f'<link rel="alternate" hreflang="zh-Hans" href="{address(page["path"], "zh")}">',
              f'<link rel="alternate" hreflang="x-default" href="{address(page["path"], "en")}">']
    t, d = html.escape(title), html.escape(description)
    image = BASE + OG_IMAGE[lang]
    h += [
        '<meta property="og:type" content="website">',
        f'<meta property="og:url" content="{url}">',
        f'<meta property="og:title" content="{t}">',
        f'<meta property="og:description" content="{d}">',
        '<meta property="og:site_name" content="iDroid">',
        f'<meta property="og:locale" content="{OG_LOCALE[lang]}">',
    ]
    if both:
        h.append(f'<meta property="og:locale:alternate" content="{OG_LOCALE[OTHER[lang]]}">')
    h += [
        f'<meta property="og:image" content="{image}">',
        '<meta property="og:image:width" content="1200">',
        '<meta property="og:image:height" content="630">',
        f'<meta property="og:image:alt" content="{html.escape(OG_ALT[lang])}">',
        '<meta name="twitter:card" content="summary_large_image">',
        f'<meta name="twitter:title" content="{t}">',
        f'<meta name="twitter:description" content="{d}">',
        f'<meta name="twitter:image" content="{image}">',
        '<meta name="robots" content="index, follow, max-snippet:-1, max-image-preview:large, max-video-preview:-1">',
        '<link rel="alternate" type="text/plain" href="https://idroid.run/llms.txt" title="iDroid for language models (llms.txt)">',
    ]
    if both:
        # A reader of Chinese comes to the Chinese page: by the language they chose here before,
        # else by the browser's. Only the English page moves a reader by the browser's language,
        # so a crawler (which keeps nothing and reads English) stays where it was sent.
        other = "/zh" + page["path"] if lang == "en" else page["path"]
        test = ("to ? to === 'zh' : /^zh/i.test(navigator.language || '')" if lang == "en"
                else "to === 'en'")
        h.append("<script>\n(function () {\n  var to = null;\n"
                 "  try { to = localStorage.getItem('lang'); } catch (e) {}\n"
                 f"  if ({test}) location.replace('{other}' + location.search + location.hash);\n"
                 "})();\n</script>")
    return "\n".join(h) + "\n"


def crumbs_html(page, lang):
    if not page["crumbs"]:
        return ""
    trail = [f'<a href="{path}">{html.escape(name[lang])}</a>' for name, path in page["crumbs"][:-1]]
    trail.append(html.escape(page["crumbs"][-1][0][lang]))
    return '<p class="crumbs">' + " / ".join(trail) + "</p>"


def structured(text, page, lang, title, description):
    """The page's JSON-LD: the source's own, and the WebPage, breadcrumbs and FAQ of this one."""
    m = re.search(r'<script type="application/ld\+json">(.*?)</script>\n?', text, re.S)
    data = json.loads(m.group(1)) if m else {"@context": "https://schema.org", "@graph": []}
    graph = data["@graph"]
    url = address(page["path"], lang)
    node = {"@type": "WebPage", "@id": url + "#page", "url": url, "name": title, "description": description,
            "inLanguage": HTML_LANG[lang], "isPartOf": {"@id": BASE + "/#site"}, "dateModified": page["modified"]}
    if page["path"] == "/":
        node["about"] = {"@id": BASE + "/#app"}
        node["primaryImageOfPage"] = BASE + OG_IMAGE[lang]
    if page["crumbs"]:
        crumbs = {"@type": "BreadcrumbList", "@id": url + "#crumbs", "itemListElement": [
            {"@type": "ListItem", "position": i + 1, "name": name[lang], "item": address(path, lang)}
            for i, (name, path) in enumerate(page["crumbs"])]}
        node["breadcrumb"] = {"@id": crumbs["@id"]}
        graph.append(crumbs)
    graph.append(node)
    faq = [(text_of(q), text_of(a)) for q, a in
           re.findall(r"<details>\s*<summary>(.*?)</summary>(.*?)</details>", text, re.S)]
    if faq:
        graph.append({"@type": "FAQPage", "@id": url + "#faq", "inLanguage": HTML_LANG[lang], "mainEntity": [
            {"@type": "Question", "name": q, "acceptedAnswer": {"@type": "Answer", "text": a}} for q, a in faq]})
    ld = json.dumps(data, ensure_ascii=False, indent=1).replace("</", "<\\/")
    block = f'<script type="application/ld+json">\n{ld}\n</script>\n'
    if m:
        return text[:m.start()] + block + text[m.end():]
    return text.replace("</head>", block + "</head>", 1)


PARTIALS = {}


def render(source, lang, page, context, zh_paths):
    t = (source.replace("<!--#nav-->", PARTIALS["nav"]).replace("<!--#footer-->", PARTIALS["footer"])
         .replace("<!--#crumbs-->", crumbs_html(page, lang)))
    other = OTHER[lang]
    values = dict(context)
    if other in page["langs"]:
        values["lang_url"] = address(page["path"], other)
    else:  # no page of the other language: its home page
        values["lang_url"] = address("/", other)
    values.update(lang_hreflang=HTML_LANG[other], lang_to=other)

    def value(m):
        if m.group(1) not in values:
            fail(f"{page['path']}: no value for {{{{{m.group(1)}}}}}")
        return values[m.group(1)]
    t = re.sub(r"\{\{(\w+)\}\}", value, t)
    t = only(t, lang)
    t = zh_attributes(t, lang)
    if lang == "zh":
        t = zh_links(t, zh_paths)
    t, n = re.subn(r'<html lang="en">', f'<html lang="{HTML_LANG[lang]}" data-lang="{lang}">', t, count=1)
    if not n:
        fail(f'{page["path"]}: no <html lang="en">')
    m = re.search(r"<title>(.*?)</title>", t, re.S)
    title = text_of(m.group(1))
    t = t[:m.start()] + f"<title>{html.escape(title, quote=False)}</title>" + t[m.end():]
    description = html.unescape(re.search(r'<meta name="description" content="([^"]*)"', t).group(1))
    t = t.replace("<!--#head-->", head(page, lang, title, description), 1)
    return structured(t, page, lang, title, description)


# ---------- releases ----------

def fetch_releases():
    token = os.environ.get("GH_TOKEN") or os.environ.get("GITHUB_TOKEN")
    out, n = [], 1
    while True:
        req = urllib.request.Request(
            f"https://api.github.com/repos/{REPO}/releases?per_page=100&page={n}",
            headers={"Accept": "application/vnd.github.html+json", "User-Agent": "idroid-site-build",
                     **({"Authorization": f"Bearer {token}"} if token else {})})
        with urllib.request.urlopen(req, timeout=60) as r:
            got = json.load(r)
        out += got
        if len(got) < 100:
            return out
        n += 1


def chinese(fragment):
    words = text_of(fragment)
    han = len(re.findall(r"[㐀-鿿]", words))
    return han > 0.2 * len(re.findall(r"[A-Za-z]", words))


def halves(body):
    """The English and the Chinese notes: the parts before and from the first part in Chinese."""
    parts = re.split(r"(?i)<hr\s*/?>", body)
    k = next((i for i, p in enumerate(parts) if chinese(p)), None)
    if not k:  # none in Chinese, or nothing before it
        return body, None
    return "<hr>".join(parts[:k]), "<hr>".join(parts[k:])


def tidy(notes):
    notes = re.sub(r'\sdata-[a-z-]+="[^"]*"', "", notes)
    notes = re.sub(r'\sclass="(?:issue-link js-issue-link|commit-link|user-mention notranslate)"', "", notes)
    return notes.replace('href="/', 'href="https://github.com/').strip()


def sha256_of(url):
    h = hashlib.sha256()
    with urllib.request.urlopen(urllib.request.Request(url, headers={"User-Agent": "idroid-site-build"}),
                                timeout=300) as r:
        for chunk in iter(lambda: r.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def releases(raw):
    out = []
    for r in raw:
        if r.get("draft") or r.get("prerelease") or not r.get("published_at"):
            continue
        tag = r["tag_name"]
        en, zh = halves(r.get("body_html") or "")
        apk = next((a for a in r.get("assets", []) if a["name"].endswith(".apk")), None)
        out.append({"tag": tag, "version": tag[1:] if tag.startswith("v") else tag, "date": r["published_at"][:10],
                    "published": r["published_at"], "page": r["html_url"], "apk": apk,
                    "notes": {"en": tidy(en), "zh": tidy(zh) if zh else None}})
    out.sort(key=lambda r: r["published"], reverse=True)
    if not out or not out[0]["apk"]:
        fail("no release with an APK")
    return out


def release_source(r, lang):
    v = r["version"]
    if lang == "en":
        title = f"iDroid {v}: what's new"
        desc = (f"What changed in iDroid {v}, released on {day(r['date'], 'en')}: new features, fixes and "
                "known issues, and the APK to download.")
        bar = [day(r["date"], "en")]
        get, gh = "Download the APK", "On GitHub"
    else:
        title = f"iDroid {v} 更新说明"
        desc = f"iDroid {v}（{day(r['date'], 'zh')}发布）的新功能、修复和已知问题，以及 APK 下载。"
        bar = [day(r["date"], "zh")]
        get, gh = "下载 APK", "在 GitHub 上查看"
    if r["apk"]:
        bar.append(f'<a href="{r["apk"]["browser_download_url"]}">{get}</a> '
                   f'<span>({r["apk"]["size"] / 1e6:.0f} MB)</span>')
    bar.append(f'<a href="{r["page"]}">{gh}</a>')
    return f"""<!doctype html>
<html lang="en">
<head>
<!--#head-->
<title>{html.escape(title)}</title>
<meta name="description" content="{html.escape(desc)}">
</head>
<body>
<!--#nav-->
<main class="page">
  <div class="wrap">
    <!--#crumbs-->
    <h1>iDroid {html.escape(v)}</h1>
    <p class="relbar">{"".join(f"<span>{b}</span>" for b in bar)}</p>
    <div class="notes">
{r["notes"][lang]}
    </div>
  </div>
</main>
<!--#footer-->
</body>
</html>
"""


def releases_index_source(rels):
    def items(lang):
        rows = []
        for r in rels:
            size = f' · {r["apk"]["size"] / 1e6:.0f} MB' if r["apk"] else ""
            only_en = " · 仅英文" if lang == "zh" and not r["notes"]["zh"] else ""
            rows.append(f'<li><a href="/releases/{r["version"]}/">iDroid {html.escape(r["version"])}</a>'
                        f'<span class="muted">{day(r["date"], lang)}{size}{only_en}</span></li>')
        return "\n".join(rows)
    return f"""<!doctype html>
<html lang="en">
<head>
<!--#head-->
<title><span class="en">iDroid releases: what's new in each version</span><span class="zh">iDroid 各版本更新说明</span></title>
<meta name="description" content="Every release of iDroid, newest first, with its notes: what is new, what was fixed and what is known not to work." data-zh-content="iDroid 的所有版本，从新到旧，每个版本都有更新说明：新功能、修复和已知问题。">
</head>
<body>
<!--#nav-->
<main class="page">
  <div class="wrap">
    <!--#crumbs-->
    <h1><span class="en">Releases</span><span class="zh">版本</span></h1>
    <p class="lede"><span class="en">Each version's notes, newest first. A new version installs over the one before and keeps the iOS system. Between releases, every change is built as a <a href="https://github.com/tiann/iDroid/releases/tag/beta">beta</a>, untested; Settings → About and updates offers it.</span><span class="zh">各版本的更新说明，从新到旧。新版本可以覆盖安装在旧版本上，iOS 系统会保留。两个版本之间，每次改动都会构建一个未经测试的<a href="https://github.com/tiann/iDroid/releases/tag/beta">测试版</a>，可以在 设置 → 关于与更新 中开启。</span></p>
    <ul class="relist en">
{items("en")}
    </ul>
    <ul class="relist zh">
{items("zh")}
    </ul>
  </div>
</main>
<!--#footer-->
</body>
</html>
"""


# ---------- the site ----------

def output(arg):
    """The output directory: a new or empty one, or one this script made (which it may clear)."""
    given = Path(arg)
    if given.is_symlink():
        fail(f"--out {given} is a symbolic link")
    out = given.resolve()
    if out == SRC or SRC in out.parents or out in SRC.parents:
        fail(f"--out {out} would overwrite the sources")
    if out.exists() and (not out.is_dir() or any(out.iterdir()) and not (out / MARK).is_file()):
        fail(f"--out {out} holds files this script did not make: give it a new or an empty directory")
    return out


def clear(out):
    if out.exists():
        shutil.rmtree(out)
    out.mkdir(parents=True)
    (out / MARK).write_text("Made by scripts/build-site.py, which clears this directory to build again.\n")


def main():
    ap = argparse.ArgumentParser(description="Makes idroid.run from site/.")
    ap.add_argument("--out", default=str(ROOT / "build" / "site"))
    ap.add_argument("--releases", help="read GitHub's releases from this file instead of its API")
    ap.add_argument("--save-releases", help="write GitHub's releases to this file")
    args = ap.parse_args()
    out = output(args.out)

    raw = json.loads(Path(args.releases).read_text()) if args.releases else fetch_releases()
    if args.save_releases:
        Path(args.save_releases).write_text(json.dumps(raw))
    rels = releases(raw)
    latest = rels[0]
    apk = latest["apk"]
    digest = apk.get("digest") or ""
    context = {
        "version": latest["version"],
        "release_date_en": day(latest["date"], "en"),
        "release_date_zh": day(latest["date"], "zh"),
        "release_url": latest["page"],
        "notes_path": f"/releases/{latest['version']}/",
        "apk_url": apk["browser_download_url"],
        "apk_name": apk["name"],
        "apk_mb": f"{apk['size'] / 1e6:.0f}",
        "apk_sha256": digest[7:] if digest.startswith("sha256:") else sha256_of(apk["browser_download_url"]),
    }

    for name in ("nav", "footer"):
        PARTIALS[name] = (SRC / "_partials" / f"{name}.html").read_text(encoding="utf-8")
    shared = [SRC / "_partials", SRC / "site.css", Path(__file__)]

    # The pages: (page, {lang: source}).
    pages = []
    for f in sorted(SRC.rglob("index.html"), key=lambda f: (len(f.parts), f)):  # the home page first
        rel = f.parent.relative_to(SRC)
        if any(p.startswith("_") for p in rel.parts):
            continue
        path = "/" if not rel.parts else "/" + "/".join(rel.parts) + "/"
        source = f.read_text(encoding="utf-8")
        crumbs = []
        if path != "/":
            h1 = re.search(r"<h1[^>]*>(.*?)</h1>", source, re.S).group(1)
            crumbs = [(HOME, "/"), ({lang: text_of(only(h1, lang)) for lang in LANGS}, path)]
        modified = git_date(f, *shared)
        if path == "/download/":
            modified = max(modified, latest["date"])
        pages.append(({"path": path, "langs": LANGS, "crumbs": crumbs, "modified": modified},
                      {lang: source for lang in LANGS}))
    index = releases_index_source(rels)
    pages.append(({"path": "/releases/", "langs": LANGS, "crumbs": [(HOME, "/"), (RELEASES, "/releases/")],
                   "modified": max(latest["date"], git_date(Path(__file__), *shared))},
                  {lang: index for lang in LANGS}))
    for r in rels:
        langs = tuple(lang for lang in LANGS if r["notes"][lang])
        name = {lang: f"iDroid {r['version']}" for lang in LANGS}
        pages.append(({"path": f"/releases/{r['version']}/", "langs": langs, "modified": r["date"],
                       "crumbs": [(HOME, "/"), (RELEASES, "/releases/"), (name, f"/releases/{r['version']}/")]},
                      {lang: release_source(r, lang) for lang in langs}))
    zh_paths = {page["path"] for page, _ in pages if "zh" in page["langs"]}

    clear(out)
    for f in sorted(SRC.rglob("*")):
        rel = f.relative_to(SRC)
        if f.is_dir() or any(p.startswith("_") for p in rel.parts) or f.name == "index.html":
            continue
        (out / rel).parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(f, out / rel)
    for page, sources in pages:
        for lang, source in sources.items():
            dest = out / ("." + page["path"] if lang == "en" else "./zh" + page["path"]) / "index.html"
            dest.parent.mkdir(parents=True, exist_ok=True)
            dest.write_text(render(source, lang, page, context, zh_paths), encoding="utf-8")

    sitemap = ['<?xml version="1.0" encoding="UTF-8"?>',
               '<urlset xmlns="http://www.sitemaps.org/schemas/sitemap/0.9" xmlns:xhtml="http://www.w3.org/1999/xhtml">']
    for page, _ in pages:
        for lang in page["langs"]:
            sitemap += ["  <url>", f"    <loc>{address(page['path'], lang)}</loc>"]
            if len(page["langs"]) > 1:
                sitemap += [f'    <xhtml:link rel="alternate" hreflang="{HTML_LANG[l]}" href="{address(page["path"], l)}"/>'
                            for l in page["langs"]]
                sitemap.append(f'    <xhtml:link rel="alternate" hreflang="x-default" href="{address(page["path"], "en")}"/>')
            sitemap += [f"    <lastmod>{page['modified']}</lastmod>", "  </url>"]
    sitemap.append("</urlset>")
    (out / "sitemap.xml").write_text("\n".join(sitemap) + "\n", encoding="utf-8")

    check(out)
    print(f"build-site: {sum(len(p['langs']) for p, _ in pages)} pages of {len(pages)}, latest release "
          f"{latest['version']}, into {out}")


def check(out):
    """Every page: one language, no marker or value left, JSON-LD that parses, links that are there."""
    bad = []
    for f in sorted(out.rglob("*.html")):
        t = f.read_text(encoding="utf-8")
        where = "/" + str(f.relative_to(out))
        lang = re.search(r'<html lang="[^"]*" data-lang="(\w+)"', t).group(1)
        for left in ("{{", "<!--#"):
            if left in t:
                bad.append(f"{where}: {left!r} left")
        body = re.sub(r"<(script|style)\b.*?</\1>", "", t, flags=re.S | re.I)
        if re.search(r'class="(?:[^"]* )?' + OTHER[lang] + r'(?: [^"]*)?"', body):
            bad.append(f"{where}: an element of the other language")
        for ld in re.findall(r'<script type="application/ld\+json">(.*?)</script>', t, re.S):
            try:
                json.loads(ld)
            except ValueError as e:
                bad.append(f"{where}: JSON-LD: {e}")
        for image in re.findall(r'<meta (?:property|name)="(?:og|twitter):image" content="' + re.escape(BASE) + r'(/[^"]*)"', t):
            if not (out / image.lstrip("/")).is_file():
                bad.append(f"{where}: its picture {image} is not on the site")
        for link in re.findall(r'(?:href|src)="(/[^"#?]*)', body):
            target = out / link.lstrip("/")
            if not (target / "index.html" if link.endswith("/") else target).is_file():
                bad.append(f"{where}: {link} is not on the site")
    if bad:
        fail("\n  " + "\n  ".join(bad))


if __name__ == "__main__":
    main()
