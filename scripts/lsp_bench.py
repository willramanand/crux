"""Language-server latency bench (editor-tooling-r3.md "Measure first", D209 / D210).

Drives `crux lsp --stdio` over real pipes on three cases and writes one JSON file:
  10k / 100k  scripts/gen_project.py --seed 1 projects; the active document is the mid-DAG module
              (import height = max height // 2, lowest unit index), opened inside its package.
  std         examples/imports/main.cx (imports examples/imports/std/*.cx).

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
inlay_hints (whole doc), workspace_index_warm (initialize -> crux/stats workspace_fresh, one sample).

Timing on a shared host (memory `shared-bench-host`): pass --lease to hold the host lease
(scripts/host_lease.py) for the timed block; it is renewed before every case (yielding to a waiter).

Usage: lsp_bench.py --crux PATH [--cases 10k,100k,std] [--work DIR] [--out FILE]
                    [--samples N] [--edits N] [--starts N] [--build LABEL]
                    [--lease PATH --lease-owner NAME] [--check benchmarks/budgets.json]
       lsp_bench.py --check benchmarks/budgets.json --from REPORT   (judge a saved report)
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
import subprocess
import sys
import threading
import time
from urllib.parse import quote

ROOT = Path(__file__).resolve().parents[1]
SCHEMA = "crux-lsp-bench/1"
TIMEOUT_S = 600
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


# ----- cases -----
def uri(path):
    text = Path(path).resolve().as_posix()
    return "file://" + ("" if text.startswith("/") else "/") + quote(text, safe="/:")


def generated_case(size, work, crux):
    out = Path(work) / f"gen-{size}"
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
    return {"case": size, "root": out / "crux", "active": paths[active], "files": len(files)}


def std_case(work):
    del work
    root = ROOT / "examples" / "imports"
    return {"case": "std", "root": root, "active": root / "main.cx", "files": len(list(root.rglob("*.cx")))}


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

    def wait(self, predicate):
        deadline = time.monotonic() + TIMEOUT_S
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


def open_server(crux, case, text):
    server = Server(crux, case["root"])
    server.request("initialize", {"processId": None, "rootUri": uri(case["root"]), "capabilities": {},
                                  "initializationOptions": {"crux": {"testing": True}}})
    server.notify("initialized", {})
    document = uri(case["active"])
    server.notify("textDocument/didOpen", {"textDocument": {"uri": document, "languageId": "crux",
                                                            "version": 1, "text": text}})
    first = server.diagnostics(document, 1)
    return server, document, first


def run_case(crux, case, samples, edits, starts):
    text = case["active"].read_text(encoding="utf-8")
    metrics = {}
    cold = []
    for _ in range(starts):
        start = time.perf_counter()
        server, document, first = open_server(crux, case, text)
        cold.append(ms(start))
        server.stop()
    metrics["cold_first_diagnostics"] = summary(cold)
    start = time.perf_counter()
    server, document, first = open_server(crux, case, text)
    try:
        # Workspace index warm (D209 5 s): initialize -> crux/stats reports the index fresh.
        while not server.request("crux/stats", {}).get("workspace_fresh"):
            if time.perf_counter() - start > TIMEOUT_S:
                raise RuntimeError(f"{case['case']}: workspace index never became fresh")
            time.sleep(0.005)
        metrics["workspace_index_warm"] = summary([ms(start)])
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
        stats = server.request("crux/stats", {})
        rss = server.peak_rss_mib()
    finally:
        server.stop()
    return {"case": case["case"], "files": case["files"], "active": case["active"].name,
            "active_lines": text.count("\n"), "first_errors": len(errors), "metrics": metrics,
            "stats": stats, "peak_rss_mib": rss}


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
    args = parser.parse_args(argv)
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
              "starts": args.starts, "cases": results}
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
