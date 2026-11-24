"""Language-server latency bench (editor-tooling-r3.md "Measure first", D209 / D210).

Drives `crux lsp --stdio` over real pipes on three cases and writes one JSON file:
  10k / 100k  scripts/gen_project.py --seed 1 projects; the active document is the mid-DAG module
              (import height = max height // 2, lowest unit index), opened inside its package.
  std         examples/imports/main.cx (imports examples/imports/kit/*.cx).

Per case (wall ms, measured at the client, request -> response):
  cold_first_diagnostics  spawn + initialize + didOpen -> first publishDiagnostics (--starts runs)
  hover / definition / completion   --samples identifier positions spread evenly over the active
                          document (completion: probe re-analysis of the word at the position, D207)
  document_symbol / formatting   --samples repeats
  edit_diagnostics        --edits non-import didChange edits (indent a body line, then undo) ->
                          publishDiagnostics of that version
plus `crux/stats` (deterministic counters; the server runs with crux.testing) and the server's
peak RSS. Budgets are judged at phase ends only (D210), by --check (below). R3c rows: signature_help,
highlight, references, prepare_rename (same positions), semantic_tokens_full / _range (50 lines),
inlay_hints (whole doc), workspace_index_warm (initialize -> crux/stats workspace_fresh, one sample per
start + the measured run). C bench 3 rows: import_set_change (--edits didChange adding / removing an unused
`import` of a lower same-package module -> that version's diagnostics), semantic_tokens_full_2k / _range_2k
(a generated 2000-line module opened beside the active doc), importing_docs_refresh (--edits didChange of an
open module the active doc imports -> the active doc's next publishDiagnostics).

Timing on a shared host (memory `shared-bench-host`): pass --lease to hold the host lease
(scripts/host_lease.py) for the timed block; it is renewed before every case (yielding to a waiter).

Usage: lsp_bench.py --crux PATH [--cases 10k,100k,std] [--work DIR] [--out FILE]
                    [--samples N] [--edits N] [--starts N] [--build LABEL]
                    [--lease PATH --lease-owner NAME] [--check benchmarks/budgets.json] [--no-prewarm]
       lsp_bench.py --check benchmarks/budgets.json --from REPORT   (judge a saved report)
--no-prewarm: initialize with crux.prewarm false (the A/B base of the D341 idle prewarm; default on, as
an editor runs the server).
--check judges the budget case's p95 rows + peak RSS against budgets.json `lsp` (D209); exit 1 on a miss.
"""
import argparse
import contextlib
import datetime
import json
import math
import os
from pathlib import Path
import platform
import queue
import re
import shutil
import subprocess
import sys
import threading
import time
from urllib.parse import quote

ROOT = Path(__file__).resolve().parents[1]
SCHEMA = "crux-lsp-bench/1"
TIMEOUT_S = 600
# importing_docs_refresh relies on the server re-publishing the active doc when a module it imports
# is opened or edited (importer restale, R3c.2); a server that stops doing so fails this fast, not at
# TIMEOUT_S. The D209 budget is 1 s, so 60 s only trips on a missing republish.
REPUBLISH_S = 60
SHUTDOWN_S = 30  # shutdown hang guard; test_lsp_incremental.py scales it by host load
KEYWORDS = {
    "module", "import", "as", "pub", "fn", "let", "var", "const", "struct", "enum", "type", "return",
    "if", "else", "while", "match", "true", "false", "self", "from", "break", "continue", "and", "or",
    "not", "for", "in", "defer", "unsafe",
}


# ----- pure helpers (unit-tested by tests/test_lsp_bench.py) -----
LEASE_MINUTES = 30


def percentile(samples, fraction):
    """Nearest-rank percentile of a non-empty list."""
    ordered = sorted(samples)
    rank = max(1, math.ceil(fraction * len(ordered)))
    return ordered[rank - 1]


def summary(samples):
    if not samples:
        return {"n": 0}
    return {"n": len(samples), "p50": round(percentile(samples, 0.5), 3),
            "p95": round(percentile(samples, 0.95), 3), "max": round(max(samples), 3),
            "samples": [round(s, 3) for s in samples]}


def lsp_position(text, offset):
    """UTF-16 LSP position of a character offset."""
    before = text[:offset]
    line = before.count("\n")
    prefix = before[before.rfind("\n") + 1:]
    return {"line": line, "character": len(prefix.encode("utf-16-le")) // 2}


def identifier_offsets(text, count):
    """`count` identifier offsets (middle of the name) spread evenly over the text, keywords and
    comments skipped; deterministic."""
    code = re.sub(r"//[^\n]*", lambda m: " " * len(m.group(0)), text)
    found = [m.start() + len(m.group(0)) // 2 for m in re.finditer(r"\b[A-Za-z_][A-Za-z0-9_]*\b", code)
             if m.group(0) not in KEYWORDS]
    if len(found) <= count:
        return found
    step = len(found) / count
    return [found[int(i * step)] for i in range(count)]


def import_heights(modules):
    """{name: longest import chain below it} for {name: [imported names]} (names absent from the
    map are leaves)."""
    heights = {}

    def height(name, trail=()):
        if name in heights:
            return heights[name]
        if name in trail:
            raise ValueError(f"import cycle through {name}")
        below = [height(child, trail + (name,)) for child in modules.get(name, []) if child in modules]
        heights[name] = 1 + max(below) if below else 0
        return heights[name]

    for name in modules:
        height(name)
    return heights


def mid_dag_module(modules):
    heights = import_heights(modules)
    target = max(heights.values()) // 2
    return min((name for name, h in heights.items() if h == target), key=lambda n: (len(n), n))


def body_line(text):
    """Index of a line inside a fn body (the last `return`), for non-import edits."""
    lines = text.split("\n")
    for index in range(len(lines) - 1, -1, -1):
        if lines[index].lstrip().startswith("return "):
            return index
    raise ValueError("no return line to edit")


def import_line(text):
    """Index of the line after the last top-level `import`, where the import-set edit goes."""
    lines = text.split("\n")
    found = [index for index, line in enumerate(lines) if line.startswith("import ")]
    if not found:
        raise ValueError("no import line")
    return found[-1] + 1


def spare_import(modules, paths, active):
    """A same-package module `active` does not import and that cannot import it (lower import
    height, so no cycle): the import-set change row adds / removes `import <it>;`. None when none."""
    heights = import_heights(modules)
    below = sorted((name for name, h in heights.items()
                    if h < heights[active] and name not in modules[active] and name != active
                    and paths[name].parent == paths[active].parent), key=lambda n: (len(n), n))
    return f"import {below[0]};" if below else None


def tokens_2k_text(lines=2000):
    """A valid `lines`-line module for the D209 "semantic tokens, full 2k-line file" row: 5-line
    functions (params, a let, arithmetic, a call) so each line carries identifier tokens."""
    out = ["module bench_tokens_2k;", ""]
    index = 0
    while len(out) + 5 <= lines:
        callee = f"t{index - 1}(a, c)" if index else "a"
        out += [f"fn t{index}(a: i32, b: i32): i32 {{", f"    let c = a + b * {index % 7};",
                f"    return c - {callee};", "}", ""]
        index += 1
    out += [""] * (lines - len(out))
    return "\n".join(out)


# ----- cases -----
def uri(path):
    text = Path(path).resolve().as_posix()
    return "file://" + ("" if text.startswith("/") else "/") + quote(text, safe="/:")


def generated_case(size, work, crux):
    out = Path(work) / f"gen-{size}"
    # A project left by an older generator (other FORMAT_VERSION) is stale: regenerate it.
    if str(ROOT / "scripts") not in sys.path:
        sys.path.insert(0, str(ROOT / "scripts"))
    import gen_project
    with contextlib.suppress(OSError, ValueError, KeyError):
        if json.loads((out / "project.json").read_text())["format_version"] != gen_project.FORMAT_VERSION:
            shutil.rmtree(out)
    if not (out / "project.json").is_file():
        subprocess.run([sys.executable, str(ROOT / "scripts" / "gen_project.py"), "--size", size, "--seed", "1",
                        "--out", str(out)], check=True, stdout=subprocess.DEVNULL, timeout=TIMEOUT_S)
    # The server never prepares dependencies (like `crux check`): lock each package once
    # (path dependencies only, offline), so cross-package imports resolve.
    for manifest in sorted((out / "crux").glob("*/crux.toml")):
        if not (manifest.parent / "crux.lock").is_file():
            subprocess.run([str(crux), "fetch"], cwd=manifest.parent, check=True, stdout=subprocess.DEVNULL,
                           timeout=TIMEOUT_S)
    files = sorted((out / "crux").glob("*/src/*.cx"))
    modules, paths = {}, {}
    for path in files:
        if not path.stem.startswith("unit"):
            continue
        text = path.read_text(encoding="utf-8")
        modules[path.stem] = re.findall(r"^import (?:\w+::)?(unit\d+);", text, flags=re.M)
        paths[path.stem] = path
    active = mid_dag_module(modules)
    # The importing-docs row opens one module the active doc imports (same package first) and edits it.
    imported = sorted((name for name in modules[active] if name in paths),
                      key=lambda n: (paths[n].parent != paths[active].parent, len(n), n))
    return {"case": size, "root": out / "crux", "active": paths[active], "files": len(files),
            "spare_import": spare_import(modules, paths, active),
            "imported": paths[imported[0]] if imported else None}


def std_case(work):
    del work
    root = ROOT / "examples" / "imports"
    return {"case": "std", "root": root, "active": root / "main.cx", "files": len(list(root.rglob("*.cx"))),
            "spare_import": "import kit::collection;", "imported": root / "graphics.cx"}


# ----- client -----
class Server:
    def __init__(self, crux, cwd, env=None):
        """`env`: extra environment variables for the server process."""
        self.process = subprocess.Popen([str(crux), "lsp", "--stdio"], stdin=subprocess.PIPE,
                                        stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, cwd=cwd,
                                        env={**os.environ, **env} if env else None)
        self.inbox = queue.Queue()
        self.next_id = 0
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        stream = self.process.stdout
        try:
            while True:
                length = None
                while True:
                    line = stream.readline()
                    if not line:
                        self.inbox.put(None)
                        return
                    if line == b"\r\n":
                        break
                    name, _, value = line.decode().partition(":")
                    if name.lower() == "content-length":
                        length = int(value)
                self.inbox.put(json.loads(stream.read(length)))
        except (OSError, ValueError):
            self.inbox.put(None)

    def send(self, message):
        body = json.dumps(message).encode()
        self.process.stdin.write(b"Content-Length: %d\r\n\r\n" % len(body) + body)
        self.process.stdin.flush()

    def notify(self, method, params):
        self.send({"jsonrpc": "2.0", "method": method, "params": params})

    def wait(self, predicate, timeout=TIMEOUT_S):
        deadline = time.monotonic() + timeout
        while True:
            try:
                message = self.inbox.get(timeout=max(0.0, deadline - time.monotonic()))
            except queue.Empty:
                raise RuntimeError("timed out waiting for the server") from None
            if message is None:
                raise RuntimeError("server closed its output")
            if predicate(message):
                return message

    def request(self, method, params, refusal_ok=False):
        self.next_id += 1
        ident = self.next_id
        self.send({"jsonrpc": "2.0", "id": ident, "method": method, "params": params})
        response = self.wait(lambda m: m.get("id") == ident and "method" not in m)
        if "error" in response and not refusal_ok:
            raise RuntimeError(f"{method}: {response['error']}")
        return response.get("result")

    def diagnostics(self, document_uri, version):
        return self.wait(lambda m: m.get("method") == "textDocument/publishDiagnostics"
                         and m["params"]["uri"] == document_uri and m["params"].get("version") == version)

    def peak_rss_mib(self):
        return peak_rss_mib(self.process.pid)

    def stop(self):
        with contextlib.suppress(OSError, RuntimeError):
            self.request("shutdown", None)
            self.notify("exit", None)
        try:
            self.process.wait(timeout=SHUTDOWN_S)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait()


def peak_rss_mib(pid):
    """Peak resident set of a live process in MiB, or None when the platform gives no way."""
    if os.name == "nt":
        import ctypes
        from ctypes import wintypes

        class Counters(ctypes.Structure):
            _fields_ = [("cb", wintypes.DWORD), ("PageFaultCount", wintypes.DWORD),
                        ("PeakWorkingSetSize", ctypes.c_size_t), ("WorkingSetSize", ctypes.c_size_t),
                        ("QuotaPeakPagedPoolUsage", ctypes.c_size_t), ("QuotaPagedPoolUsage", ctypes.c_size_t),
                        ("QuotaPeakNonPagedPoolUsage", ctypes.c_size_t),
                        ("QuotaNonPagedPoolUsage", ctypes.c_size_t), ("PagefileUsage", ctypes.c_size_t),
                        ("PeakPagefileUsage", ctypes.c_size_t)]

        kernel = ctypes.WinDLL("kernel32", use_last_error=True)
        psapi = ctypes.WinDLL("psapi", use_last_error=True)
        kernel.OpenProcess.restype = wintypes.HANDLE
        handle = kernel.OpenProcess(0x0400 | 0x0010, False, pid)
        if not handle:
            return None
        try:
            counters = Counters()
            counters.cb = ctypes.sizeof(Counters)
            if not psapi.GetProcessMemoryInfo(handle, ctypes.byref(counters), counters.cb):
                return None
            return round(counters.PeakWorkingSetSize / (1024 * 1024), 1)
        finally:
            kernel.CloseHandle(handle)
    try:
        for line in Path(f"/proc/{pid}/status").read_text().splitlines():
            if line.startswith("VmHWM:"):
                return round(int(line.split()[1]) / 1024, 1)
    except OSError:
        pass
    return None


def ms(start):
    return (time.perf_counter() - start) * 1000.0


PREWARM = True  # crux.prewarm (D341); --no-prewarm clears it


def open_server(crux, case, text):
    server = Server(crux, case["root"])
    server.request("initialize", {"processId": None, "rootUri": uri(case["root"]), "capabilities": {},
                                  "initializationOptions": {"crux": {"testing": True, "prewarm": PREWARM}}})
    server.notify("initialized", {})
    document = uri(case["active"])
    server.notify("textDocument/didOpen", {"textDocument": {"uri": document, "languageId": "crux",
                                                            "version": 1, "text": text}})
    first = server.diagnostics(document, 1)
    return server, document, first


def republished(server, document, case, after):
    """Wait for the active doc's next publishDiagnostics (any version). importing_docs_refresh depends
    on the server re-publishing importers on open + on each edit of an imported module; when that
    stops, fail naming that dependency instead of a bare timeout."""
    try:
        return server.wait(lambda m: m.get("method") == "textDocument/publishDiagnostics"
                           and m["params"]["uri"] == document, timeout=REPUBLISH_S)
    except RuntimeError as error:
        raise RuntimeError(f"{case['case']}: importing_docs_refresh: no republish of the active doc within "
                           f"{REPUBLISH_S} s after {after} ({error}); the row needs the server to re-publish "
                           "importers when an imported module opens / changes") from None

def run_case(crux, case, samples, edits, starts):
    text = case["active"].read_text(encoding="utf-8")
    metrics = {}
    cold, warm = [], []
    restored = None  # the import-set row left the active doc as found (None: a case without the row)

    def index_warm(server, start):
        # Workspace index warm (D209 5 s): initialize -> crux/stats reports the index fresh.
        while not server.request("crux/stats", {}).get("workspace_fresh"):
            if time.perf_counter() - start > TIMEOUT_S:
                raise RuntimeError(f"{case['case']}: workspace index never became fresh")
            time.sleep(0.005)
        warm.append(ms(start))
    for _ in range(starts):
        start = time.perf_counter()
        server, document, first = open_server(crux, case, text)
        cold.append(ms(start))
        try:
            index_warm(server, start)  # one warm sample per start + the measured run's
        finally:
            server.stop()
    metrics["cold_first_diagnostics"] = summary(cold)
    start = time.perf_counter()
    server, document, first = open_server(crux, case, text)
    try:
        index_warm(server, start)
        metrics["workspace_index_warm"] = summary(warm)
        errors = [d for d in first["params"]["diagnostics"] if d.get("severity") == 1]
        if errors:
            # Every case is a valid program; errors mean a broken setup, not a slow server.
            raise RuntimeError(f"{case['case']}: {len(errors)} errors, first: {errors[0]['message'][:200]}")
        positions = [lsp_position(text, offset) for offset in identifier_offsets(text, samples)]
        for name, method in (("hover", "textDocument/hover"), ("definition", "textDocument/definition"),
                             ("completion", "textDocument/completion")):
            timings = []
            for where in positions:
                start = time.perf_counter()
                server.request(method, {"textDocument": {"uri": document}, "position": where})
                timings.append(ms(start))
            metrics[name] = summary(timings)
        # R3c requests at the same positions (the warm workspace index answers references).
        for name, method, params in (
                ("signature_help", "textDocument/signatureHelp", {}),
                ("highlight", "textDocument/documentHighlight", {}),
                ("references", "textDocument/references", {"context": {"includeDeclaration": True}}),
                ("prepare_rename", "textDocument/prepareRename", {})):
            timings = []
            for where in positions:
                start = time.perf_counter()
                # A refusal (prepareRename on a keyword-adjacent / builtin name) is an answer too.
                server.request(method, {"textDocument": {"uri": document}, "position": where} | params,
                               refusal_ok=name == "prepare_rename")
                timings.append(ms(start))
            metrics[name] = summary(timings)
        lines = text.count("\n")
        window = body_line(text)
        whole = {"start": {"line": 0, "character": 0}, "end": {"line": lines + 1, "character": 0}}
        screen = {"start": {"line": window, "character": 0}, "end": {"line": window + 50, "character": 0}}
        for name, method, params in (
                ("document_symbol", "textDocument/documentSymbol", {}),
                ("formatting", "textDocument/formatting", {"options": {"tabSize": 4, "insertSpaces": True}}),
                ("semantic_tokens_full", "textDocument/semanticTokens/full", {}),
                ("semantic_tokens_range", "textDocument/semanticTokens/range", {"range": screen}),
                ("inlay_hints", "textDocument/inlayHint", {"range": whole})):
            timings = []
            for _ in range(samples):
                start = time.perf_counter()
                server.request(method, {"textDocument": {"uri": document}} | params)
                timings.append(ms(start))
            metrics[name] = summary(timings)
        line = body_line(text)
        timings = []
        for index in range(edits):
            version = 2 + index
            change = ({"range": {"start": {"line": line, "character": 0}, "end": {"line": line, "character": 0}},
                       "text": " "} if index % 2 == 0 else
                      {"range": {"start": {"line": line, "character": 0}, "end": {"line": line, "character": 1}},
                       "text": ""})
            start = time.perf_counter()
            server.notify("textDocument/didChange", {"textDocument": {"uri": document, "version": version},
                                                     "contentChanges": [change]})
            server.diagnostics(document, version)
            timings.append(ms(start))
        metrics["edit_diagnostics"] = summary(timings)
        version = 2 + edits
        # D209 import-set change / full analysis (500 ms): add, then remove, the spare import line.
        timings = []
        if case.get("spare_import"):
            at = import_line(text)
            tokens_before = server.request("textDocument/semanticTokens/full", {"textDocument": {"uri": document}})
            for index in range(edits):
                change = ({"range": {"start": {"line": at, "character": 0}, "end": {"line": at, "character": 0}},
                           "text": case["spare_import"] + "\n"} if index % 2 == 0 else
                          {"range": {"start": {"line": at, "character": 0},
                                     "end": {"line": at + 1, "character": 0}}, "text": ""})
                start = time.perf_counter()
                server.notify("textDocument/didChange", {"textDocument": {"uri": document, "version": version},
                                                         "contentChanges": [change]})
                published = server.diagnostics(document, version)
                timings.append(ms(start))
                version += 1
                broken = [d for d in published["params"]["diagnostics"] if d.get("severity") == 1]
                if broken:  # a spare import that does not resolve measures an error path, not the row
                    raise RuntimeError(f"{case['case']}: import-set edit: {broken[0]['message'][:200]}")
            if edits % 2:  # odd --edits left the spare import in: remove it (untimed) before later rows
                server.notify("textDocument/didChange", {
                    "textDocument": {"uri": document, "version": version},
                    "contentChanges": [{"range": {"start": {"line": at, "character": 0},
                                                  "end": {"line": at + 1, "character": 0}}, "text": ""}]})
                server.diagnostics(document, version)
                version += 1
            # The later rows measure the text the edit rows left: the import-set row must leave it as found.
            tokens_after = server.request("textDocument/semanticTokens/full", {"textDocument": {"uri": document}})
            if tokens_after.get("data") != tokens_before.get("data"):  # resultId moves per version
                raise RuntimeError(f"{case['case']}: import-set edits did not restore the active doc")
            restored = True
        metrics["import_set_change"] = summary(timings)
        # D209 semantic tokens on a 2k-line file (20 / 5 ms): a generated module opened beside the active doc.
        tokens_text = tokens_2k_text()
        tokens_doc = uri(case["active"].parent / "bench_tokens_2k.cx")
        server.notify("textDocument/didOpen", {"textDocument": {"uri": tokens_doc, "languageId": "crux",
                                                                "version": 1, "text": tokens_text}})
        broken = [d for d in server.diagnostics(tokens_doc, 1)["params"]["diagnostics"] if d.get("severity") == 1]
        if broken:
            raise RuntimeError(f"{case['case']}: 2k-line tokens doc: {broken[0]['message'][:200]}")
        window = tokens_text.count("\n") // 2
        screen = {"start": {"line": window, "character": 0}, "end": {"line": window + 50, "character": 0}}
        for name, method, params in (
                ("semantic_tokens_full_2k", "textDocument/semanticTokens/full", {}),
                ("semantic_tokens_range_2k", "textDocument/semanticTokens/range", {"range": screen})):
            timings = []
            for _ in range(samples):
                start = time.perf_counter()
                result = server.request(method, {"textDocument": {"uri": tokens_doc}} | params)
                timings.append(ms(start))
                if not result or not result.get("data"):
                    raise RuntimeError(f"{case['case']}: {name}: no tokens for the 2k-line doc")
            metrics[name] = summary(timings)
        # D209 importing open docs refreshed (1 s): edit a module the active doc imports (append /
        # remove a trailing newline) -> the active doc's next publishDiagnostics.
        timings = []
        if case.get("imported"):
            imported_text = case["imported"].read_text(encoding="utf-8")
            imported = uri(case["imported"])
            server.notify("textDocument/didOpen", {"textDocument": {"uri": imported, "languageId": "crux",
                                                                    "version": 1, "text": imported_text}})
            server.diagnostics(imported, 1)
            # The open restales its importers: the active doc re-publishes once before the timed edits.
            republished(server, document, case, "didOpen of the imported module")
            end = lsp_position(imported_text, len(imported_text))
            after = {"line": end["line"] + 1, "character": 0}
            for index in range(edits):
                change = ({"range": {"start": end, "end": end}, "text": "\n"} if index % 2 == 0 else
                          {"range": {"start": end, "end": after}, "text": ""})
                start = time.perf_counter()
                server.notify("textDocument/didChange", {"textDocument": {"uri": imported, "version": 2 + index},
                                                         "contentChanges": [change]})
                republished(server, document, case, f"didChange {index + 1} of the imported module")
                timings.append(ms(start))
        metrics["importing_docs_refresh"] = summary(timings)
        stats = server.request("crux/stats", {})
        rss = server.peak_rss_mib()
    finally:
        server.stop()
    return {"case": case["case"], "files": case["files"], "active": case["active"].name,
            "active_lines": text.count("\n"), "first_errors": len(errors), "metrics": metrics,
            "stats": stats, "peak_rss_mib": rss, "import_set_restored": restored}


def check_budgets(report, budgets):
    """D209 rows (budgets.json `lsp`): p95 of each named metric on the budget case, plus peak RSS.
    Returns the miss lines (empty = all met); a budgeted metric the report lacks is a miss."""
    lsp = budgets["lsp"]
    cases = {case["case"]: case for case in report["cases"]}
    case = cases.get(lsp["case"])
    if case is None:
        return [f"case {lsp['case']}: not in the report"]
    misses = []
    for name, budget in lsp["p95_ms"].items():
        metric = case["metrics"].get(name)
        if metric is None or not metric["n"]:
            misses.append(f"{name}: not measured (budget {budget} ms)")
        elif metric["p95"] > budget:
            misses.append(f"{name}: p95 {metric['p95']:.2f} ms > {budget} ms")
    if case["peak_rss_mib"] is not None and case["peak_rss_mib"] > lsp["peak_rss_mib"]:
        misses.append(f"peak_rss_mib: {case['peak_rss_mib']} > {lsp['peak_rss_mib']}")
    return misses


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split("\n", 1)[0])
    parser.add_argument("--crux", type=Path)
    parser.add_argument("--cases", default="10k,100k,std")
    parser.add_argument("--work", type=Path, default=Path("C:/repos/tmp/lsp-bench") if os.name == "nt"
                        else Path.home() / "tmp" / "lsp-bench")
    parser.add_argument("--out", type=Path)
    parser.add_argument("--samples", type=int, default=50)
    parser.add_argument("--edits", type=int, default=20)
    parser.add_argument("--starts", type=int, default=3)
    parser.add_argument("--build", default="unknown", help="label, e.g. Release / Debug")
    parser.add_argument("--lease", type=Path)
    parser.add_argument("--lease-owner", default=f"crux-{sys.platform}-{platform.node()}-{os.getpid()}")
    parser.add_argument("--check", type=Path, metavar="BUDGETS",
                        help="benchmarks/budgets.json: judge the `lsp` section (D209); exit 1 on a miss")
    parser.add_argument("--from", dest="report", type=Path, metavar="REPORT",
                        help="with --check: judge an existing report instead of running")
    parser.add_argument("--no-prewarm", action="store_true", help="crux.prewarm false (D341 A/B base)")
    args = parser.parse_args(argv)
    global PREWARM
    PREWARM = not args.no_prewarm
    if args.report:
        if not args.check:
            parser.error("--from needs --check")
        return judge(json.loads(args.report.read_text(encoding="utf-8")), args.check)
    if not args.crux:
        parser.error("--crux is required (unless --check --from REPORT)")
    args.work.mkdir(parents=True, exist_ok=True)
    cases = []
    for name in args.cases.split(","):
        if name in ("10k", "100k", "1M"):
            cases.append(generated_case(name, args.work, args.crux))
        elif name == "std":
            cases.append(std_case(args.work))
        else:
            parser.error(f"unknown case {name!r}")
    leased = contextlib.nullcontext()
    renew = lambda: None
    if args.lease:
        sys.path.insert(0, str(ROOT / "scripts"))
        import host_lease
        leased = host_lease.lease(str(args.lease), args.lease_owner, LEASE_MINUTES, "lsp_bench.py")

        def renew():
            # A run can outlast one lease (100k + std > 30 min on a slow host): renew before every
            # case; when another owner waits, renewal is refused -> yield (release, queue again).
            if host_lease.renew(str(args.lease), args.lease_owner, LEASE_MINUTES, "lsp_bench.py") is None:
                host_lease.release(str(args.lease), args.lease_owner)
                host_lease.acquire(str(args.lease), args.lease_owner, LEASE_MINUTES, "lsp_bench.py")
    results = []
    with leased:
        for index, case in enumerate(cases):
            if index:
                renew()
            results.append(run_case(args.crux, case, args.samples, args.edits, args.starts))
    report = {"schema": SCHEMA, "date": datetime.datetime.now().astimezone().isoformat(timespec="seconds"),
              "host": {"system": platform.system(), "machine": platform.machine(), "cpus": os.cpu_count()},
              "build": args.build, "leased": bool(args.lease), "samples": args.samples, "edits": args.edits,
              "starts": args.starts, "prewarm": PREWARM, "cases": results}
    text = json.dumps(report, indent=1) + "\n"
    if args.out:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_text(text, encoding="utf-8")
    for case in results:
        line = ", ".join(f"{name} p50 {m['p50']:.2f} p95 {m['p95']:.2f}" for name, m in case["metrics"].items() if m["n"])
        print(f"{case['case']}: {line}; rss {case['peak_rss_mib']} MiB")
    return judge(report, args.check) if args.check else 0


def judge(report, budgets_path):
    misses = check_budgets(report, json.loads(Path(budgets_path).read_text(encoding="utf-8")))
    for miss in misses:
        print(f"budget miss: {miss}")
    print("lsp budgets: " + (f"{len(misses)} miss" if misses else "all met"))
    return 1 if misses else 0


if __name__ == "__main__":
    sys.exit(main())
