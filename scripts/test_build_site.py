# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests of scripts/build-site.py: a page's languages, and the release notes' halves."""

from __future__ import annotations

import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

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

    def test_only_ignores_raw_text_inside_removed_elements(self):
        en = '<p class="en">Guide</p>'
        for raw in ("script", "style"):
            for literal in ("<div>", "</div>"):
                with self.subTest(raw=raw, literal=literal):
                    zh = f'<div class="zh"><div><{raw}>/* {literal} */</{raw}></div>中文</div>'
                    self.assertEqual(site.only(zh + en, "en"), en)
                    self.assertEqual(site.only(zh + en, "zh"), zh)

    def test_only_ignores_longer_raw_end_names(self):
        src = ('<div class="en"><style>p::after { content: "</style-guide> </div>"; }</STYLE ></div>'
               '<p class="zh">指南</p>')
        self.assertEqual(site.only(src, "zh"), '<p class="zh">指南</p>')

    def test_only_reads_class_lists(self):
        src = '<ul class="relist zh"><li>x</li></ul><ul class="relist en"><li>y</li></ul>'
        self.assertEqual(site.only(src, "en"), '<ul class="relist en"><li>y</li></ul>')

    def test_only_reads_single_quoted_class_attributes(self):
        src = "<span class='zh'>中文</span><span class='en'>Hi</span>"
        self.assertEqual(site.only(src, "en"), "<span class='en'>Hi</span>")
        self.assertEqual(site.only(src, "zh"), "<span class='zh'>中文</span>")

    def test_only_does_not_match_class_inside_other_attribute_names(self):
        src = '<div data-class="zh">keep</div><div data-zh-class="zh" class="en">also keep</div>'
        self.assertEqual(site.only(src, "en"), src)

    def test_chinese_attributes(self):
        src = '<a href="https://a/" data-zh-href="https://a/zh/">x</a>'
        self.assertEqual(site.zh_attributes(src, "en"), '<a href="https://a/">x</a>')
        self.assertEqual(site.zh_attributes(src, "zh"), '<a href="https://a/zh/">x</a>')

    def test_chinese_links_only_to_chinese_pages(self):
        src = ('<a href="/devices/#gpu">a</a><a href="/releases/0.6/">b</a><a href="https://idroid.run/">c</a>'
               '<a href="/devices/?tab=gpu#gpu">d</a>')
        out = site.own_links(src, "zh", {"/", "/devices/"})
        self.assertEqual(out, '<a href="/zh/devices/#gpu">a</a><a href="/releases/0.6/">b</a>'
                              '<a href="https://idroid.run/">c</a>'
                              '<a href="/zh/devices/?tab=gpu#gpu">d</a>')
        self.assertEqual(site.own_links(src, "en", {"/", "/devices/"}), src)


class Translations(unittest.TestCase):
    TEXT = """# a note
en: Hello, <b>phone</b>
ru: Привет, <b>телефон</b>

en: A picture
ru: Картинка
en: Menu
ru: Меню
"""

    def test_elements_and_attributes_are_translated(self):
        catalog = site.Catalog("ru", self.TEXT)
        src = ('<p class="x"><span class="en">Hello,\n  <b>phone</b></span><span class="zh">你好</span></p>'
               '<img class="shot en" src="/en.webp" alt="A picture"><img class="shot zh" src="/zh.webp" alt="图">'
               '<a href="https://a/" data-zh-href="https://a/zh/" title="Menu" data-zh-title="菜单">iOS</a>')
        self.assertEqual(site.translated(src, catalog),
                         '<p class="x"><span class="ru">Привет, <b>телефон</b></span></p>'
                         '<img class="shot ru" src="/en.webp" alt="Картинка">'
                         '<a href="https://a/" title="Меню">iOS</a>')
        self.assertEqual((catalog.missing, catalog.table.keys() - catalog.used), ({}, set()))

    def test_text_without_a_translation_stays_english_and_is_named(self):
        catalog = site.Catalog("ru", self.TEXT)
        src = '<p class="en">New <i>text</i></p><img src="/a.png" alt="Not marked">'
        self.assertEqual(site.translated(src, catalog),
                         '<p class="ru">New <i>text</i></p><img src="/a.png" alt="Not marked">')
        self.assertEqual(list(catalog.missing), ["New <i>text</i>"])

    def test_scripts_are_left_alone(self):
        src = '<script>x = \'<p class="en">Menu</p>\';</script>'
        self.assertEqual(site.translated(src, site.Catalog("ru", self.TEXT)), src)

    def test_a_broken_file_is_refused(self):
        for text, why in (("en: <b>A</b>\nru: Б\n", "not the tags"),
                          ('en: <a href="/a/">A</a>\nru: <a href="/b/">Б</a>\n', "not the tags"),
                          ("en: A\nen: B\nru: Б\n", "not an"),
                          ("ru: Б\n", "not an"),
                          ("en: A\n", "no translation of"),
                          ("en: A\nru: Б\nen: A\nru: В\n", "a second translation")):
            with self.subTest(text=text), self.assertRaisesRegex(SystemExit, why):
                site.Catalog("ru", text)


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

    def test_refuses_releases_inside_output(self):
        with tempfile.TemporaryDirectory() as d:
            out = Path(d) / "site"
            site.clear(out)
            cache = out / "releases.json"
            cache.write_text("[]")
            link = Path(d) / "cache.json"
            link.symlink_to(cache)
            with patch.object(sys, "argv", ["build-site.py", "--out", str(out), "--releases", str(link)]):
                with self.assertRaisesRegex(SystemExit, "--releases .*outside --out"):
                    site.main()
            self.assertTrue(cache.exists())

    def test_refuses_save_releases_inside_output(self):
        with tempfile.TemporaryDirectory() as d:
            cache = Path(d) / "releases.json"
            with patch.object(site, "fetch_releases", return_value=[]), patch.object(
                sys, "argv", ["build-site.py", "--out", d, "--save-releases", str(cache)]
            ):
                with self.assertRaisesRegex(SystemExit, "--save-releases .*outside --out"):
                    site.main()
            self.assertFalse(cache.exists())


class Check(unittest.TestCase):
    ADS = ('<script async src="https://pagead2.googlesyndication.com/pagead/js/adsbygoogle.js'
           f'?client=ca-{site.ADSENSE}" crossorigin="anonymous"></script>')

    def page(self, out, body, head=None):
        (out / "index.html").write_text(
            '<!doctype html><html lang="en" data-lang="en"><head><title>T</title>'
            f'{self.ADS if head is None else head}</head><body>{body}</body></html>', encoding="utf-8")

    def sellers(self, out, account):
        (out / "ads.txt").write_text(f"google.com, {account}, DIRECT, f08c47fec0942fa0\n")

    def test_check_ignores_data_class_and_reads_single_quotes(self):
        with tempfile.TemporaryDirectory() as d:
            out = Path(d)
            self.sellers(out, site.ADSENSE)
            self.page(out, '<div data-class="zh">keep</div>')
            site.check(out)
            self.page(out, "<span class='zh'>中文</span>")
            with self.assertRaises(SystemExit):
                site.check(out)

    def test_a_page_without_the_ad_script_is_refused(self):
        with tempfile.TemporaryDirectory() as d:
            out = Path(d)
            self.sellers(out, site.ADSENSE)
            self.page(out, "<p>text</p>", head="")
            with self.assertRaisesRegex(SystemExit, "/index.html: no AdSense script"):
                site.check(out)

    def test_an_account_that_ads_txt_does_not_list_is_refused(self):
        with tempfile.TemporaryDirectory() as d:
            out = Path(d)
            self.page(out, "<p>text</p>")
            with self.assertRaisesRegex(SystemExit, "/ads.txt: .* is not a seller"):
                site.check(out)
            self.sellers(out, "pub-0000000000000000")
            with self.assertRaisesRegex(SystemExit, "/ads.txt: .* is not a seller"):
                site.check(out)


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


class SiteBuild(unittest.TestCase):
    def test_fallback_digest_requires_the_full_apk(self):
        apk = {"name": "iDroid.apk", "size": 4, "browser_download_url": "https://example.org/iDroid.apk"}
        releases = [{"tag_name": "v1", "published_at": "2026-12-19T10:00:00Z",
                     "html_url": "https://example.org/v1", "assets": [apk]}]
        with tempfile.TemporaryDirectory() as d, patch.object(site, "fetch_releases", return_value=releases), \
                patch.object(sys, "argv", ["build-site.py", "--out", d]), \
                patch.object(site, "git_date", return_value="2026-12-19"):
            with patch.object(site.urllib.request, "urlopen", return_value=io.BytesIO(b"abc")):
                with self.assertRaisesRegex(SystemExit, "expected 4 bytes, got 3"):
                    site.main()
            with patch.object(site.urllib.request, "urlopen", return_value=io.BytesIO(b"abcd")):
                site.main()
            download = (Path(d) / "download/index.html").read_text(encoding="utf-8")
            self.assertIn(hashlib.sha256(b"abcd").hexdigest(), download)

    def test_newest_release_without_an_apk_offers_the_newest_one_with(self):
        release_url = "https://github.com/tiann/iDroid/releases"
        apk_url = f"{release_url}/download/v0.10/iDroid.apk"
        releases = [
            {"tag_name": "v0.11", "published_at": "2026-12-19T10:00:00Z",
             "html_url": f"{release_url}/tag/v0.11",
             "body_html": "<p>Notes for 0.11</p><hr><p>0.11 的更新说明，适用于安卓</p>", "assets": []},
            {"tag_name": "v0.10", "published_at": "2026-12-17T10:00:00Z",
             "html_url": f"{release_url}/tag/v0.10",
             "body_html": "<p>Notes for 0.10</p><hr><p>0.10 的更新说明，适用于安卓</p>",
             "assets": [{"name": "iDroid.apk", "browser_download_url": apk_url,
                         "size": 125_000_000, "digest": "sha256:" + "a" * 64}]},
        ]
        with tempfile.TemporaryDirectory() as d:
            fixture = Path(d) / "releases.json"
            fixture.write_text(json.dumps(releases, ensure_ascii=False), encoding="utf-8-sig")
            out = Path(d) / "site"
            with patch.object(site, "git_date", return_value="2026-12-17"), patch.object(
                sys, "argv", ["build-site.py", "--releases", str(fixture), "--out", str(out)]
            ):
                site.main()

            zh_notes = (out / "zh/releases/0.11/index.html").read_text(encoding="utf-8")
            self.assertIn("0.11 的更新说明，适用于安卓", zh_notes)
            download = (out / "download/index.html").read_text(encoding="utf-8")
            self.assertIn(f'href="{apk_url}"', download)
            self.assertIn("iDroid 0.10", download)
            self.assertNotIn("0.11", download)
            index = (out / "releases/index.html").read_text(encoding="utf-8")
            for version in ("0.11", "0.10"):
                self.assertIn(f'href="/releases/{version}/"', index)
            notes = (out / "releases/0.11/index.html").read_text(encoding="utf-8")
            self.assertIn("Notes for 0.11", notes)
            self.russian(out, apk_url)
            self.assertNotIn(apk_url, notes)

    def russian(self, out, apk_url):
        page = (out / "ru/download/index.html").read_text(encoding="utf-8")
        for part in ('<html lang="ru" data-lang="ru">', "<title>Скачать iDroid ", f'href="{apk_url}"',
                     "17 декабря 2026 г.", '<link rel="canonical" href="https://idroid.run/ru/download/">',
                     # Its own pages where there are Russian ones, else the English ones.
                     'class="brand" href="/ru/"', 'href="/devices/"', 'href="/releases/0.10/"'):
            self.assertIn(part, page)
        for path in ("download", "zh/download", "ru/download"):
            page = (out / path / "index.html").read_text(encoding="utf-8")
            for tag, address in (("en", "/"), ("zh-Hans", "/zh/"), ("ru", "/ru/"), ("x-default", "/")):
                self.assertIn(f'hreflang="{tag}" href="https://idroid.run{address}download/">', page, path)
        # A page that Russian does not have: no hreflang of it, and the menu leads to its home page.
        page = (out / "devices/index.html").read_text(encoding="utf-8")
        self.assertNotIn('hreflang="ru" href="https://', page)
        self.assertIn('<a href="/ru/" hreflang="ru" lang="ru" data-lang-to="ru">Русский</a>', page)
        self.assertFalse((out / "ru/devices").exists())

    def test_no_release_with_an_apk_is_refused(self):
        with self.assertRaises(SystemExit):
            site.releases([{"tag_name": "v0.11", "published_at": "2026-12-19T10:00:00Z",
                            "html_url": "https://github.com/tiann/iDroid/releases/tag/v0.11",
                            "body_html": "<p>Notes</p>", "assets": []}])

    def test_release_without_notes_keeps_its_page(self):
        release_url = "https://github.com/tiann/iDroid/releases"
        apk_url = f"{release_url}/download/v0.10/iDroid.apk"
        releases = [
            {"tag_name": "v0.10", "published_at": "2026-12-17T10:00:00Z",
             "html_url": f"{release_url}/tag/v0.10", "body_html": None,
             "assets": [{"name": "iDroid.apk", "browser_download_url": apk_url,
                         "size": 125_000_000, "digest": "sha256:" + "a" * 64}]},
            {"tag_name": "v0.9", "published_at": "2026-11-17T10:00:00Z",
             "html_url": f"{release_url}/tag/v0.9",
             "body_html": "<p>Faster startup</p><hr><p>启动速度更快</p>"},
        ]
        with tempfile.TemporaryDirectory() as d:
            fixture = Path(d) / "releases.json"
            fixture.write_text(json.dumps(releases), encoding="utf-8")
            out = Path(d) / "site"
            with patch.object(site, "git_date", return_value="2026-12-17"), patch.object(
                sys, "argv", ["build-site.py", "--releases", str(fixture), "--out", str(out)]
            ):
                site.main()

            page = (out / "releases/0.10/index.html").read_text(encoding="utf-8")
            self.assertIn(f'href="{apk_url}"', page)
            self.assertIn(f'href="{release_url}/tag/v0.10"', page)
            self.assertFalse((out / "zh/releases/0.10/index.html").exists())
            for path in ("download", "releases", "zh/download", "zh/releases"):
                page = (out / path / "index.html").read_text(encoding="utf-8")
                self.assertIn('href="/releases/0.10/"', page, path)
            chinese = (out / "zh/releases/0.9/index.html").read_text(encoding="utf-8")
            self.assertIn("启动速度更快", chinese)


if __name__ == "__main__":
    unittest.main()
