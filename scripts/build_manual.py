"""Build the programmer's manual as a static, offline HTML site (docs/architecture/manual.md "Site build").

docs/manual/*.md -> <out>/index.html (README.md) + <out>/NN-slug.html, one page per chapter.
Stdlib only. Supported Markdown subset: ATX headings, paragraphs, `-` / `1.` lists (nested by indent), fenced code,
inline code, *em*, **strong**, [text](link), pipe tables, `>` notes. Anything else is a build error, not a silent
loss. Links between chapters are relative `.md` paths and become `.html`.

Usage: build_manual.py [--out DIR] [--docs DIR]   (default out: build/manual-site)"""
import argparse
import html
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CHAPTER_RE = re.compile(r"^(\d\d)-[a-z0-9-]+\.md$")
# `[label](target)`; the label may hold inline code (a `]` inside a code span does not end the label).
LINK_RE = re.compile(r"\[((?:[^\]`]|`[^`]*`)+)\]\(([^)\s]+)\)")
# Raw HTML = a known HTML tag (or comment); `Result<i32>` style generics in prose are plain text and get escaped.
HTML_TAG_RE = re.compile(r"<!--|</?(a|abbr|b|blockquote|br|code|details|div|em|h[1-6]|hr|i|img|kbd|li|ol|p|pre|"
                         r"script|span|strong|style|sub|summary|sup|table|td|th|tr|u|ul)(\s|/|>)", re.I)


class BuildError(Exception):
    pass


def versions() -> tuple[str, str]:
    """Language version + compiler version, read from the files that define them (no hand-typed numbers)."""
    config = (ROOT / "src" / "config.hpp.in").read_text(encoding="utf-8")
    lang = re.search(r'#define\s+CRUX_LANGUAGE_VERSION\s+"([^"]+)"', config)
    cmake = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
    comp = re.search(r"project\(\s*Crux\s+VERSION\s+([0-9.]+)", cmake)
    if not lang or not comp:
        raise BuildError("cannot read CRUX_LANGUAGE_VERSION / project VERSION")
    return lang.group(1), comp.group(1)


def slug(text: str) -> str:
    return re.sub(r"[^a-z0-9]+", "-", text.lower()).strip("-") or "section"


def html_name(md_name: str) -> str:
    return "index.html" if md_name == "README.md" else md_name[:-3] + ".html"


class Converter:
    """Markdown subset -> HTML for one file. `known` = the .md file names in the manual.
    src/doc/markdown.cpp is the C++ port (crux doc); tests/doc/markdown_cases.json holds the shared vectors both
    must render identically, so change both together."""

    def __init__(self, name: str, text: str, known: set[str], require_title: bool = True):
        self.require_title = require_title
        self.name = name
        self.lines = text.replace("\r\n", "\n").split("\n")
        self.known = known
        self.title = ""
        self.sections: list[tuple[str, str]] = []  # (id, title) of `##` headings
        self.ids: set[str] = set()
        self.links: list[str] = []  # local .html targets

    def fail(self, line_no: int, msg: str):
        raise BuildError(f"{self.name}:{line_no}: {msg}")

    # inline ---------------------------------------------------------------------------------------------------
    def inline(self, text: str, line_no: int) -> str:
        if text.count("`") % 2:
            self.fail(line_no, "unbalanced inline code backtick")
        # emphasis runs once over the whole line; code spans + links sit in it as NUL-delimited placeholders, so
        # `**see [x](y.md)**` and `*a `b` c*` pair their stars across them
        out: list[str] = []
        held: list[str] = []
        buf = ""
        pos = 0
        while pos < len(text):
            char = text[pos]
            if char == "`":
                end = text.find("`", pos + 1)
                if end < 0:  # a link target took the pair's other half: "[a](#x`y) `z"
                    self.fail(line_no, "unbalanced inline code backtick")
                out.append(self.plain_text(buf, line_no))
                buf = ""
                out.append(f"\x00{len(held)}\x00")
                held.append("<code>" + html.escape(text[pos + 1:end], quote=False) + "</code>")
                pos = end + 1
                continue
            match = LINK_RE.match(text, pos) if char == "[" else None
            if match:
                if buf.endswith("!"):
                    self.fail(line_no, "images are not supported")
                out.append(self.plain_text(buf, line_no))
                buf = ""
                # links are found on the raw text so the label can hold inline code
                label = self.inline_label(match.group(1), line_no)
                href = html.escape(self.link(match.group(2), line_no), quote=True)
                out.append(f"\x00{len(held)}\x00")
                held.append(f'<a href="{href}">{label}</a>')
                pos = match.end()
                continue
            buf += char
            pos += 1
        out.append(self.plain_text(buf, line_no))
        return re.sub("\x00(\\d+)\x00", lambda m: held[int(m.group(1))], self.emphasis("".join(out)))

    def inline_label(self, label: str, line_no: int) -> str:
        # one emphasis pass over the whole label (code spans held as placeholders), so `[*a `b` c*](x.md)` pairs
        # its stars across the code span, like `inline` does for the line
        parts = label.split("`")
        held = ["<code>" + html.escape(part, quote=False) + "</code>" for part in parts[1::2]]
        text = "".join(f"\x00{index // 2}\x00" if index % 2 else self.plain_text(part, line_no)
                       for index, part in enumerate(parts))
        return re.sub("\x00(\\d+)\x00", lambda m: held[int(m.group(1))], self.emphasis(text))

    def plain_text(self, text: str, line_no: int) -> str:
        """Escaped text without emphasis; NUL is reserved for `inline` placeholders."""
        if "\x00" in text:
            self.fail(line_no, "NUL character in text")
        if "![" in text:
            self.fail(line_no, "images are not supported")
        if HTML_TAG_RE.search(text):
            self.fail(line_no, "raw HTML is not supported")
        return html.escape(text, quote=False)

    @staticmethod
    def emphasis(text: str) -> str:
        text = re.sub(r"\*\*(?!\s)(.+?)(?<!\s)\*\*", r"<strong>\1</strong>", text)
        return re.sub(r"(?<![\w*])\*(?![\s*])(.+?)(?<![\s*])\*(?![\w*])", r"<em>\1</em>", text)

    def link(self, target: str, line_no: int) -> str:
        if re.match(r"https?://", target) or target.startswith("#"):
            return target
        path, _, anchor = target.partition("#")
        if not path.endswith(".md"):
            self.fail(line_no, f"unsupported link target {target!r} (only chapter .md paths, #anchors, http(s))")
        if path not in self.known:
            self.fail(line_no, f"dangling chapter link {target!r}")
        out = html_name(path) + ("#" + anchor if anchor else "")
        self.links.append(html_name(path))
        return out

    # blocks ---------------------------------------------------------------------------------------------------
    def convert(self) -> str:
        out: list[str] = []
        lines = self.lines
        i = 0
        while i < len(lines):
            line = lines[i]
            if not line.strip():
                i += 1
            elif line.startswith("```"):
                i = self.code(out, i)
            elif line.startswith("#"):
                self.heading(out, line, i + 1)
                i += 1
            elif line.lstrip().startswith("|"):
                i = self.table(out, i)
            elif line.startswith(">"):
                i = self.quote(out, i)
            elif re.match(r"^\s*([-*]|\d+\.)\s+", line):
                i = self.list(out, i)
            else:
                i = self.paragraph(out, i)
        if self.require_title and not self.title:
            self.fail(1, "no `#` title")
        return "\n".join(out)

    def heading(self, out, line: str, line_no: int):
        match = re.match(r"^(#{1,3}) +(.+?) *$", line)
        if not match:
            self.fail(line_no, "bad heading (ATX `#` to `###` followed by a space)")
        level, text = len(match.group(1)), match.group(2)
        if level == 1:
            if self.title:
                self.fail(line_no, "more than one `#` title")
            self.title = re.sub(r"[`*]", "", text)
        ident = slug(re.sub(r"[`*]", "", text))
        base, n = ident, 2
        while ident in self.ids:
            ident, n = f"{base}-{n}", n + 1
        self.ids.add(ident)
        if level == 2:
            self.sections.append((ident, re.sub(r"[`*]", "", text)))
        out.append(f'<h{level} id="{ident}">{self.inline(text, line_no)}</h{level}>')

    def code(self, out, i: int) -> int:
        info = self.lines[i][3:].strip()
        start = i + 1
        body = []
        i += 1
        while i < len(self.lines) and not self.lines[i].startswith("```"):
            body.append(self.lines[i])
            i += 1
        if i >= len(self.lines):
            self.fail(start, "unterminated code fence")
        badge = self.badge(info)
        caption = ""
        if badge:
            caption = f'<div class="cap"><span class="badge">{html.escape(badge, quote=False)}</span>'
            file_attr = re.search(r"\bfile=(\S+)", info)
            if file_attr:
                caption += f' <span class="file">{html.escape(file_attr.group(1), quote=False)}</span>'
            caption += "</div>"
        lang = info.split()[0] if info else ""
        cls = f' class="lang-{html.escape(lang, quote=True)}"' if lang else ""
        out.append(f'<div class="code">{caption}<pre><code{cls}>' + html.escape("\n".join(body), quote=False)
                   + "</code></pre></div>")
        return i + 1

    @staticmethod
    def badge(info: str) -> str:
        words = info.split()
        if not words or words[0] != "crux":
            return ""
        error = re.search(r"expect-error=(\w+)", info)
        if error:
            return "error " + error.group(1)
        if "expect-panic" in info:
            return "run, panics"
        if "ignore" in words:
            return "not run"
        if "run" in words:
            return "run"
        return "check"

    def table(self, out, i: int) -> int:
        rows = []
        start = i
        while i < len(self.lines) and self.lines[i].lstrip().startswith("|"):
            rows.append(self.lines[i].strip())
            i += 1
        if len(rows) < 2 or not re.match(r"^\|[\s:|-]+\|$", rows[1]):
            self.fail(start + 1, "table needs a header row and a `|---|` separator")

        def cells(row: str) -> list[str]:
            inner = row[1:-1] if row.endswith("|") else row[1:]
            # `\|` and backticked pipes stay inside a cell
            parts, cur, tick = [], "", False
            index = 0
            while index < len(inner):
                char = inner[index]
                if char == "\\" and inner[index + 1:index + 2] == "|":
                    cur += "|"
                    index += 2
                    continue
                if char == "`":
                    tick = not tick
                if char == "|" and not tick:
                    parts.append(cur.strip())
                    cur = ""
                else:
                    cur += char
                index += 1
            parts.append(cur.strip())
            return parts

        head = cells(rows[0])
        out.append("<table><thead><tr>" + "".join(f"<th>{self.inline(c, start + 1)}</th>" for c in head)
                   + "</tr></thead><tbody>")
        for offset, row in enumerate(rows[2:], start=2):
            row_cells = cells(row)
            if len(row_cells) != len(head):
                self.fail(start + offset + 1, f"table row has {len(row_cells)} cells, header has {len(head)}")
            out.append("<tr>" + "".join(f"<td>{self.inline(c, start + offset + 1)}</td>" for c in row_cells)
                       + "</tr>")
        out.append("</tbody></table>")
        return i

    def quote(self, out, i: int) -> int:
        start = i
        text = []
        while i < len(self.lines) and self.lines[i].startswith(">"):
            text.append(self.lines[i][1:].strip())
            i += 1
        out.append('<blockquote class="note"><p>' + self.inline(" ".join(text), start + 1) + "</p></blockquote>")
        return i

    def list(self, out, i: int) -> int:
        marker = re.compile(r"^(\s*)([-*]|\d+\.)\s+(.*)$")
        items = []  # (indent, ordered, text, line_no)
        while i < len(self.lines):
            line = self.lines[i]
            match = marker.match(line)
            if match:
                items.append([len(match.group(1)), match.group(2)[0].isdigit(), match.group(3), i + 1])
            elif line.strip() and line.startswith(" ") and items:
                items[-1][2] += " " + line.strip()
            else:
                break
            i += 1
        stack: list[tuple[int, str]] = []  # (indent, tag)
        for indent, ordered, text, line_no in items:
            tag = "ol" if ordered else "ul"
            while stack and indent < stack[-1][0]:
                out.append(f"</li></{stack.pop()[1]}>")
            if stack and indent == stack[-1][0]:
                out.append("</li>")
            elif not stack or indent > stack[-1][0]:
                out.append(f"<{tag}>")
                stack.append((indent, tag))
            out.append("<li>" + self.inline(text, line_no))
        while stack:
            out.append(f"</li></{stack.pop()[1]}>")
        return i

    def paragraph(self, out, i: int) -> int:
        start = i
        text = []
        while i < len(self.lines):
            line = self.lines[i]
            if (not line.strip() or line.startswith(("```", "#", ">", "|")) or re.match(r"^([-*]|\d+\.)\s+", line)):
                break
            text.append(line.strip())
            i += 1
        out.append("<p>" + self.inline(" ".join(text), start + 1) + "</p>")
        return i


STYLE = """
:root { color-scheme: light dark; --bg:#fbfbf9; --fg:#1d1f21; --muted:#5b6168; --line:#d9dcdf; --accent:#1f5fbf;
  --code-bg:#f1f2f0; --side:#f3f4f1; --badge-bg:#dfe9f8; --badge-fg:#17407f; }
@media (prefers-color-scheme: dark) {
  :root:not([data-theme="light"]) { --bg:#16181a; --fg:#e4e6e8; --muted:#9aa1a8; --line:#33383d; --accent:#7fb0f5;
    --code-bg:#1f2225; --side:#1b1e20; --badge-bg:#26364f; --badge-fg:#a9c8f5; } }
:root[data-theme="dark"] { --bg:#16181a; --fg:#e4e6e8; --muted:#9aa1a8; --line:#33383d; --accent:#7fb0f5;
  --code-bg:#1f2225; --side:#1b1e20; --badge-bg:#26364f; --badge-fg:#a9c8f5; }
* { box-sizing: border-box; }
body { margin:0; background:var(--bg); color:var(--fg); font:16px/1.6 system-ui, -apple-system, "Segoe UI", sans-serif; }
a { color:var(--accent); }
.layout { display:flex; min-height:100vh; }
nav.side { width:17rem; flex:none; background:var(--side); border-right:1px solid var(--line); padding:1rem;
  position:sticky; top:0; align-self:flex-start; max-height:100vh; overflow:auto; }
nav.side .brand { font-weight:700; text-decoration:none; color:var(--fg); display:block; }
nav.side .ver { color:var(--muted); font-size:.85rem; margin-bottom:.75rem; }
nav.side ul { list-style:none; margin:0; padding:0; }
nav.side li a { display:block; padding:.2rem .4rem; border-radius:4px; text-decoration:none; color:var(--fg); }
nav.side li a[aria-current] { background:var(--badge-bg); color:var(--badge-fg); font-weight:600; }
nav.side h2 { font-size:.8rem; text-transform:uppercase; letter-spacing:.05em; color:var(--muted); margin:1rem 0 .3rem; }
nav.side .toc a { font-size:.9rem; color:var(--muted); }
main { flex:1; min-width:0; max-width:50rem; padding:1.5rem 2rem 4rem; }
h1 { font-size:1.9rem; line-height:1.25; margin-top:0; }
h2 { margin-top:2.2rem; border-bottom:1px solid var(--line); padding-bottom:.2rem; }
code { font:.9em ui-monospace, "Cascadia Code", Consolas, monospace; background:var(--code-bg); padding:.1em .3em;
  border-radius:3px; }
.code { margin:1rem 0; border:1px solid var(--line); border-radius:6px; overflow:hidden; background:var(--code-bg); }
.code pre { margin:0; padding:.8rem 1rem; overflow:auto; }
.code pre code { background:none; padding:0; font-size:.88rem; line-height:1.5; }
.cap { padding:.25rem .8rem; border-bottom:1px solid var(--line); font-size:.8rem; color:var(--muted); }
.badge { background:var(--badge-bg); color:var(--badge-fg); border-radius:3px; padding:.05rem .4rem; font-weight:600; }
table { border-collapse:collapse; display:block; overflow-x:auto; margin:1rem 0; }
th, td { border:1px solid var(--line); padding:.3rem .6rem; text-align:left; vertical-align:top; }
th { background:var(--side); }
blockquote.note { margin:1rem 0; padding:.1rem 1rem; border-left:4px solid var(--accent); background:var(--side); }
.pager { display:flex; justify-content:space-between; gap:1rem; margin-top:3rem; padding-top:1rem;
  border-top:1px solid var(--line); }
@media (max-width: 800px) { .layout { display:block; } nav.side { position:static; width:auto; max-height:none;
  border-right:0; border-bottom:1px solid var(--line); } main { padding:1rem 16px 3rem; } }
"""


def page(title: str, body: str, nav: str, pager: str, version: str) -> str:
    return (f'<!doctype html>\n<html lang="en"><head><meta charset="utf-8">'
            f'<meta name="viewport" content="width=device-width, initial-scale=1">'
            f"<title>{html.escape(title, quote=False)} - Crux Manual</title><style>{STYLE}</style></head>\n"
            f'<body><div class="layout">{nav}<main>\n{body}\n{pager}</main></div></body></html>\n')


def build(docs: Path, out: Path) -> list[str]:
    """Build the site; returns the written page names. Raises BuildError on any unsupported / dangling input."""
    lang, compiler = versions()
    version = f"Crux {lang}, cruxc {compiler}"
    names = sorted(p.name for p in docs.glob("*.md"))
    chapters = [n for n in names if CHAPTER_RE.match(n)]
    stray = [n for n in names if n != "README.md" and n not in chapters]
    if stray:
        raise BuildError(f"not a chapter file name (NN-slug.md): {', '.join(stray)}")
    if "README.md" not in names:
        raise BuildError("docs/manual/README.md (index) missing")
    known = set(names)
    converted = {}
    for name in ["README.md", *chapters]:
        conv = Converter(name, (docs / name).read_text(encoding="utf-8"), known)
        converted[name] = (conv, conv.convert())

    out.mkdir(parents=True, exist_ok=True)
    written = []
    for index, name in enumerate(["README.md", *chapters]):
        conv, body = converted[name]
        items = ['<li><a href="index.html"' + (" aria-current=\"page\"" if name == "README.md" else "")
                 + ">Contents</a></li>"]
        for chapter in chapters:
            current = ' aria-current="page"' if chapter == name else ""
            number = chapter[:2]
            items.append(f'<li><a href="{html_name(chapter)}"{current}>{number} '
                         f'{html.escape(converted[chapter][0].title, quote=False)}</a></li>')
        toc = ""
        if conv.sections and name != "README.md":
            toc = '<h2>On this page</h2><ul class="toc">' + "".join(
                f'<li><a href="#{ident}">{html.escape(text, quote=False)}</a></li>' for ident, text in conv.sections
            ) + "</ul>"
        nav = (f'<nav class="side"><a class="brand" href="index.html">The Crux Manual</a>'
               f'<div class="ver">{html.escape(version, quote=False)}</div><ul>{"".join(items)}</ul>{toc}</nav>')
        pager_parts = []
        order = chapters
        if name in order:
            at = order.index(name)
            prev = order[at - 1] if at > 0 else None
            nxt = order[at + 1] if at + 1 < len(order) else None
            pager_parts.append(f'<a href="{html_name(prev)}">&larr; {html.escape(converted[prev][0].title, quote=False)}</a>'
                               if prev else "<span></span>")
            pager_parts.append(f'<a href="{html_name(nxt)}">{html.escape(converted[nxt][0].title, quote=False)} &rarr;</a>'
                               if nxt else "<span></span>")
        pager = '<div class="pager">' + "".join(pager_parts) + "</div>" if pager_parts else ""
        target = html_name(name)
        (out / target).write_text(page(conv.title, body, nav, pager, version), encoding="utf-8", newline="\n")
        written.append(target)
    return written


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--out", default=str(ROOT / "build" / "manual-site"))
    parser.add_argument("--docs", default=str(ROOT / "docs" / "manual"))
    args = parser.parse_args(argv)
    try:
        written = build(Path(args.docs), Path(args.out))
    except BuildError as err:
        print(f"build_manual: {err}", file=sys.stderr)
        return 1
    print(f"built {len(written)} pages into {args.out}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
