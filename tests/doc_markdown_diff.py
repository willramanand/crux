"""Differential fuzz: src/doc/markdown.cpp render_markdown vs scripts/build_manual.py Converter.

Seeded generator over the supported Markdown subset plus nasty inputs (nested / unclosed emphasis,
bracket and backtick runs, fences, tables, lists, non-ASCII letters). Each case's expected result is
the Python Converter's (html, or `<line>: <message>` error); the cases go to crux-doc-markdown-tests
in batches as a vectors file, so the C++ side runs exactly like the shared vectors (D307).

Intended differences are not generated (crux-doc.md D322: non-ASCII is a word char / never space in
C++, Unicode classes in Python): the alphabet has non-ASCII
letters only, no Unicode spaces / punctuation / control characters.

Usage: doc_markdown_diff.py <crux-doc-markdown-tests> [--seconds S] [--cases N] [--seed K]
Stops at whichever of --seconds / --cases comes first; deterministic for a seed + case count.
"""
from pathlib import Path
import argparse
import json
import random
import re
import subprocess
import sys
import tempfile
import time
import unicodedata

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import build_manual  # noqa: E402

KNOWN = ["README.md", "01-one.md"]
WORDS = ["a", "b", "x", "word", "it", "é", "中文", "ßü", "Ωmega", "42", "a_b", "x*y", "f()"]
PUNCT = ["*", "**", "***", "`", "[", "]", "(", ")", "](", " ", "  ", "\t", "<", ">", "&", "!", "_",
         "#", "|", "\\", "'", '"', ":", ".", "-", "~"]
TARGETS = ["01-one.md", "01-one.md#x", "README.md", "#anchor", "#", "https://e.x/a?b=c&d", "http://e.x",
           "missing.md", "x y", "a)b", "", "ftp://e.x", "01-one.md#", "#a`b"]
NASTY = ["*" * 40, "**" * 20, "[" * 30, "]" * 30, "`" * 6, "[a](" * 15, "*a **b *c* d** e*",
         "**a *b** c*", "[`]`](#x)", "[`a`](01-one.md) `b`", "![x](#y)", "<b>x</b>", "a\x00b",
         "[x](#y)**z**", "*[a](#b)*", "`*`*x*`*`", "[[a](#b)](#c)", "[a](#b)[c](#d)", "*é*", "**中**"]
# Clean cases (most of the run) leave out what makes the Converter fail at once (a lone backtick,
# raw HTML, images, NUL, bad targets / headings, open fences), so the rest of the document is
# compared too; the other cases keep every nasty atom.
FAILING = {"`", "<", "!", "a\x00b", "<b>x</b>", "![x](#y)", "missing.md", "ftp://e.x", "x y", "a)b", "",
           "[a](" * 15, "#a`b"}
CLEAN_PUNCT = [p for p in PUNCT if p not in FAILING]
CLEAN_NASTY = [n for n in NASTY if n not in FAILING and n.count("`") % 2 == 0]
CLEAN_TARGETS = [t for t in TARGETS if t not in FAILING]


def inline(rng: random.Random, clean: bool, depth: int = 0) -> str:
    punct, nasty, targets = (CLEAN_PUNCT, CLEAN_NASTY, CLEAN_TARGETS) if clean else (PUNCT, NASTY, TARGETS)
    parts = []
    for _ in range(rng.randint(1, 7)):
        roll = rng.random()
        if roll < 0.35:
            parts.append(rng.choice(WORDS))
        elif roll < 0.6:
            parts.append(rng.choice(punct))
        elif roll < 0.7:
            parts.append("`" + rng.choice(WORDS + punct) + "`")
        elif roll < 0.8 and depth < 2:
            parts.append("[" + inline(rng, clean, depth + 1) + "](" + rng.choice(targets) + ")")
        elif roll < 0.9 and depth < 2:
            mark = rng.choice(["*", "**"])
            parts.append(mark + inline(rng, clean, depth + 1) + mark)
        elif roll < 0.95:
            parts.append(rng.choice(nasty))
        else:
            parts.append(" ")
    return rng.choice(["", " "]).join(parts)


inline_text = inline


def block_lines(rng: random.Random, clean: bool) -> list[str]:
    def inline(r: random.Random) -> str:
        return inline_text(r, clean)
    roll = rng.random()
    text = inline(rng)
    if roll < 0.3:
        return [text]
    if roll < 0.4:
        if clean:
            return [rng.choice(["##", "###"]) + rng.choice([" ", "  "]) + text]
        return [rng.choice(["#", "##", "###", "####", "#"]) + rng.choice([" ", "", "  "]) + text]
    if roll < 0.55:
        items = []
        for _ in range(rng.randint(1, 4)):
            items.append(rng.choice(["", "  ", "    ", " "]) + rng.choice(["-", "*", "1.", "2.", "10."]) +
                         rng.choice([" ", "  ", ""]) + inline(rng))
        return items
    if roll < 0.62:
        return ["> " + inline(rng) for _ in range(rng.randint(1, 3))]
    if roll < 0.72:
        cells = rng.randint(1, 3)
        rows = ["| " + " | ".join(inline(rng) for _ in range(cells)) + " |",
                "|" + "|".join(rng.choice(["---", ":--", "--:", "-"]) for _ in range(cells)) + "|"]
        for _ in range(rng.randint(0, 2)):
            rows.append("| " + " | ".join(inline(rng) for _ in range(rng.choice([cells, cells, cells + 1]))) + " |")
        return rows
    if roll < 0.85:
        body = [rng.choice([inline(rng), "    " + inline(rng), "", "``` nested"]) for _ in range(rng.randint(0, 3))]
        close = [] if not clean and rng.random() < 0.1 else ["```"]
        return ["```" + rng.choice(["", "crux", "text", " crux run", "output", "``"])] + body + close
    if roll < 0.92:
        return [text, inline(rng)]
    return [rng.choice(CLEAN_NASTY if clean else NASTY)]


def nested(rng: random.Random, clean: bool, depth: int = 1) -> list[str]:
    """Container shapes (C batch 11): a block inside a list item, a quote or an indent, down to
    depth 4: tables in lists, quotes in lists, lists in quotes, deep nesting."""
    inner = nested(rng, clean, depth + 1) if depth < 4 and rng.random() < 0.5 else block_lines(rng, clean)
    kind = rng.choice(["list", "list", "quote", "indent"])
    if kind == "list":
        marker = rng.choice(["- ", "* ", "1. ", "10. "])
        pad = " " * len(marker) if rng.random() < 0.8 else ""  # sometimes lazy continuation
        return [marker + inner[0]] + [pad + line if line else line for line in inner[1:]]
    if kind == "quote":
        return [rng.choice(["> ", ">"]) + line if line else ">" for line in inner]
    return [rng.choice(["  ", "    "]) + line if line else line for line in inner]


def document(rng: random.Random) -> str:
    clean = rng.random() < 0.75
    lines: list[str] = []
    for _ in range(rng.randint(1, 6)):
        lines += nested(rng, clean) if rng.random() < 0.2 else block_lines(rng, clean)
        if rng.random() < 0.6:
            lines.append("")
    return "\n".join(lines) + rng.choice(["\n", "", "\n\n", "\r\n"])


def expected(markdown: str) -> dict:
    converter = build_manual.Converter("case", markdown, set(KNOWN), require_title=False)
    try:
        return {"html": converter.convert()}
    except build_manual.BuildError as error:
        return {"error": str(error).removeprefix("case:")}


def run_batch(binary: str, cases: list[dict], work: Path) -> list[str]:
    path = work / "cases.json"
    path.write_text(json.dumps({"known": KNOWN, "cases": cases}), encoding="utf-8")
    run = subprocess.run([binary, str(path)], capture_output=True, text=True, encoding="utf-8",
                         errors="replace", timeout=120)
    if run.returncode == 0:
        return []
    # The driver names a failing case first on its line: `fuzz:<n>:` (html) / `fuzz:<n>: want error`.
    failed = ["fuzz:" + line.split(":", 2)[1] for line in run.stderr.splitlines()
              if line.startswith("fuzz:")]
    by_name = {case["name"]: case for case in cases}
    out = ["%s markdown=%s want=%s" % (name, ascii(by_name[name]["markdown"]),
                                       ascii(by_name[name].get("html", by_name[name].get("error"))))
           for name in failed if name in by_name]
    return out or [ascii("<driver> exit %d: %s" % (run.returncode, run.stderr[-2000:]))]


def repr_cases() -> list[dict]:
    """D349: repr() of non-ASCII in error messages, around every boundary of the C++ table.

    Built by hand from Python's repr(), not by the Converter: its link regex treats Unicode
    spaces as spaces (D322), so it never reaches the message for some of these targets."""
    table = (ROOT / "src" / "doc" / "nonprintable.inc").read_text(encoding="utf-8")
    version = table.splitlines()[1].split()[2].rstrip(":")
    if version != unicodedata.unidata_version:
        print("NOTE repr cases skipped: table Unicode %s, this Python %s (rerun "
              "scripts/gen_nonprintable.py with a matching Python)" % (version, unicodedata.unidata_version))
        return []
    points = {0xE9, 0x4E2D, 0x1F600}
    for lo, hi in re.findall(r"\{0x([0-9A-F]+), 0x([0-9A-F]+)\}", table):
        points |= {int(lo, 16) - 1, int(lo, 16), int(hi, 16), int(hi, 16) + 1}
    cases = []
    for cp in sorted(points):
        if cp < 0x80 or cp > 0x10FFFF or 0xD800 <= cp <= 0xDFFF:
            continue  # ASCII is the vectors' job; lone surrogates are not UTF-8
        target = "a" + chr(cp) + ".txt"
        cases.append({"name": "fuzz:repr-%x" % cp, "markdown": "see [x](%s)\n" % target,
                      "error": "1: unsupported link target %r (only chapter .md paths, #anchors, http(s))"
                               % target})
    return cases


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("binary")
    parser.add_argument("--seconds", type=float, default=20.0)
    parser.add_argument("--cases", type=int, default=1_000_000)
    parser.add_argument("--seed", type=int, default=1)
    parser.add_argument("--batch", type=int, default=500)
    # A time-limited run on a loaded host can stop after ~0 cases and still "pass": fewer than this fails.
    parser.add_argument("--min-cases", type=int, default=0)
    args = parser.parse_args(argv)
    deadline = time.monotonic() + args.seconds
    failures: list[str] = []
    done = 0
    with tempfile.TemporaryDirectory() as raw:
        work = Path(raw)
        reprs = repr_cases()
        failures += run_batch(args.binary, reprs, work) if reprs else []
        print("%d repr cases" % len(reprs))
        while done < args.cases and time.monotonic() < deadline and len(failures) < 20:
            batch = []
            while len(batch) < args.batch and done < args.cases and time.monotonic() < deadline:
                rng = random.Random(args.seed * 1_000_003 + done)
                markdown = document(rng)
                batch.append({"name": "fuzz:%d" % done, "markdown": markdown, **expected(markdown)})
                done += 1
            failures += run_batch(args.binary, batch, work)
    for line in failures[:20]:
        print("DIFF " + line)
    print("%d cases, %d divergences (seed %d)" % (done, len(failures), args.seed))
    if done < args.min_cases:
        print("FAIL only %d cases ran, need %d (deadline %.0f s hit)" % (done, args.min_cases, args.seconds))
        return 1
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
