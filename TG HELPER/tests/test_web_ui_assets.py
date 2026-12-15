# -*- coding: utf-8 -*-
"""Guards the split Web UI assets: no inline CSS/JS regression."""
import os
import re
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WEB = os.path.join(ROOT, "web_ui")


class WebUIAssetsTest(unittest.TestCase):
    def test_index_uses_external_assets(self):
        html = open(os.path.join(WEB, "index.html"), encoding="utf-8").read()
        self.assertNotIn("<style", html.lower())
        self.assertIn("app.css", html)
        self.assertIn("app.js", html)
        self.assertTrue(os.path.getsize(os.path.join(WEB, "app.css")) > 1000)
        self.assertTrue(os.path.getsize(os.path.join(WEB, "app.js")) > 1000)
        # every script tag must point to a file, never carry an inline body
        for tag in re.findall(r"<script\b[^>]*>", html, flags=re.I):
            self.assertIn("src=", tag.lower())
        self.assertIn("init();", open(os.path.join(WEB, "app.js"), encoding="utf-8").read())

    def test_tghome_uses_external_assets(self):
        html = open(os.path.join(WEB, "tghome.html"), encoding="utf-8").read()
        self.assertNotIn("<style", html.lower())
        self.assertIn("tghome.css", html)
        self.assertIn("tghome.js", html)
        self.assertTrue(os.path.getsize(os.path.join(WEB, "tghome.css")) > 500)
        self.assertTrue(os.path.getsize(os.path.join(WEB, "tghome.js")) > 500)
        for tag in re.findall(r"<script\b[^>]*>", html, flags=re.I):
            self.assertIn("src=", tag.lower())


if __name__ == "__main__":
    unittest.main()
