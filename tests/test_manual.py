"""Manual doc-test runner (docs/architecture/manual.md "Doc-test harness", D300-D302, D305).

Every ```crux fenced block in docs/manual/*.md is a test; the fence info string carries the mode:
  crux | crux compile            cruxc check: exit 0, no diagnostics
  crux run                       cruxc run: exit 0
  crux run expect-exit=N         cruxc run: exit N
  crux run expect-output         cruxc run: stdout == the next ```output block (exit 0)
  crux expect-error=CODE         cruxc check --format json: non-zero exit, CODE among diagnostics
  crux run expect-panic="TEXT"   cruxc run: non-zero exit, a stderr panic line `...:L:C: P000N: TEXT`
  crux ignore                    not run, counted
  vendor=LIB[,LIB...]            (run modes) the program links these vendored C libraries (lib/crux/vendor,
                                 vendored-c.md D-C32): a library not installed for this cruxc -> the block is
                                 only checked (cruxc check, clean), printed as a vendor skip with the reason;
                                 all installed -> it runs as usual. Without the attr a missing library fails.
  file=PATH                      multi-file group: back-to-back blocks with file= (only blank lines between)
                                 form one --module-root tree; the last block is the entry file and carries the
                                 mode; any prose or other fence between two file= blocks starts a new group
Bounds: TIMEOUT s per invocation, MAX_BLOCKS blocks and TOTAL_BUDGET s per run (a breach = one runner error).
Usage: test_manual.py CRUXC WORK_DIR [--docs DIR]   (exit 1 on any failure; WORK_DIR is wiped first)
       test_manual.py CRUXC WORK_DIR --doc-json FILE [--module-root DIR]
  --doc-json: the `@example` blocks of a `cruxc doc --format json` file (crux-doc.md "`@example` doc-tests",
  schema 1.1 `examples[]` on every module + item) run as single blocks; failures read `file.cx:LINE: mode: FAIL`.
  --module-root DIR: examples get `--module-root DIR`, so they can import the documented modules.
"""
from __future__ import annotations

import hashlib
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
import time
from dataclasses import dataclass, field
from pathlib import Path, PurePosixPath

ROOT = Path(__file__).resolve().parents[1]
TIMEOUT = 60  # per compiler / program invocation
# Whole-run bounds (hardening-debt manual runner line): a runaway docs tree (generated chapters, a
# fence-heavy page) fails as one runner error instead of running for hours. The manual has ~100 blocks.
MAX_BLOCKS = 5000
TOTAL_BUDGET = 1800  # seconds of wall time for all groups of one run
FENCE = re.compile(r"^(`{3,})\s*(.*?)\s*$")
RUN_ATTRS = ("expect-exit", "expect-output", "expect-panic")


@dataclass
class Block:
    chapter: str
    line: int
    attrs: dict[str, str | None]
    code: str
    expected_output: str | None = None
    prose_before: bool = False  # non-blank text or another fence since the previous crux block (ends a file= group)
    raw_attrs: str = ""  # doc-json: the example's fence attrs, parsed by run_doc_json
    error: str = ""  # manual: the attrs were rejected (the block is still counted, and fails)


@dataclass
class Report:
    blocks: int = 0
    passed: int = 0
    ignored: int = 0
    failed: int = 0  # blocks that failed (a failing file= group counts every block) + stray runner errors
    vendor_skipped: int = 0  # vendor= run blocks only checked: a vendored library is not installed
    failures: list[str] = field(default_factory=list)  # messages: one per failing group / block / runner error
    notes: list[str] = field(default_factory=list)  # vendor skips (printed, never a failure)

    def fail(self, message: str, count: int = 1) -> None:
        self.failures.append(message)
        self.failed += count

    def summary(self) -> str:
        return (f"{self.blocks} blocks, {self.passed} pass, {self.failed} fail, "
                f"{self.ignored} ignored, {self.vendor_skipped} vendor-skipped")


def parse_attrs(info: str) -> dict[str, str | None]:
    """Tokens after the leading `crux`; `key=value` (shell-style quotes) or bare flag. Unknown = ValueError."""
    attrs: dict[str, str | None] = {}
    for token in shlex.split(info):
        key, sep, value = token.partition("=")
        if key not in ("compile", "run", "ignore", "expect-output", "expect-exit", "expect-error", "expect-panic",
                       "file", "vendor"):
            raise ValueError(f"unknown attribute {key!r}")
        needs = key in ("expect-exit", "expect-error", "expect-panic", "file", "vendor")
        if needs and not sep:
            raise ValueError(f"attribute {key} needs =VALUE")
        if not needs and sep:
            raise ValueError(f"attribute {key} takes no value")
        if key in attrs:
            raise ValueError(f"duplicate attribute {key}")
        attrs[key] = value if sep else None
    return attrs


def parse_chapter(path: Path) -> tuple[list[Block], list[str]]:
    """Fenced blocks of one chapter (line by line, no Markdown library) + runner errors."""
    blocks: list[Block] = []
    errors: list[str] = []
    pending_output: Block | None = None  # a crux block still waiting for its ```output block
    lines = path.read_text(encoding="utf-8").splitlines()
    i = 0
    name = path.name
    gap = False  # text seen since the previous crux block
    while i < len(lines):
        match = FENCE.match(lines[i])
        if not match:
            gap = gap or bool(lines[i].strip())
            i += 1
            continue
        ticks, info = match.group(1), match.group(2)
        start = i + 1  # 1-based line of the opening fence
        body: list[str] = []
        i += 1
        while i < len(lines) and not re.fullmatch(r"`{%d,}\s*" % len(ticks), lines[i]):
            body.append(lines[i])
            i += 1
        if i >= len(lines):
            errors.append(f"{name}:{start}: runner: unterminated code fence")
        i += 1
        words = info.split(None, 1)
        lang = words[0] if words else ""
        if lang == "crux":
            if pending_output is not None:
                errors.append(f"{name}:{pending_output.line}: runner: expect-output block has no ```output block")
                pending_output = None
            code = "\n".join(body) + "\n"
            try:
                attrs = parse_attrs(words[1] if len(words) > 1 else "")
            except ValueError as error:
                # a rejected block is still a block (counted, fails) and ends a file= group
                blocks.append(Block(name, start, {}, code, prose_before=True, error=str(error)))
                gap = True
                continue
            block = Block(name, start, attrs, code, prose_before=gap)
            blocks.append(block)
            gap = False
            if "expect-output" in attrs:
                pending_output = block
        elif lang == "output":
            gap = True
            if pending_output is None:
                errors.append(f"{name}:{start}: runner: ```output block without a preceding expect-output block")
            else:
                pending_output.expected_output = "\n".join(body)
                pending_output = None
        else:
            gap = True  # other fences are tolerated (also between a block and its output) but end a file= group
    if pending_output is not None:
        errors.append(f"{name}:{pending_output.line}: runner: expect-output block has no ```output block")
    return blocks, errors


def mode_of(attrs: dict[str, str | None]) -> str:
    """check | error | run | ignore; ValueError on a contradictory attribute set."""
    if "vendor" in attrs and not ("run" in attrs or any(k in attrs for k in RUN_ATTRS)):
        raise ValueError("vendor= needs a run mode (run / expect-exit / expect-output / expect-panic)")
    modes = [k for k in attrs if k not in ("file", "compile", "ignore", "vendor")]
    if "compile" in attrs and modes:
        raise ValueError(f"compile cannot combine with {' / '.join(modes)}")
    if "ignore" in attrs:
        if modes or "compile" in attrs:
            others = " / ".join(k for k in attrs if k not in ("file", "ignore"))
            raise ValueError(f"ignore cannot combine with {others}")
        return "ignore"
    if "expect-error" in attrs:
        if "run" in attrs or any(k in attrs for k in RUN_ATTRS):
            raise ValueError("expect-error cannot combine with run / expect-exit / expect-output / expect-panic")
        return "error"
    if "run" in attrs or any(k in attrs for k in RUN_ATTRS):
        if sum(k in attrs for k in RUN_ATTRS) > 1:
            raise ValueError("at most one of expect-exit / expect-output / expect-panic")
        return "run"
    return "check"


def safe_relative(text: str) -> str | None:
    path = PurePosixPath(text.replace("\\", "/"))
    if path.is_absolute() or ".." in path.parts or not path.parts or ":" in text:
        return None
    return str(path)


def vendor_root(cruxc: str) -> Path:
    """The vendored-C root this cruxc links from (src/codegen/link.cpp vendor_root, D-GX.75):
    $CRUX_INTERNAL_VENDOR_ROOT, else <prefix>/lib/crux/vendor when present, else <exe dir>/vendor-stage
    when present, else the installed path."""
    override = os.environ.get("CRUX_INTERNAL_VENDOR_ROOT")
    if override:
        return Path(override)
    exe = Path(shutil.which(cruxc) or cruxc).resolve()
    installed = exe.parent.parent / "lib" / "crux" / "vendor"
    if installed.is_dir():
        return installed
    staged = exe.parent / "vendor-stage"
    return staged if staged.is_dir() else installed


def invoke(cruxc: list[str], args: list[str], cwd: Path) -> subprocess.CompletedProcess:
    # stdin = DEVNULL: a run block that reads stdin sees end of input, never the caller's terminal.
    return subprocess.run([*cruxc, *args], cwd=cwd, capture_output=True, text=True, encoding="utf-8",
                          errors="replace", timeout=TIMEOUT, stdin=subprocess.DEVNULL)


def check_block(cruxc: list[str], mode: str, block: Block, entry: str, extra: list[str], cwd: Path,
                cache: Path) -> str | None:
    """None = pass, else a failure reason. `block` carries the mode attrs."""
    attrs = block.attrs
    common = [entry, "--cache-root", str(cache), *extra]
    try:
        if mode in ("check", "error"):
            result = invoke(cruxc, ["check", *common, "--format", "json"], cwd)
            try:
                document = json.loads(result.stdout)
                codes = [d.get("code") for d in document.get("diagnostics", [])]
            except (json.JSONDecodeError, AttributeError):
                return f"check printed no JSON (exit {result.returncode}): {result.stderr.strip()[:200]}"
            if mode == "check":
                if result.returncode != 0 or codes:
                    return f"expected clean check, got exit {result.returncode} diagnostics {codes}"
                return None
            want = attrs["expect-error"]
            if result.returncode == 0:
                return f"expected error {want}, check passed"
            if want not in codes:
                return f"expected error {want}, got diagnostics {codes}"
            return None
        result = invoke(cruxc, ["run", *common], cwd)
    except subprocess.TimeoutExpired:
        return f"timed out after {TIMEOUT}s"
    except OSError as error:
        return f"cannot run compiler: {error}"
    if "expect-panic" in attrs:
        want = attrs["expect-panic"]
        if result.returncode == 0:
            return f"expected panic {want!r}, exit 0"
        # the panic line = `FILE:LINE:COL: P000N: TEXT`; a compile diagnostic that merely contains the text
        # (or a program writing it to stderr) is not a panic
        if not re.search(r"^.*:\d+:\d+: P\d{4}: " + re.escape(want or ""), result.stderr, re.MULTILINE):
            return f"expected panic {want!r}, stderr: {result.stderr.strip()[:200]!r}"
        return None
    if "expect-exit" in attrs:
        try:
            want_exit = int(attrs["expect-exit"] or "")
        except ValueError:
            return f"expect-exit={attrs['expect-exit']!r} is not an integer"
        if result.returncode != want_exit:
            return f"expected exit {want_exit}, got {result.returncode}: {result.stderr.strip()[:200]!r}"
        return None
    if result.returncode != 0:
        return f"expected exit 0, got {result.returncode}: {result.stderr.strip()[:200]!r}"
    if "expect-output" in attrs:
        actual = result.stdout.replace("\r\n", "\n").rstrip("\n")
        expected = (block.expected_output or "").replace("\r\n", "\n").rstrip("\n")
        if actual != expected:
            return f"stdout mismatch: expected {expected!r}, got {actual!r}"
    return None


class Bounds:
    """MAX_BLOCKS / TOTAL_BUDGET for one run: `over()` reports the first breach once, then stays True."""

    def __init__(self, report: Report) -> None:
        self.report = report
        self.start = time.monotonic()
        self.tripped = False

    def over(self, where: str) -> bool:
        if not self.tripped:
            if self.report.blocks > MAX_BLOCKS:
                self.report.fail(f"{where}: runner: more than {MAX_BLOCKS} blocks; stopped")
                self.tripped = True
            elif time.monotonic() - self.start > TOTAL_BUDGET:
                self.report.fail(f"{where}: runner: total time budget {TOTAL_BUDGET}s exceeded; stopped")
                self.tripped = True
        return self.tripped


def shard_chapters(chapters: list[Path]) -> list[Path]:
    """CRUX_TEST_SHARD=i/n (ctest manual-doctest-<i>, T2 D-T2.3): this shard's chapters. Chapters are dealt
    largest first (```crux fence count) round robin, so the n shards together check each chapter once and
    split the blocks about evenly; unset = every chapter."""
    spec = os.environ.get("CRUX_TEST_SHARD")
    if not spec:
        return chapters
    try:
        index, count = (int(part) for part in spec.split("/"))
    except ValueError:
        raise SystemExit(f"CRUX_TEST_SHARD={spec!r}: want i/n")
    if count < 1 or not 0 <= index < count:
        raise SystemExit(f"CRUX_TEST_SHARD={spec!r}: want 0 <= i < n")
    weight = {path: path.read_text(encoding="utf-8").count("```crux") for path in chapters}
    dealt = sorted(chapters, key=lambda path: (-weight[path], path.name))
    return sorted(dealt[index::count])


def run_docs(docs: Path, cruxc: list[str], work: Path) -> Report:
    report = Report()
    shutil.rmtree(work, ignore_errors=True)
    cache = work / "cache"
    cache.mkdir(parents=True)
    bounds = Bounds(report)
    for chapter in shard_chapters(sorted(docs.glob("*.md"))):
        if bounds.over(chapter.name):
            break
        blocks, errors = parse_chapter(chapter)
        for error in errors:
            report.fail(error)
        report.blocks += len(blocks)
        index = 0
        while index < len(blocks) and not bounds.over(chapter.name):
            # a group = maximal run of back-to-back blocks carrying file= (only blank lines between them; any
            # prose or other fence starts a new group); otherwise a single block
            end = index + 1
            if "file" in blocks[index].attrs:
                while end < len(blocks) and "file" in blocks[end].attrs and not blocks[end].prose_before:
                    end += 1
            group = blocks[index:end]
            index = end
            if group[-1].error:
                report.fail(f"{group[-1].chapter}:{group[-1].line}: runner: {group[-1].error}")
                continue
            reason = run_group(group, cruxc, work, cache, report)
            if reason:
                last = group[-1]
                report.fail(f"{last.chapter}:{last.line}: {describe(last)}: FAIL {reason}", len(group))
            elif "ignore" not in group[-1].attrs:
                report.passed += len(group)
    return report


def describe(block: Block) -> str:
    return " ".join(f"{k}={v}" if v is not None else k for k, v in block.attrs.items()) or "compile"


def run_group(group: list[Block], cruxc: list[str], work: Path, cache: Path, report: Report,
              module_root: Path | None = None) -> str | None:
    last = group[-1]
    multi = "file" in last.attrs
    try:
        mode = mode_of(last.attrs)
        for block in group[:-1]:
            if any(k not in ("file", "compile") for k in block.attrs):
                raise ValueError("only the last block of a file= group carries a mode")
    except ValueError as error:
        return str(error)
    if mode == "ignore":
        report.ignored += len(group)
        return None
    if "vendor" in last.attrs:
        libs = [lib for lib in (last.attrs["vendor"] or "").split(",") if lib]
        if not libs or any(not re.fullmatch(r"[a-z0-9][a-z0-9_-]*", lib) for lib in libs):
            return f"vendor={last.attrs['vendor']!r}: want LIB[,LIB...] (lowercase library names)"
        root = vendor_root(cruxc[0])
        missing = [lib for lib in libs if not (root / lib / "DEPS").is_file()]
        if missing:
            mode = "check"  # the link needs the archives; type-check what is there
            report.vendor_skipped += len(group)
            report.notes.append(f"{last.chapter}:{last.line}: vendor skip: run needs vendored "
                                f"{', '.join(missing)}, not installed under {root}; checked only")
    # a manual chapter -> its stem; a doc-json source file -> a short hash of its whole path (deep std
    # paths stay under MAX_PATH; `a/b.cx` and `a_b.cx` never share a directory)
    if last.chapter.endswith(".md"):
        place = Path(last.chapter).stem
    else:
        place = "doc-" + hashlib.sha1(last.chapter.encode("utf-8")).hexdigest()[:12]
    chapter_dir = work / place / str(last.line)
    chapter_dir.mkdir(parents=True, exist_ok=True)
    entry = "main.cx"
    extra: list[str] = []
    seen: set[str] = set()
    for block in group:
        name = "main.cx"
        if multi:
            name = safe_relative(block.attrs["file"] or "")
            if name is None:
                return f"bad file= path {block.attrs['file']!r}"
            if name.casefold() in seen:  # the later block would silently overwrite the earlier one
                return f"duplicate file= path {block.attrs['file']!r} in one group"
            seen.add(name.casefold())
        target = chapter_dir / name
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(block.code, encoding="utf-8", newline="\n")
        entry = name
    if multi:
        extra = ["--module-root", str(chapter_dir)]
    elif module_root is not None:
        extra = ["--module-root", str(module_root)]
    return check_block(cruxc, mode, last, str(chapter_dir / entry), extra, chapter_dir, cache)


def doc_examples(document: dict) -> list[Block]:
    """Every `examples[]` entry of the modules + items of a doc JSON document, in file order."""
    blocks: list[Block] = []
    for module in document.get("modules", []):
        for owner in [module, *module.get("items", [])]:
            for example in owner.get("examples", []):
                blocks.append(Block(str(example["file"]), int(example["line"]), {}, str(example["code"]),
                                    example.get("output"), raw_attrs=str(example.get("attrs", ""))))
    return blocks


def run_doc_json(path: Path, cruxc: list[str], work: Path, module_root: Path | None = None) -> Report:
    report = Report()
    shutil.rmtree(work, ignore_errors=True)
    cache = work / "cache"
    cache.mkdir(parents=True)
    try:
        blocks = doc_examples(json.loads(path.read_text(encoding="utf-8")))
    except (OSError, ValueError, KeyError, TypeError, AttributeError) as error:
        report.fail(f"{path.name}: runner: unreadable doc JSON: {error}")
        return report
    bounds = Bounds(report)
    for block in blocks:
        report.blocks += 1
        if bounds.over(path.name):
            break
        try:
            block.attrs = parse_attrs(block.raw_attrs)
            if "file" in block.attrs:
                raise ValueError("file= groups are manual-only; an example is one file")
        except ValueError as error:
            report.fail(f"{block.chapter}:{block.line}: runner: {error}")
            continue
        if "expect-output" in block.attrs and block.expected_output is None:
            report.fail(f"{block.chapter}:{block.line}: runner: expect-output example has no ```output block")
            continue
        reason = run_group([block], cruxc, work, cache, report, module_root)
        if reason:
            report.fail(f"{block.chapter}:{block.line}: {describe(block)}: FAIL {reason}")
        elif "ignore" not in block.attrs:
            report.passed += 1
    return report


def main(argv: list[str]) -> int:
    args = list(argv[1:])
    docs = ROOT / "docs" / "manual"
    doc_json: Path | None = None
    module_root: Path | None = None
    values: dict[str, Path] = {}
    for option in ("--docs", "--doc-json", "--module-root"):
        if option in args:
            position = args.index(option)
            if position + 1 >= len(args):
                print(f"missing value after {option}", file=sys.stderr)
                print(__doc__, file=sys.stderr)
                return 2
            values[option] = Path(args[position + 1])
            del args[position:position + 2]
    docs = values.get("--docs", docs)
    doc_json = values.get("--doc-json")
    module_root = values.get("--module-root")
    if module_root is not None and doc_json is None:
        print("--module-root needs --doc-json", file=sys.stderr)
        return 2
    if len(args) != 2:
        print(__doc__, file=sys.stderr)
        return 2
    if doc_json is not None:
        report = run_doc_json(doc_json, [args[0]], Path(args[1]), module_root)
    else:
        report = run_docs(docs, [args[0]], Path(args[1]))
    for note in report.notes:
        print(note)
    for failure in report.failures:
        print(failure)
    print(report.summary())
    return 1 if report.failures else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
