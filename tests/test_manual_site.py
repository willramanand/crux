"""Smoke test for scripts/build_manual.py (manual.md "Site build"): the real manual builds to a temp dir, every
chapter page exists, no chapter link dangles; a dangling link / raw HTML in a chapter is a build error.
Usage: test_manual_site.py [unittest args]"""
from pathlib import Path
import json
import re
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import build_manual  # noqa: E402

DOCS = ROOT / "docs" / "manual"


class SiteTests(unittest.TestCase):
    def test_every_chapter_page_exists_and_links_resolve(self):
        with tempfile.TemporaryDirectory() as raw:
            out = Path(raw)
            written = build_manual.build(DOCS, out)
            chapters = sorted(p.name[:-3] + ".html" for p in DOCS.glob("[0-9][0-9]-*.md"))
            self.assertGreaterEqual(len(chapters), 13)
            for page in ["index.html", *chapters]:
                self.assertIn(page, written)
                self.assertTrue((out / page).is_file(), page)
            for page in written:
                text = (out / page).read_text(encoding="utf-8")
                for href in re.findall(r'href="([^"#]+\.html)(?:#[^"]*)?"', text):
                    self.assertTrue((out / href).is_file(), f"{page}: dangling link {href}")
                self.assertNotIn("http://", text.replace("http://www.w3.org", ""))
                self.assertNotRegex(text, r"<(script|link)\b|src=|@import")
                # an unconverted `[label](target)` shows up as literal `](` outside code
                prose = re.sub(r"<pre>.*?</pre>|<code[^>]*>.*?</code>", "", text, flags=re.S)
                self.assertNotIn("](", prose, f"{page}: unconverted markdown link")
            lang, compiler = build_manual.versions()
            index = (out / "index.html").read_text(encoding="utf-8")
            self.assertIn(f"Crux {lang}, cruxc {compiler}", index)

    def build_one(self, text: str):
        with tempfile.TemporaryDirectory() as raw:
            docs = Path(raw) / "docs"
            docs.mkdir()
            (docs / "README.md").write_text("# Index\n\n[one](01-one.md)\n", encoding="utf-8", newline="\n")
            (docs / "01-one.md").write_text(text, encoding="utf-8", newline="\n")
            return build_manual.build(docs, Path(raw) / "out")

    def test_dangling_chapter_link_is_an_error(self):
        with self.assertRaisesRegex(build_manual.BuildError, "01-one.md:3: dangling chapter link"):
            self.build_one("# One\n\nsee [two](02-two.md)\n")

    def test_raw_html_and_unknown_markdown_are_errors(self):
        with self.assertRaisesRegex(build_manual.BuildError, "raw HTML"):
            self.build_one("# One\n\ntext <div>x</div>\n")
        with self.assertRaisesRegex(build_manual.BuildError, "images"):
            self.build_one("# One\n\n![a](b.png)\n")

    def test_link_label_with_inline_code(self):
        with tempfile.TemporaryDirectory() as raw:
            docs = Path(raw) / "docs"
            docs.mkdir()
            (docs / "README.md").write_text("# Index\n\n| a |\n|---|\n| [Tool: `cruxc`, x](01-one.md) |\n",
                                            encoding="utf-8", newline="\n")
            (docs / "01-one.md").write_text("# One\n\nsee [the `a[0]` rule](01-one.md#x) and `[no](link.md)`\n",
                                            encoding="utf-8", newline="\n")
            build_manual.build(docs, Path(raw) / "out")
            index = (Path(raw) / "out" / "index.html").read_text(encoding="utf-8")
            one = (Path(raw) / "out" / "01-one.html").read_text(encoding="utf-8")
        self.assertIn('<a href="01-one.html">Tool: <code>cruxc</code>, x</a>', index)
        self.assertIn('<a href="01-one.html#x">the <code>a[0]</code> rule</a>', one)
        self.assertIn("<code>[no](link.md)</code>", one)

    def test_emphasis_spans_code_and_links(self):
        with tempfile.TemporaryDirectory() as raw:
            docs = Path(raw) / "docs"
            docs.mkdir()
            (docs / "README.md").write_text("# Index\n", encoding="utf-8", newline="\n")
            (docs / "01-one.md").write_text("# One\n\n**see [x](01-one.md)** and *a `b` c*\n",
                                            encoding="utf-8", newline="\n")
            build_manual.build(docs, Path(raw) / "out")
            one = (Path(raw) / "out" / "01-one.html").read_text(encoding="utf-8")
        self.assertIn('<strong>see <a href="01-one.html">x</a></strong>', one)
        self.assertIn("<em>a <code>b</code> c</em>", one)

    def test_emphasis_in_link_label_spans_code(self):
        with tempfile.TemporaryDirectory() as raw:
            docs = Path(raw) / "docs"
            docs.mkdir()
            (docs / "README.md").write_text("# Index\n", encoding="utf-8", newline="\n")
            (docs / "01-one.md").write_text("# One\n\nsee [*a `b` c*](01-one.md) and [**x `y`**](01-one.md)\n",
                                            encoding="utf-8", newline="\n")
            build_manual.build(docs, Path(raw) / "out")
            one = (Path(raw) / "out" / "01-one.html").read_text(encoding="utf-8")
        self.assertIn('<a href="01-one.html"><em>a <code>b</code> c</em></a>', one)
        self.assertIn('<a href="01-one.html"><strong>x <code>y</code></strong></a>', one)

    def test_code_is_escaped(self):
        with tempfile.TemporaryDirectory() as raw:
            docs = Path(raw) / "docs"
            docs.mkdir()
            (docs / "README.md").write_text("# Index\n", encoding="utf-8", newline="\n")
            (docs / "01-one.md").write_text("# One\n\n```crux expect-error=E0102\nlet a: Slice<i32> = 1 < 2;\n```\n",
                                            encoding="utf-8", newline="\n")
            build_manual.build(docs, Path(raw) / "out")
            text = (Path(raw) / "out" / "01-one.html").read_text(encoding="utf-8")
        self.assertIn("Slice&lt;i32&gt; = 1 &lt; 2;", text)
        self.assertIn("error E0102", text)

    def test_shared_markdown_vectors(self):
        # crux-doc.md step 5 (D307): src/doc/markdown.cpp (ctest doc-markdown) runs the same file.
        data = json.loads((ROOT / "tests" / "doc" / "markdown_cases.json").read_text(encoding="utf-8"))
        known = set(data["known"])
        self.assertGreaterEqual(len(data["cases"]), 40)
        for case in data["cases"]:
            with self.subTest(case["name"]):
                converter = build_manual.Converter("case", case["markdown"], known, require_title=False)
                if "error" in case:
                    with self.assertRaises(build_manual.BuildError) as raised:
                        converter.convert()
                    self.assertEqual(str(raised.exception), "case:" + case["error"])
                else:
                    self.assertEqual(converter.convert(), case["html"])


if __name__ == "__main__":
    unittest.main()
