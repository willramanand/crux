"""ctest doc-site (docs/architecture/crux-doc.md step 6): `cruxc doc --format html --out DIR`.

Golden-free structural checks: every expected page exists, every page parses, every relative
href names an existing page and an existing `id` anchor in it, `{@link}` / signatures / source
links land on the right targets, badges render.

usage: test_doc_site.py CRUXC WORKDIR
"""

import html.parser
import json
import re
import shutil
import subprocess
import sys
import unittest
from pathlib import Path
from urllib.parse import urldefrag

ROOT = Path(__file__).resolve().parents[1]
COMPILER = Path(sys.argv[1]).resolve()
WORK = Path(sys.argv[2]).resolve()
sys.argv[1:] = sys.argv[3:]


class Page(html.parser.HTMLParser):
    def __init__(self):
        super().__init__()
        self.ids: set[str] = set()
        self.hrefs: list[str] = []
        self.stack: list[str] = []
        self.void = {"meta", "br", "hr", "img", "input", "link"}

    def handle_starttag(self, tag, attrs):
        values = dict(attrs)
        if "id" in values:
            assert values["id"] not in self.ids, f"duplicate id {values['id']}"
            self.ids.add(values["id"])
        if tag == "a" and "href" in values:
            self.hrefs.append(values["href"])
        if tag not in self.void:
            self.stack.append(tag)

    def handle_endtag(self, tag):
        assert self.stack and self.stack[-1] == tag, f"</{tag}> closes {self.stack[-1:]}"
        self.stack.pop()


def build_site(source: Path, out: Path) -> dict[str, tuple[Page, str]]:
    shutil.rmtree(out, ignore_errors=True)
    result = subprocess.run([COMPILER, "doc", source, "--format", "html", "--out", out],
                            capture_output=True, text=True)
    assert result.returncode == 0, result.stderr
    assert result.stdout == ""
    pages = {}
    for path in sorted(out.rglob("*.html")):
        text = path.read_text(encoding="utf-8")
        page = Page()
        page.feed(text)
        page.close()
        assert page.stack == [], f"{path}: unclosed {page.stack}"
        pages[path.relative_to(out).as_posix()] = (page, text)
    return pages


def check_links(case: unittest.TestCase, pages: dict[str, tuple[Page, str]]):
    for name, (page, _) in pages.items():
        for href in page.hrefs:
            if href.startswith(("http://", "https://")):
                continue
            target, anchor = urldefrag(href)
            resolved = (Path(name).parent / target).as_posix() if target else name
            parts = []
            for part in resolved.split("/"):
                if part == "..":
                    case.assertTrue(parts, f"{name}: {href} leaves the site")
                    parts.pop()
                elif part not in ("", "."):
                    parts.append(part)
            resolved = "/".join(parts)
            case.assertIn(resolved, pages, f"{name}: dangling link {href}")
            if anchor:
                case.assertIn(anchor, pages[resolved][0].ids, f"{name}: dangling anchor {href}")


class DocSiteTests(unittest.TestCase):
    def test_search_js_runs(self):
        """search.js with JS on (tests/doc_search_harness.js: node + fake DOM): box unhides, typed
        queries list prefix matches before substring ones, links carry data-root, Enter follows the
        first hit; without the index the box stays hidden."""
        node = shutil.which("node")
        if not node:
            self.skipTest("node not on PATH")
        site = WORK / "search"
        build_site(ROOT / "tests/doc/links/app.cx", site)
        harness = str(ROOT / "tests/doc_search_harness.js")

        def run(*args):
            result = subprocess.run([node, harness, str(site), *args], capture_output=True, text=True,
                                    encoding="utf-8", timeout=60)
            self.assertEqual(result.returncode, 0, result.stderr)
            return json.loads(result.stdout)

        out = run("../", "shi", "  SIDE ", "oint", "zzz", "")
        self.assertFalse(out["hidden"])
        queries = out["queries"]
        self.assertEqual(queries["shi"]["rows"][0][:1] + queries["shi"]["rows"][0][2:],
                         ["geo::shift", "../m/geo.html#shift"])
        # Summary = plain text ({@link} -> its text / label), not raw Markdown (C bench 4).
        self.assertEqual(queries["shi"]["rows"][0][1], " fn - Moves a point; see Point.x and the left side.")
        self.assertEqual(queries["shi"]["enter"], "../m/geo.html#shift")
        side = [row[0] for row in queries["  SIDE "]["rows"]]
        self.assertEqual(side, ["geo::Side", "geo::Side.left", "geo::Side.right"])  # prefix, then inner
        self.assertEqual(queries["  SIDE "]["rows"][0][1:], [" enum - Which way to go.", "../t/geo.Side.html"])
        self.assertEqual([row[0] for row in queries["oint"]["rows"]],
                         ["geo::Point", "geo::Point.x", "geo::Point.y"])
        for query in ("zzz", ""):
            self.assertEqual(queries[query], {"rows": [], "enter": None})
        root = run("", "width")["queries"]["width"]
        self.assertEqual(root["rows"], [["geo::width", " const - Grid width.", "m/geo.html#width"]])
        self.assertEqual(run("", "--no-index", "geo"), {"hidden": True, "queries": {"geo": {"rows": [], "enter": None}}})

    def test_links_fixture(self):
        pages = build_site(ROOT / "tests/doc/links/app.cx", WORK / "links")
        self.assertEqual(sorted(pages), [
            "all.html", "index.html", "m/app.html", "m/geo.html", "src/app.cx.html", "src/geo.cx.html",
            "t/geo.Point.html", "t/geo.Side.html"])
        check_links(self, pages)
        geo = pages["m/geo.html"][1]
        # {@link} -> anchors; a {@link} in a fence stays text; signature types linked.
        self.assertIn('<a href="../t/geo.Point.html#x"><code>Point.x</code></a>', geo)
        self.assertIn('<a href="../t/geo.Side.html#left">the left side</a>', geo)
        self.assertIn("{@link not_a_link_in_a_fence}", geo)
        self.assertIn('shift(p: <a href="../t/geo.Point.html">Point</a>', geo)
        self.assertIn('href="../src/geo.cx.html#L22">source</a>', geo)
        self.assertIn('<section class="item" id="shift">', geo)
        point = pages["t/geo.Point.html"][1]
        self.assertIn('<h2>Fields</h2>', point)
        self.assertIn('id="x"', point)
        app = pages["m/app.html"][1]
        self.assertIn('<a href="../t/geo.Side.html#right"><code>geo::Side.right</code></a>', app)
        self.assertIn('<span class="badge">private</span>', app)
        source = pages["src/geo.cx.html"][1]
        self.assertIn('<span id="L22"><a class="n" href="#L22">22</a>pub fn shift(', source)
        index = pages["index.html"][1]
        self.assertIn('<a href="m/geo.html"><code>geo</code></a>', index)
        # Step 7: A-Z index + search. Scripts are local files only (offline, no CDN); the box
        # starts hidden so the site works with JS off.
        everything = pages["all.html"][1]
        self.assertLess(everything.index("<code>app</code>"), everything.index("<code>geo::Point</code>"))
        self.assertIn('<a href="t/geo.Point.html#x"><code>geo::Point.x</code></a>', everything)
        self.assertIn('<input id="crux-search" type="search" placeholder="Search" '
                      'aria-label="Search" hidden>', index)
        self.assertIn('<script src="../search.js" data-root="../"></script>', geo)
        for _, text in pages.values():
            for src in re.findall(r'<script src="([^"]*)"', text):
                self.assertFalse(src.startswith(("http:", "https:", "//")), src)
        rows = json.loads(re.sub(r",\n\];\n$", "]", (WORK / "links/search-index.js").read_text(
            encoding="utf-8").removeprefix("window.CRUX_SEARCH = ")))
        self.assertIn(["geo::shift", "fn", "Moves a point; see Point.x and the left side.",
                       "m/geo.html#shift"], rows)
        self.assertFalse([r for r in rows if "{@link" in r[2] or "`" in r[2]], rows)
        self.assertIn("<td>Moves a point; see Point.x and the left side.</td>", everything)
        self.assertEqual([r[0] for r in rows], sorted(r[0] for r in rows))
        self.assertTrue((WORK / "links/search.js").read_text(encoding="utf-8").startswith("(function"))

    def test_badges_methods_escaping(self):
        source = WORK / "badges" / "lib.cx"
        source.parent.mkdir(parents=True, exist_ok=True)
        source.write_text(
            "/// Badge cases.\nmodule lib;\n"
            "/// A box.\npub struct Item { /// The value.\n pub value: i32; }\n"
            "/// Reads `a < b`; see {@link Item}.\n/// @deprecated use something else\n"
            "pub fn Item.read(self: &Item): i32 { return self.value; }\n"
            "/// Windows only.\n@target::os(\"windows\") pub fn native() {}\n"
            "/// Linux only.\n@target::os(\"linux\") pub fn native() {}\n"
            "/// Raw <b> is not in the subset.\npub fn raw() {}\n"
            "fn main() {}\n", encoding="utf-8")
        pages = build_site(source, WORK / "badges" / "site")
        check_links(self, pages)
        item = pages["t/lib.Item.html"][1]
        self.assertIn("<h2>Methods</h2>", item)
        self.assertIn('<section class="item" id="read">', item)
        self.assertIn('<span class="badge deprecated">deprecated</span>', item)
        self.assertIn("<code>a &lt; b</code>", item)
        self.assertIn('href="../src/lib.cx.html#L', item)
        lib = pages["m/lib.html"][1]
        self.assertTrue('<span class="badge">windows</span>' in lib or
                        '<span class="badge">linux</span>' in lib, lib)
        # A body outside the Markdown subset falls back to escaped text (D325).
        self.assertIn("Raw &lt;b&gt; is not in the subset.", lib)

    def test_stems_never_collide(self):
        # Review carry (D327): `Foo` / `foo` and `a b.cx` / `a_b.cx` must stay separate pages
        # on case-insensitive file systems; `[x]({@link T})` links in a Markdown link target.
        folder = WORK / "stems"
        shutil.rmtree(folder, ignore_errors=True)
        folder.mkdir(parents=True)
        (folder / "a_b.cx").write_text(
            "/// Helper.\nmodule a_b;\n/// One.\npub fn one(): i32 { return 1; }\n",
            encoding="utf-8")
        source = folder / "a b.cx"
        source.write_text(
            "/// Case pair. CRUXDOCLINK0Z stays text.\nmodule app;\nimport a_b;\n"
            "/// Upper; see [the lower one]({@link foo}).\npub struct Foo { pub x: i32; }\n"
            "/// Lower.\npub struct foo { pub y: i32; }\n"
            "fn main() { let v = a_b::one(); }\n", encoding="utf-8")
        pages = build_site(source, folder / "site")
        check_links(self, pages)
        types = sorted(name for name in pages if name.startswith("t/"))
        self.assertEqual(len({name.lower() for name in types}), 2, types)
        sources = sorted(name for name in pages if name.startswith("src/"))
        self.assertEqual(len({name.lower() for name in sources}), 2, sources)
        self.assertIn(f'href="../{types[1]}">the lower one</a>', pages["m/app.html"][1])
        self.assertIn("CRUXDOCLINK0Z stays text.", pages["index.html"][1])

    def test_crlf_and_nested_source_pages(self):
        # Debt (site tests): a CRLF source renders without `\r` and one `#L<n>` per line; a
        # module in a subdirectory gets a nested source page whose relative links still resolve.
        folder = WORK / "nested"
        shutil.rmtree(folder, ignore_errors=True)
        (folder / "util").mkdir(parents=True)
        (folder / "util" / "math.cx").write_bytes(
            b"/// Math.\nmodule util::math;\n/// Two.\npub fn two(): i32 { return 2; }\n")
        source = folder / "app.cx"
        source.write_bytes(b"/// App.\r\nmodule app;\r\nimport util::math;\r\n"
                           b"/// Entry.\r\nfn main() { let v = util::math::two(); }\r\n")
        pages = build_site(source, folder / "site")
        check_links(self, pages)
        self.assertIn("src/util/math.cx.html", pages)
        app_source = pages["src/app.cx.html"][1]
        self.assertNotIn(b"\r", (folder / "site/src/app.cx.html").read_bytes())  # read_text drops \r
        self.assertEqual(re.findall(r'<span id="(L\d+)">', app_source), [f"L{n}" for n in range(1, 6)])
        self.assertIn('<a class="n" href="#L5">5</a>fn main()', app_source)
        math = pages["src/util/math.cx.html"][1]
        self.assertIn('<script src="../../search.js" data-root="../../"></script>', math)
        self.assertIn('href="../src/util/math.cx.html#L4">source</a>', pages["m/util.math.html"][1])

    def test_cli_errors(self):
        source = ROOT / "tests/doc/links/app.cx"
        result = subprocess.run([COMPILER, "doc", source, "--format", "html"],
                                capture_output=True, text=True)
        self.assertEqual(result.returncode, 1)
        self.assertIn("--format html needs --out DIR", result.stderr)
        result = subprocess.run([COMPILER, "check", source, "--format", "html"],
                                capture_output=True, text=True)
        self.assertEqual(result.returncode, 1)


if __name__ == "__main__":
    unittest.main()
