#!/usr/bin/env python3
"""Parse the Crux syntax corpus with the editor grammars and fail on any syntax error.

Tree-sitter (editors/tree-sitter-crux): every source must parse without ERROR or MISSING
nodes. Corpus:

* gate: examples/**/*.cx, tests/formatter/*.cx, accepted-program fixtures extracted
  from tests/test_compiler.py (string literals passed to the native/resources helpers in
  tests that never call reject), and the valid cases of docs/*_cases.json (archived
  syntax converted through tests/legacy_syntax.canonical_source).
* report only: every other Crux-looking string literal in tests/test_compiler.py. Many
  are deliberate compiler rejections, so their parse failures are listed, not gated.

With --compiler PATH (a built cruxc), extracted fixtures the compiler rejects with a
syntax diagnostic are moved out of the gate, and every other report-only fixture the
compiler parses is promoted into it.

Queries: every editors/tree-sitter-crux/queries/*.scm and editors/zed/languages/crux/*.scm
must compile against the grammar and capture something over the gated files.

The VS Code TextMate grammar is checked by editors/vscode (npm test) over the example and
formatter files; with --vscode the gated extracted fixtures are tokenized by it as well
(editors/vscode/test/check-grammar.mjs; needs `npm ci` in editors/vscode).

Requires `npm ci` in editors/tree-sitter-crux (local tree-sitter-cli) and a C compiler
that tree-sitter can find. Exit status: 0 pass, 1 grammar failures, 2 setup error (77 with
--skip-if-unavailable: the ctest `editor-grammars` reports missing npm dependencies as skipped,
unvalidated, never as a pass).
"""
from __future__ import annotations

import argparse
import ast
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
GRAMMAR = ROOT / "editors" / "tree-sitter-crux"
TESTS = ROOT / "tests"

# Compiler diagnostics that mean "this text is not valid syntax" (src/parser.cpp).
SYNTAX_CODES = {"E0003", "E0004", "E0006", "E0007", "E0100-lex", "E0106"}
VALID_CASE_STATUSES = {"run_success", "compile_success", "runtime_trap", "binding_success",
                       "header_and_manifest_success", "cache_contract_success"}
CRUX_LOOKING = re.compile(r"\b(fn|struct|enum|module)\b")
MODULE_HEADER = re.compile(r"\A(?:\s|//[^\n]*\n|/\*.*?\*/)*module\b", re.S)


SKIP_CODE = 77  # CTest SKIP_RETURN_CODE: missing npm dependencies are unvalidated, never a pass
skip_on_missing_setup = False


def missing_setup(message: str) -> None:
    """A tool the check needs is not installed: setup error (2), or a CTest skip (77)."""
    print(f"setup: {message}", file=sys.stderr)
    sys.exit(SKIP_CODE if skip_on_missing_setup else 2)


def tree_sitter_binary() -> Path:
    name = "tree-sitter.exe" if os.name == "nt" else "tree-sitter"
    binary = GRAMMAR / "node_modules" / "tree-sitter-cli" / name
    if not binary.exists():
        missing_setup(f"{binary} missing; run `npm ci` in {GRAMMAR}")
    return binary


def textmate_setup() -> str:
    """The node binary, after checking the VS Code grammar's npm dependencies are installed."""
    if not (ROOT / "editors" / "vscode" / "node_modules").exists():
        missing_setup("editors/vscode/node_modules missing; run `npm ci` in editors/vscode")
    node = shutil.which("node")
    if not node:
        missing_setup("node not found on PATH")
    return node


def literal_text(node: ast.AST) -> str | None:
    """Return a constant string expression (including `a + b` of constants)."""
    if isinstance(node, ast.Constant) and isinstance(node.value, str):
        return node.value
    if isinstance(node, ast.BinOp) and isinstance(node.op, ast.Add):
        left, right = literal_text(node.left), literal_text(node.right)
        if left is not None and right is not None:
            return left + right
    return None


def concat_constants(node: ast.AST) -> list[str]:
    """The constant runs of a `+` chain with runtime operands: `"a" + "b" + x + "c"` -> ["ab", "c"]."""
    leaves: list[ast.AST] = []

    def flatten(item: ast.AST) -> None:
        if literal_text(item) is None and isinstance(item, ast.BinOp) and isinstance(item.op, ast.Add):
            flatten(item.left)
            flatten(item.right)
        else:
            leaves.append(item)

    flatten(node)
    runs: list[str] = []
    current: str | None = None
    for leaf in leaves:
        text = literal_text(leaf)
        if text is None:
            if current is not None:
                runs.append(current)
            current = None
        else:
            current = text if current is None else current + text
    if current is not None:
        runs.append(current)
    return runs


def balanced(text: str) -> bool:
    """True when (), [] and {} pair up outside strings, char literals and comments."""
    closing = {")": "(", "]": "[", "}": "{"}
    stack: list[str] = []
    i = 0
    while i < len(text):
        c = text[i]
        if text.startswith("//", i):
            end = text.find("\n", i)
            i = len(text) if end < 0 else end
            continue
        if text.startswith("/*", i):
            end = text.find("*/", i + 2)
            if end < 0:
                return False
            i = end + 2
            continue
        if c in "\"'":
            i += 1
            while i < len(text) and text[i] != c and text[i] != "\n":
                i += 2 if text[i] == "\\" else 1
            if i >= len(text) or text[i] != c:
                return False
        elif c in "([{":
            stack.append(c)
        elif c in closing:
            if not stack or stack.pop() != closing[c]:
                return False
        i += 1
    return not stack


def compiler_test_fixtures() -> tuple[list[tuple[str, str]], list[tuple[str, str]]]:
    """Return (gate, report) lists of (label, source) from tests/test_compiler.py.

    The test module is read with `ast`, never imported (it consumes argv at import).
    """
    tree = ast.parse((TESTS / "test_compiler.py").read_text(encoding="utf-8"))
    gate: list[tuple[str, str]] = []
    report: list[tuple[str, str]] = []
    for function in ast.walk(tree):
        if not isinstance(function, ast.FunctionDef) or not function.name.startswith("test_"):
            continue
        calls = {node.func.attr for node in ast.walk(function)
                 if isinstance(node, ast.Call) and isinstance(node.func, ast.Attribute)}
        accepted = bool(calls & {"native", "resources"}) and "reject" not in calls
        seen: set[int] = set()
        index = 0
        for node in ast.walk(function):
            if id(node) in seen:
                continue
            text = literal_text(node)
            if text is None and isinstance(node, ast.BinOp) and isinstance(node.op, ast.Add):
                # A concatenation with a runtime part. A constant operand cut inside a bracket
                # (`"fn f() { " + body + " }"`) is a fragment; one whose brackets balance is a
                # whole source joined to a runtime prefix / suffix and stays a fixture (D230).
                for child in ast.walk(node):
                    seen.add(id(child))
                for part in concat_constants(node):
                    if not balanced(part) or not CRUX_LOOKING.search(part) or (
                            "{" not in part and ";" not in part):
                        continue
                    index += 1
                    label = f"tests/test_compiler.py::{function.name}#{index}"
                    (gate if accepted else report).append((label, part))
                continue
            if isinstance(node, ast.JoinedStr):
                # f-strings substitute runtime values; never treat their pieces as sources.
                for child in ast.walk(node):
                    seen.add(id(child))
                continue
            if text is None:
                continue
            for child in ast.walk(node):
                seen.add(id(child))
            if not CRUX_LOOKING.search(text) or ("{" not in text and ";" not in text):
                continue
            if not balanced(text):
                # A bracket-cut constant (`source.replace("fn main(): i32 {", ...)` arguments)
                # is a fragment, never a whole source: same rule as the concatenation parts.
                continue
            index += 1
            label = f"tests/test_compiler.py::{function.name}#{index}"
            (gate if accepted else report).append((label, text))
    return gate, report


def json_case_fixtures() -> list[tuple[str, str]]:
    sys.path.insert(0, str(TESTS))
    from legacy_syntax import canonical_source  # noqa: E402

    fixtures = []
    for document in sorted((ROOT / "docs").glob("*_cases.json")):
        data = json.loads(document.read_text(encoding="utf-8"))
        for case in data.get("cases", []):
            if case.get("expected", {}).get("status") not in VALID_CASE_STATUSES:
                continue
            for name, text in case.get("files", {}).items():
                if name.endswith((".crn", ".cx")):
                    label = f"docs/{document.name}::{case['id']}/{name}"
                    fixtures.append((label, canonical_source(text)))
    return fixtures


def compiler_verdict(compiler: Path, source: Path) -> str:
    """'valid', 'syntax', 'unsupported' or 'semantic' for one fixture."""
    result = subprocess.run([str(compiler), "check", str(source), "--format", "json"],
                            capture_output=True, text=True, encoding="utf-8", timeout=30)
    try:
        diagnostics = json.loads(result.stdout)["diagnostics"]
    except (ValueError, KeyError):
        return "semantic"
    # E0100 also means "unknown name"; only its lexer form is a syntax error.
    codes = {"E0100-lex" if d["code"] == "E0100" and "source character" in d.get("message", "")
             else d["code"] for d in diagnostics}
    if codes & SYNTAX_CODES:
        return "syntax"
    if "E0901" in codes:
        return "unsupported"
    return "valid" if result.returncode == 0 else "semantic"


def parse_all(binary: Path, files: list[Path]) -> dict[Path, str]:
    """Parse every file once; return {file: first ERROR/MISSING description}."""
    with tempfile.NamedTemporaryFile("w", suffix=".txt", delete=False, encoding="utf-8") as listing:
        listing.write("\n".join(str(f) for f in files))
    try:
        result = subprocess.run(
            [str(binary), "parse", "--paths", listing.name, "--quiet", "--json-summary"],
            cwd=GRAMMAR, capture_output=True, text=True, encoding="utf-8", timeout=600)
    finally:
        os.unlink(listing.name)
    start = result.stdout.find("{")
    if start < 0:
        sys.exit(f"setup: tree-sitter parse produced no summary (exit {result.returncode})\n"
                 f"{result.stderr.strip()}")
    summary = json.loads(result.stdout[start:])
    failures: dict[Path, str] = {}
    for entry in summary.get("parse_summaries", []):
        if not entry.get("successful", False):
            failures[Path(entry["file"]).resolve()] = "ERROR/MISSING"
    parsed = {Path(entry["file"]).resolve() for entry in summary.get("parse_summaries", [])}
    for file in files:
        if file.resolve() not in parsed:
            failures[file.resolve()] = "not parsed"
    return failures


def first_errors(binary: Path, file: Path, limit: int = 3) -> list[str]:
    """The first ERROR/MISSING nodes of one file's tree, for the failure report."""
    result = subprocess.run([str(binary), "parse", str(file)], cwd=GRAMMAR,
                            capture_output=True, text=True, encoding="utf-8", timeout=60)
    return [line.strip() for line in result.stdout.splitlines()
            if "(ERROR" in line or "(MISSING" in line][:limit]


def check_queries(binary: Path, files: list[Path]) -> list[str]:
    """Compile every editor query against the grammar and require at least one capture.

    Covers the tree-sitter queries and the Zed language queries (same grammar)."""
    queries = sorted((GRAMMAR / "queries").glob("*.scm"))
    queries += sorted((ROOT / "editors" / "zed" / "languages" / "crux").glob("*.scm"))
    with tempfile.NamedTemporaryFile("w", suffix=".txt", delete=False, encoding="utf-8") as listing:
        listing.write("\n".join(str(f) for f in files))
    problems = []
    try:
        for query in queries:
            result = subprocess.run([str(binary), "query", str(query), "--paths", listing.name],
                                    cwd=GRAMMAR, capture_output=True, text=True,
                                    encoding="utf-8", timeout=600)
            captures = result.stdout.count("capture:")
            label = query.relative_to(ROOT).as_posix()
            if result.returncode != 0:
                detail = (result.stderr.strip() or result.stdout.strip()).splitlines()[-2:]
                problems.append(f"{label}: query failed: {' '.join(detail)}")
            elif captures == 0:
                problems.append(f"{label}: no captures over the corpus")
            else:
                print(f"query {label}: {captures} captures")
    finally:
        os.unlink(listing.name)
    return problems


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--compiler", type=Path, help="cruxc used as a syntax-validity oracle")
    parser.add_argument("--verbose", action="store_true", help="list report-only failures")
    parser.add_argument("--extra", type=Path, nargs="*", default=[],
                        help="additional files that must parse cleanly (negative controls)")
    parser.add_argument("--vscode", action="store_true",
                        help="also tokenize the gated extracted fixtures with the VS Code grammar")
    parser.add_argument("--skip-if-unavailable", action="store_true",
                        help=f"exit {SKIP_CODE} (CTest skip) instead of 2 when npm dependencies are missing")
    args = parser.parse_args()
    global skip_on_missing_setup
    skip_on_missing_setup = args.skip_if_unavailable

    binary = tree_sitter_binary()
    if args.vscode:
        textmate_setup()
    files_gate = sorted(ROOT.glob("examples/**/*.cx")) + sorted(TESTS.glob("formatter/*.cx"))
    files_gate += [p.resolve() for p in args.extra]
    extracted_gate, extracted_report = compiler_test_fixtures()
    extracted_gate += json_case_fixtures()

    work = Path(tempfile.mkdtemp(prefix="crux-grammar-"))
    labels: dict[Path, str] = {}

    def materialize(fixtures: list[tuple[str, str]], kind: str) -> list[Path]:
        paths = []
        for number, (label, text) in enumerate(fixtures):
            if not MODULE_HEADER.match(text):
                # Test helpers prepend a module header (e.g. `resources`); so do we.
                text = "module fixture; " + text
            path = work / f"{kind}_{number:04}.cx"
            path.write_text(text, encoding="utf-8", newline="\n")
            labels[path.resolve()] = label
            paths.append(path)
        return paths

    gate_extracted = materialize(extracted_gate, "gate")
    report_extracted = materialize(extracted_report, "report")
    demoted: list[str] = []
    unsupported = 0
    if args.compiler:
        for path in gate_extracted[:]:
            if compiler_verdict(args.compiler, path) == "syntax":
                gate_extracted.remove(path)
                report_extracted.append(path)
                demoted.append(labels[path.resolve()])
        for path in report_extracted[:]:
            if labels[path.resolve()] in demoted:
                continue
            verdict = compiler_verdict(args.compiler, path)
            if verdict == "valid":
                report_extracted.remove(path)
                gate_extracted.append(path)
            elif verdict == "unsupported":
                unsupported += 1

    gate = files_gate + gate_extracted
    failures = parse_all(binary, gate + report_extracted)

    def name(path: Path) -> str:
        resolved = path.resolve()
        if resolved in labels:
            return labels[resolved]
        return (resolved.relative_to(ROOT) if resolved.is_relative_to(ROOT) else resolved).as_posix()

    gate_failures = [p for p in gate if p.resolve() in failures]
    report_failures = [p for p in report_extracted if p.resolve() in failures]
    print(f"tree-sitter-crux: {len(gate)} gated sources "
          f"({len(files_gate)} files, {len(gate_extracted)} extracted fixtures), "
          f"{len(gate_failures)} with ERROR/MISSING")
    print(f"report-only fixtures: {len(report_extracted)} parsed, "
          f"{len(report_failures)} with ERROR/MISSING (compiler rejections expected)")
    if args.compiler:
        print(f"compiler oracle: {len(demoted)} gated fixtures demoted as syntax errors, "
              f"{unsupported} report-only fixtures unsupported (E0901)")
    shown = gate_failures + (report_failures if args.verbose else [])
    for path in shown:
        kind = "FAIL" if path in gate_failures else "report"
        print(f"{kind} {name(path)}: {'; '.join(first_errors(binary, path))}")
        if path.resolve() in labels:
            print("    " + path.read_text(encoding="utf-8").replace("\n", "\n    ")[:600])
    query_problems = check_queries(binary, files_gate)
    for problem in query_problems:
        print(f"FAIL {problem}")
    textmate_failed = args.vscode and check_textmate(
        gate_extracted + [p.resolve() for p in args.extra])
    shutil.rmtree(work, ignore_errors=True)
    return 1 if gate_failures or query_problems or textmate_failed else 0


def check_textmate(files: list[Path]) -> bool:
    """Run the VS Code TextMate corpus check over `files` (plus its own corpus); True on failure."""
    script = ROOT / "editors" / "vscode" / "test" / "check-grammar.mjs"
    node = textmate_setup()
    with tempfile.NamedTemporaryFile("w", suffix=".txt", delete=False, encoding="utf-8") as listing:
        listing.write("\n".join(str(f) for f in files))
    try:
        result = subprocess.run([node, str(script), "--paths", listing.name], cwd=script.parent.parent,
                                capture_output=True, text=True, encoding="utf-8", timeout=600)
    finally:
        os.unlink(listing.name)
    print(result.stdout.rstrip())
    if result.returncode not in (0, 1):
        print(result.stderr.rstrip())
    return result.returncode != 0


if __name__ == "__main__":
    sys.exit(main())
