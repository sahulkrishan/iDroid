# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests of scripts/build-site.py: a page's languages, and the release notes' halves."""

from __future__ import annotations

import importlib.util
import os
from pathlib import Path
import tempfile
import unittest

spec = importlib.util.spec_from_file_location("build_site", Path(__file__).resolve().parent / "build-site.py")
site = importlib.util.module_from_spec(spec)
spec.loader.exec_module(site)


class Languages(unittest.TestCase):
    def test_only_keeps_one_language(self):
        src = '<p><span class="en">Hi <b>there</b></span><span class="zh">你好</span></p>'
        self.assertEqual(site.only(src, "en"), '<p><span class="en">Hi <b>there</b></span></p>')
        self.assertEqual(site.only(src, "zh"), '<p><span class="zh">你好</span></p>')

    def test_only_counts_nested_elements_of_the_same_name(self):
        src = '<div class="zh"><div>a</div><div>b</div></div><div class="en">c</div>'
        self.assertEqual(site.only(src, "en"), '<div class="en">c</div>')

    def test_only_removes_void_elements_and_leaves_scripts_alone(self):
        src = '<img class="zh" src="/a.png"><script>if (a<b) x("<span class=zh>")</script><br>'
        self.assertEqual(site.only(src, "en"), '<script>if (a<b) x("<span class=zh>")</script><br>')

    def test_only_reads_class_lists(self):
        src = '<ul class="relist zh"><li>x</li></ul><ul class="relist en"><li>y</li></ul>'
        self.assertEqual(site.only(src, "en"), '<ul class="relist en"><li>y</li></ul>')

    def test_chinese_attributes(self):
        src = '<a href="https://a/" data-zh-href="https://a/zh/">x</a>'
        self.assertEqual(site.zh_attributes(src, "en"), '<a href="https://a/">x</a>')
        self.assertEqual(site.zh_attributes(src, "zh"), '<a href="https://a/zh/">x</a>')

    def test_chinese_links_only_to_chinese_pages(self):
        src = '<a href="/devices/#gpu">a</a><a href="/releases/0.6/">b</a><a href="https://idroid.run/">c</a>'
        out = site.zh_links(src, {"/", "/devices/"})
        self.assertEqual(out, '<a href="/zh/devices/#gpu">a</a><a href="/releases/0.6/">b</a>'
                              '<a href="https://idroid.run/">c</a>')


class Output(unittest.TestCase):
    def test_refuses_a_directory_it_did_not_make(self):
        with tempfile.TemporaryDirectory() as d:
            key = Path(d) / "debug.keystore"
            key.write_text("key")
            with self.assertRaises(SystemExit):
                site.output(d)
            self.assertTrue(key.exists())

    def test_refuses_a_symbolic_link(self):
        with tempfile.TemporaryDirectory() as d:
            os.symlink(d, Path(d) / "link")
            with self.assertRaises(SystemExit):
                site.output(str(Path(d) / "link"))

    def test_clears_what_it_made(self):
        with tempfile.TemporaryDirectory() as d:
            out = Path(d) / "site"
            site.clear(site.output(str(out)))
            (out / "old.html").write_text("old")
            site.clear(site.output(str(out)))
            self.assertFalse((out / "old.html").exists())

    def test_refuses_the_sources(self):
        with self.assertRaises(SystemExit):
            site.output(str(site.SRC / "devices"))


class Notes(unittest.TestCase):
    def test_halves_at_the_rule_before_the_chinese(self):
        en, zh = site.halves("<p>New things for Android</p><hr><p>新功能和修复，适用于安卓手机 iOS</p>")
        self.assertEqual(en, "<p>New things for Android</p>")
        self.assertEqual(zh, "<p>新功能和修复，适用于安卓手机 iOS</p>")

    def test_a_rule_inside_the_english_stays_there(self):
        en, zh = site.halves("<p>One</p><hr><p>Two, thanks to 张三</p><hr><p>新功能和修复说明</p>")
        self.assertEqual(en, "<p>One</p><hr><p>Two, thanks to 张三</p>")
        self.assertEqual(zh, "<p>新功能和修复说明</p>")

    def test_notes_in_english_alone(self):
        self.assertEqual(site.halves("<p>Only English</p>"), ("<p>Only English</p>", None))


if __name__ == "__main__":
    unittest.main()
