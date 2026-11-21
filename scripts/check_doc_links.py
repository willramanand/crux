"""Check that repository Markdown links resolve (docs-consolidation.md, D1).

Checks every .md file outside docs/archive/ (archived docs are exempt):
  - relative Markdown links  [text](path#anchor)  -> path exists relative to the file
  - backticked repo paths    `docs/...`            -> path exists relative to the repo root
Anchors are not checked. Paths with placeholders (<, *, {, ..., NN) and links inside code spans are
skipped; ROADMAP.md backticked paths are skipped (it names future design docs).

Usage: python -I scripts/check_doc_links.py [repo_root]
Exit 0 = no dead links, 1 = dead links listed on stdout.
"""
import os
import re
import sys

ROOT = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(__file__), ".."))
SKIP_DIRS = {".git", "node_modules", "third_party", ".crux", "target"}
# editors/zed/grammars/ = gitignored grammar checkouts Zed clones (full repo copies at old revs).
SKIP_PREFIXES = ("docs/archive/", ".claude/worktrees/", "editors/zed/grammars/")
LINK = re.compile(r"\]\(([^)\s]+)(?:\s+\"[^\"]*\")?\)")
TICKED = re.compile(r"`(docs/[^`\s]+)`")
PLACEHOLDER = re.compile(r"[<>*{}]|\.\.\.|\bNN\b")
CODE_SPAN = re.compile(r"`[^`]*`")
# ROADMAP names design docs of future phases before they exist (D380): only its real links are checked.
PLANNING_FILES = {"ROADMAP.md"}


def md_files():
    for dirpath, dirnames, filenames in os.walk(ROOT):
        rel_dir = os.path.relpath(dirpath, ROOT).replace("\\", "/")
        rel_dir = "" if rel_dir == "." else rel_dir + "/"
        dirnames[:] = [d for d in dirnames if d not in SKIP_DIRS and not d.startswith("build")
                       and not (rel_dir + d + "/").startswith(SKIP_PREFIXES)]
        for name in filenames:
            if name.endswith(".md"):
                yield rel_dir + name


def strip_code_blocks(text):
    out, fenced = [], False
    for line in text.splitlines():
        if line.lstrip().startswith("```"):
            fenced = not fenced
            out.append("")
            continue
        out.append("" if fenced else line)
    return out


def clean_ticked(path):
    path = path.split("#", 1)[0]
    path = re.sub(r":\d+(-\d+)?$", "", path)  # file:line
    return path.rstrip(".,;:)")


def main():
    dead = []
    for rel in md_files():
        with open(os.path.join(ROOT, rel), encoding="utf-8", errors="replace") as handle:
            lines = strip_code_blocks(handle.read())
        base = os.path.dirname(os.path.join(ROOT, rel))
        for number, line in enumerate(lines, 1):
            for target in LINK.findall(CODE_SPAN.sub("", line)):
                if re.match(r"^[a-z][a-z0-9+.-]*:", target, re.I) or target.startswith("#"):
                    continue
                path = target.split("#", 1)[0]
                if not path or PLACEHOLDER.search(path):
                    continue
                if not os.path.exists(os.path.normpath(os.path.join(base, path))):
                    dead.append(f"{rel}:{number}: link {target}")
            if rel in PLANNING_FILES:
                continue
            for target in TICKED.findall(line):
                path = clean_ticked(target)
                if PLACEHOLDER.search(path):
                    continue
                if not os.path.exists(os.path.join(ROOT, path)):
                    dead.append(f"{rel}:{number}: path {target}")
    for entry in dead:
        print(entry)
    print(f"check_doc_links: {len(dead)} dead")
    return 1 if dead else 0


if __name__ == "__main__":
    sys.exit(main())
