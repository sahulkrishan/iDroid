# SPDX-License-Identifier: GPL-3.0-or-later

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


CHECKER = Path(__file__).resolve().parents[2] / "scripts" / "check-translations.py"


class TranslationTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.res = Path(tmp.name) / "res"
        self.write("values/strings.xml", """
            <string name="file_name">%s</string>
            <string name="brand_name" translatable="false">iDroid</string>
            <string name="copy_status"><b>%1$s</b> at %2$d%%</string>
        """)
        self.write("values/other.xml", """
            <string name="opacity">%1$d%%</string>
            <string-array name="levels"><item>%s</item><item>%1$d</item></string-array>
        """)

    def write(self, path, body):
        file = self.res / path
        file.parent.mkdir(parents=True, exist_ok=True)
        file.write_text(f"<resources>{body}</resources>", encoding="utf-8")

    def check(self, *args, error=None):
        result = subprocess.run([sys.executable, CHECKER, "--res", self.res, *args],
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        if error is None:
            self.assertEqual(result.returncode, 0, result.stdout)
        else:
            self.assertNotEqual(result.returncode, 0, result.stdout)
            self.assertIn(error, result.stdout)
        return result.stdout

    def test_partial_translation(self):
        self.write("values-v31/platform.xml", '<string name="platform_only">API 31</string>')
        self.write("values-es/menu.xml", """
            <string name="file_name">%1$s</string>
            <string name="copy_status">%2$d%% de %1$s</string>
            <string-array name="levels"><item>%1$s</item><item>%1$d</item></string-array>
        """)
        self.check()
        missing = self.check("--missing", "values-es")
        self.assertIn("opacity", missing)
        for name in ("brand_name", "platform_only", "copy_status", "levels", "file_name"):
            self.assertNotIn(name, missing)

    def test_new_language(self):
        missing = self.check("--missing", "values-es")
        for name in ("file_name", "copy_status", "opacity", "levels"):
            self.assertIn(name, missing)
        self.assertNotIn("brand_name", missing)

    def test_require_complete(self):
        self.write("values-pt-rBR/menu.xml", '<string name="file_name">%s</string>')
        self.check()
        self.check("--require-complete", "values-pt-rBR", error="copy_status")
        self.check("--require-complete", "values-es", error="file_name")
        self.write("values-pt-rBR/menu.xml", """
            <string name="file_name">%s</string>
            <string name="copy_status">%1$s %2$d%%</string>
            <string name="opacity">%1$d%%</string>
            <string-array name="levels"><item>%s</item><item>%d</item></string-array>
        """)
        self.check("--require-complete", "values-pt-rBR")

    def test_unknown_and_duplicate(self):
        self.write("values-b+zh+Hant/menu.xml", '<string name="unknown_key">A</string>')
        self.check(error="unknown_key")
        self.write("values-b+zh+Hant/menu.xml", '<string name="opacity">%1$d%%</string>')
        self.write("values-b+zh+Hant/other.xml", '<string name="opacity">%1$d%%</string>')
        self.check(error="opacity")

    def test_wrong_arguments(self):
        for text in ("%3$s %2$d%%", "%1$d %2$d%%", "%2$d%%", "%1$s %2$d%", "%1$s %2$q",
                     "%1$s %2$.2d%%", "%1$#s %2$d%%"):
            with self.subTest(text=text):
                self.write("values-es/menu.xml", f'<string name="copy_status">{text}</string>')
                self.check(error="copy_status")

    def test_plain_text_and_empty_translation(self):
        self.write("values/battery.xml", '<string name="battery">100% charged</string>')
        self.write("values-es/battery.xml", '<string name="battery">100% de carga</string>')
        self.check()
        self.write("values-es/battery.xml", '<string name="battery"> </string>')
        self.check(error="battery")

    def write_plurals(self, folder, *forms):
        items = "".join(f'<item quantity="{q}">{text}</item>' for q, text in forms)
        self.write(f"{folder}/files.xml", f'<plurals name="files">{items}</plurals>')

    def test_plural_quantities_are_locale_specific(self):
        self.write_plurals("values", ("one", "One file"), ("other", "%1$d files from %2$s"))
        self.write_plurals("values-ja", ("other", "%2$s: %1$d"))
        self.write_plurals("values-ru", ("few", "%2$s: %1$d"), ("other", "%1$d %2$s"),
                           ("one", "Один файл"))
        self.check()
        self.assertIn("files.xml: files", self.check("--require-complete", "values-es",
                                                    error="missing resources"))

    def test_russian_one_can_display_the_count(self):
        self.write_plurals("values", ("one", "One file"), ("other", "%1$d files"))
        # Russian uses "one" for 21 and 31 too; spelling out "one" would be wrong.
        self.write_plurals("values-ru", ("one", "%1$d файл"), ("few", "%1$d файла"),
                           ("many", "%1$d файлов"), ("other", "%1$d файла"))
        self.check()

    def test_plural_arguments_can_come_from_any_source_form(self):
        self.write_plurals("values", ("one", "One file from %2$s"), ("other", "%1$d files"))
        self.write_plurals("values-ja", ("other", "%2$s: %1$d"))
        self.check()

    def test_invalid_plural_arguments(self):
        self.write_plurals("values", ("one", "One file"), ("other", "%d files"))
        for quantity, text in (("one", "%1$s"), ("other", "%s"), ("few", "%2$d"),
                               ("other", "%1$q")):
            with self.subTest(quantity=quantity, text=text):
                forms = [] if quantity == "other" else [("other", "%d")]
                self.write_plurals("values-ru", *forms, (quantity, text))
                self.check(error="files")

    def test_formatted_plural_rejects_unrecognized_percent_sequences(self):
        self.write_plurals("values", ("one", "One file"), ("other", "%d files"))
        for text in ("%q files", "100%"):
            with self.subTest(text=text):
                self.write_plurals("values-ru", ("one", text), ("other", "%d"))
                self.check(error="files: one: unsupported format")

    def test_plural_without_arguments_and_escaped_percent(self):
        self.write_plurals("values", ("other", "100% ready"))
        self.write_plurals("values-es", ("other", "100% listo"))
        self.check()
        self.write_plurals("values", ("other", "%d files"))
        self.write_plurals("values-es", ("one", "Un archivo"), ("other", "100%% listo%n"))
        self.check()

    def test_invalid_plural_structure(self):
        for forms, message in [([("one", "One")], "missing plural quantity: other"),
                               ([("other", "x"), ("other", "y")], "duplicate plural quantity"),
                               ([("three", "x"), ("other", "y")], "invalid plural quantity")]:
            with self.subTest(forms=forms):
                self.write_plurals("values", *forms)
                self.check(error=message)

    def test_wrong_array_length_or_item(self):
        for items in ("<item>%s</item>", "<item>%1$d</item><item>%s</item>"):
            with self.subTest(items=items):
                self.write("values-es/menu.xml", f'<string-array name="levels">{items}</string-array>')
                self.check(error="levels")


if __name__ == "__main__":
    unittest.main()
