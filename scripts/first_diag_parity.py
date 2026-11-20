"""First-diagnostic parity between two compilers (editor-tooling-r3.md D202).

  first_diag_parity.py OLD NEW [--corpus DIR ...] [--scratch DIR] [--jobs N]

Every fixture OLD rejects must give the same first diagnostic (code, file, start_byte, end_byte)
and status under NEW. Fixtures:
  - each */main.cx directory under every --corpus DIR (a test_compiler.py run leaves one
    directory per fixture in <work>/run-*/; a frozen ir_snapshot corpus works too);
  - every case of docs/conformance_cases.json, docs/syntax_adjustment_cases.json and
    docs/c_interop_cases.json, materialized under --scratch (legacy sources adapted the way
    tests/test_compiler.py adapts them).
Both compilers run `check <main> --format json` with the fixture directory as cwd. Prints one
line per difference and a summary; exit 1 on any difference.
"""
import argparse
import json
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tests"))
from legacy_syntax import canonical_source  # noqa: E402

CASE_FILES = ["conformance_cases.json", "syntax_adjustment_cases.json", "c_interop_cases.json"]


def corpus_fixtures(corpus):
    found = []
    for main in sorted(corpus.rglob("main.cx")):
        if ".crux" in main.parent.parts:
            continue
        found.append(main)
    return found


def case_fixtures(scratch):
    found = []
    for name in CASE_FILES:
        data = json.loads((ROOT / "docs" / name).read_text(encoding="utf-8"))
        for case in data["cases"]:
            folder = scratch / name.removesuffix(".json") / case["id"]
            folder.mkdir(parents=True, exist_ok=True)
            entry = None
            for file, content in case["files"].items():
                path = folder / file
                path.parent.mkdir(parents=True, exist_ok=True)
                if file.endswith((".crn", ".cx")):
                    path = path.with_suffix(".cx")
                    content = canonical_source(content)
                    if entry is None or path.stem == "main":
                        entry = path
                path.write_text(content, encoding="utf-8")
            if entry is not None:
                found.append(entry)
    return found


def first(compiler, main):
    try:
        run = subprocess.run([str(compiler), "check", main.name, "--format", "json"],
                             cwd=main.parent, capture_output=True, text=True,
                             encoding="utf-8", errors="replace", timeout=60)
    except subprocess.TimeoutExpired:
        return {"status": "timeout"}
    try:
        data = json.loads(run.stdout)
    except ValueError:
        return {"status": f"no-json rc={run.returncode}"}
    result = {"status": data.get("status"), "rc": run.returncode}
    diagnostics = data.get("diagnostics") or []
    if diagnostics:
        span = diagnostics[0].get("primary_span") or {}
        result["first"] = (diagnostics[0].get("code"), span.get("file"), span.get("start_byte"),
                           span.get("end_byte"))
    result["count"] = len(diagnostics)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("old", type=Path)
    parser.add_argument("new", type=Path)
    parser.add_argument("--corpus", type=Path, action="append", default=[])
    parser.add_argument("--scratch", type=Path)
    parser.add_argument("--jobs", type=int, default=8)
    args = parser.parse_args()
    scratch = args.scratch or Path(tempfile.mkdtemp(prefix="first-diag-"))
    if args.scratch and scratch.exists():
        shutil.rmtree(scratch)
    scratch.mkdir(parents=True, exist_ok=True)
    fixtures = case_fixtures(scratch)
    for corpus in args.corpus:
        fixtures += corpus_fixtures(corpus.resolve())

    def compare(main):
        old = first(args.old.resolve(), main)
        if old["status"] in ("success", None) or old.get("rc") == 0:
            return main, None, False
        new = first(args.new.resolve(), main)
        same = old.get("first") == new.get("first") and old["status"] == new["status"]
        return main, (old, new), same

    rejected = diffs = more = 0
    with ThreadPoolExecutor(args.jobs) as pool:
        for main, pair, same in pool.map(compare, fixtures):
            if pair is None:
                continue
            rejected += 1
            old, new = pair
            if not same:
                diffs += 1
                print(f"DIFF {main}: old {old.get('status')} {old.get('first')} "
                      f"new {new.get('status')} {new.get('first')}")
            elif new.get("count", 0) > old.get("count", 0):
                more += 1
    print(f"first_diag_parity: {len(fixtures)} fixtures, {rejected} rejected by old, "
          f"{diffs} diffs, {more} with more diagnostics under new")
    if not args.scratch:
        shutil.rmtree(scratch, ignore_errors=True)
    return 1 if diffs else 0


if __name__ == "__main__":
    sys.exit(main())
