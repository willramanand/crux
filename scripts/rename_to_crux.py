"""Rename the language from its previous name to Crux (see docs/archive/spec/Crux_Rename_Update.md).

Run from anywhere inside a checkout, with an isolated interpreter:

    python -I scripts/rename_to_crux.py              # rewrite tracked files + rename paths
    python -I scripts/rename_to_crux.py --check      # report pending work, change nothing
    python -I scripts/rename_to_crux.py --refresh-manifest   # re-pin docs/design_extensions_manifest.json

Rules (applied per line, bytes in / bytes out, line endings preserved):
  0. Editor metadata: a TextMate scope ending in `.<old>` (`source.<old>`,
     `keyword.control.<old>`, ...) names the language -> `.crux`; a quoted bare `"<old>"` in a
     file-type list (`fileTypes`, `file-types`, `file_types`, `path_suffixes`) is the extension
     without its dot -> `"cx"`.
  1. `.<old>` as the project cache/build directory or temp-file infix -> `.crux`
     (preceded by a path separator, or followed by `/`, `-` or a `\\` that does not escape a quote).
  2. `.<old>` as a source extension after a file-name character -> `.cx`.
  3. A remaining bare `".<old>"` is the directory when the line is a directory context
     (ignore_patterns, path parts, fs::path(...), name comparisons, cache prose, a list beside
     `'*.ext'` glob patterns), else the extension. Every bare decision is printed for review.
  4. Case-aware name replacement: UPPER -> CRUX, Title -> Crux, lower -> crux. This also covers
     the compiler binary (`<old>c` -> `cruxc`), env vars, runtime symbols and namespaces.

Kept on purpose (never rewritten, so a second run is a no-op):
  - any line containing the marker `rename-crux:keep` (legacy-migration literals, history notes);
  - paths in EXCLUDED_* below (third-party code, pinned originals, dated benchmark measurements,
    this script, the rename amendment).

Tracked paths whose name contains the old name are moved with `git mv` using rules 1-4. A move
whose source is gone is skipped; a move whose source and destination both exist fails.
The old name is assembled at runtime so this file holds no literal copy of it.
"""
import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys

OLD = "co" + "val"
OLD_TITLE, OLD_UPPER = OLD.title(), OLD.upper()
KEEP = b"rename-crux:keep"

EXCLUDED_PREFIXES = ("third_party/", "docs/original/", "docs/archive/")
EXCLUDED_FILES = {"scripts/rename_to_crux.py", "docs/archive/spec/Crux_Rename_Update.md"}
# Dated benchmark measurements are historical records: names and contents stay as measured.
EXCLUDED_PATTERNS = (re.compile(r"^benchmarks/.*\d{4}-\d{2}-\d{2}/.*\.json$"),)

o = OLD.encode()
SCOPE_RULE = re.compile(rb"(?<![\w./\\*-])((?:source|comment|punctuation|keyword|storage|entity|variable|constant"
                        rb"|string|support|meta|invalid|markup|text)(?:\.[a-z0-9$-]+)*)\." + o + rb"(?![\w-])")
FILE_TYPE_LINE = re.compile(rb"fileTypes|file-types|file_types|path_suffixes")
FILE_TYPE_RULE = re.compile(rb"([\"'])" + o + rb"\1")
DIR_RULE = re.compile(rb"(?<=[/\\])\." + o + rb"|(?<=/[\"'])\." + o + rb"|\." + o + rb"(?=[/-]|\\(?![\"']))")
EXT_RULE = re.compile(rb"(?<=[A-Za-z0-9_*}])\." + o + rb"(?![A-Za-z0-9_])")
BARE_RULE = re.compile(rb"\." + o + rb"(?![A-Za-z0-9_])")
DIR_LINE = re.compile(rb"ignore_patterns|\bparts\b|fs::path\(\"\." + o + rb"\"\)|\.name\s*!=|\"\.cairn\"|`\." + o
                      + rb"` cache|[\"']\*\.\w+[\"']\s*,")
NAME_RULES = ((OLD_UPPER.encode(), b"CRUX"), (OLD_TITLE.encode(), b"Crux"), (o, b"crux"))
ANY_OLD = re.compile(o, re.IGNORECASE)
PROTECTED_REFERENCE = re.compile(rb"(benchmarks/(?:[\w.-]+/)*\d{4}-\d{2}-\d{2}/(?:[\w.-]+/)*[\w.-]+\.json)")


def git(root, *args):
    return subprocess.run(["git", *args], cwd=root, check=True, capture_output=True).stdout


def excluded(path):
    if path.startswith("third_party/") and path.endswith("/NOTICE.md"):
        return False  # project-authored vendoring notes, not third-party text
    return (path in EXCLUDED_FILES or path.startswith(EXCLUDED_PREFIXES)
            or any(pattern.match(path) for pattern in EXCLUDED_PATTERNS))


def transform_line(line, where, log):
    if KEEP in line or not ANY_OLD.search(line):
        return line
    # References to dated benchmark files name files that keep their names.
    pieces = PROTECTED_REFERENCE.split(line)
    if len(pieces) > 1:
        return b"".join(piece if index % 2 else transform_line(piece, where, log)
                        for index, piece in enumerate(pieces))
    line = SCOPE_RULE.sub(rb"\1.crux", line)
    if FILE_TYPE_LINE.search(line):
        line = FILE_TYPE_RULE.sub(rb"\1cx\1", line)
    line = DIR_RULE.sub(b".crux", line)
    line = EXT_RULE.sub(b".cx", line)
    if BARE_RULE.search(line):
        directory = bool(DIR_LINE.search(line))
        log.append(f"bare -> {'.crux (dir)' if directory else '.cx (ext)'}: {where}")
        line = BARE_RULE.sub(b".crux" if directory else b".cx", line)
    for old, new in NAME_RULES:
        line = line.replace(old, new)
    if ANY_OLD.search(line):
        log.append(f"UNRESOLVED mixed case: {where}")
    return line


def transform_text(data, path, log):
    lines = data.splitlines(keepends=True)
    return b"".join(transform_line(line, f"{path}:{number}", log) for number, line in enumerate(lines, 1))


def rewrite(root, check):
    log, changed, moves = [], [], []
    for raw in git(root, "ls-files", "-z").split(b"\0"):
        if not raw:
            continue
        path = raw.decode("utf-8")
        if excluded(path):
            continue
        file = root / path
        if not file.is_file() or file.is_symlink():
            continue
        data = file.read_bytes()
        if b"\0" in data[:8192]:
            continue  # binary
        result = transform_text(data, path, log)
        if result != data:
            changed.append(path)
            if not check:
                file.write_bytes(result)
        if ANY_OLD.search(raw):
            target = transform_text(path.encode("utf-8"), path, []).decode("utf-8")
            if target != path:
                moves.append((path, target))
    for source, target in moves:
        if (root / target).exists():
            if (root / source).exists():
                sys.exit(f"both {source} and {target} exist; resolve before renaming")
            continue
        if not check:
            (root / target).parent.mkdir(parents=True, exist_ok=True)
            git(root, "mv", source, target)
    for entry in log:
        print(entry)
    print(f"{'pending' if check else 'rewrote'}: {len(changed)} file(s), {len(moves)} rename(s)")
    for source, target in moves:
        print(f"  {source} -> {target}")
    if check:
        for path in changed:
            print(f"  pending: {path}")
    return bool(changed or moves)


def pin(root, name):
    raw = (root / "docs" / name).read_bytes()
    return len(raw), hashlib.sha256(raw).hexdigest()


def refresh_manifest(root):
    path = root / "docs/design_extensions_manifest.json"
    data = json.loads(path.read_text(encoding="utf-8"))
    # D399: the live spec (`"live": true`) is a living document, not pinned.
    entries = list(data.get("files", [])) + [entry for entry in data.get("approved_amendments", [])
                                             if not entry.get("live")]
    notes = [note for entry in data.get("approved_amendments", [])
             for note in entry.get("user_amendments", []) if "record" in note]
    updated = 0
    for entry, key in [(entry, "name") for entry in entries] + [(note, "record") for note in notes]:
        size, digest = pin(root, entry[key])
        if (entry.get("bytes"), entry.get("sha256")) != (size, digest):
            entry["bytes"], entry["sha256"] = size, digest
            updated += 1
    path.write_bytes((json.dumps(data, indent=2, ensure_ascii=False) + "\n").encode("utf-8"))
    print(f"manifest: {updated} pin(s) refreshed")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--check", action="store_true", help="report pending changes; exit 1 if any")
    mode.add_argument("--refresh-manifest", action="store_true", help="re-pin hashed design docs")
    args = parser.parse_args()
    root = Path(git(Path.cwd(), "rev-parse", "--show-toplevel").decode().strip())
    if args.refresh_manifest:
        refresh_manifest(root)
        return 0
    pending = rewrite(root, args.check)
    return 1 if args.check and pending else 0


if __name__ == "__main__":
    sys.exit(main())
