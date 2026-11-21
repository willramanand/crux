"""Workspace rebuild cost per change (hardening-debt "whole workspace rebuild per change", D246, D209).

The server rebuilds the whole workspace index after every change a build reads (D246): a request that
needs the index (references) waits for that rebuild. This bench times, per generated workspace of N
modules (default 50 / 200 / 1000, ~50 lines each, one package per 50 modules):
  index_warm             initialize -> crux/stats workspace_fresh (one sample)
  change_references      didChange of the active doc (indent a body line / undo) -> references answer
                         at an identifier (waits for the rebuilt index; D209 references budget 100 ms)
  change_inlay_hints     didChange -> whole-doc inlayHint answer (own analysis only, no index)
  change_fresh           after the hints change: wait until crux/stats workspace_fresh (the background
                         rebuild, its 200 ms debounce included)
  references_warm        references with no change in between (index already fresh)
Wall ms at the client, p50 / p95 over --edits samples. Prints one JSON object per N (+ --out file).

Usage: lsp_rebuild_bench.py --crux PATH [--sizes 50,200,1000] [--edits 20] [--work DIR] [--out FILE]
Timing on a shared host: compare runs of one session only (memory `shared-bench-host`).
"""
import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
import lsp_bench  # noqa: E402  (Server, helpers, the generated-case loader)

LINES_PER_MODULE = 50
MODULES_PER_PACKAGE = 50


def generate(size, work, crux):
    out = Path(work) / f"rebuild-{size}"
    if not (out / "project.json").is_file():
        subprocess.run([sys.executable, str(lsp_bench.ROOT / "scripts" / "gen_project.py"), "--size", "100k",
                        "--seed", "1", "--modules", str(size), "--lines", str(size * LINES_PER_MODULE),
                        "--packages", str(max(1, size // MODULES_PER_PACKAGE)), "--out", str(out)],
                       check=True, stdout=subprocess.DEVNULL, timeout=lsp_bench.TIMEOUT_S)
    case = load_case(out, crux)
    case["case"] = str(size)
    return case


def load_case(out, crux):
    """Like lsp_bench.generated_case on any generated directory: lock packages, pick the mid-DAG doc."""
    for manifest in sorted((out / "crux").glob("*/crux.toml")):
        if not (manifest.parent / "crux.lock").is_file():
            subprocess.run([str(crux), "fetch"], cwd=manifest.parent, check=True, stdout=subprocess.DEVNULL,
                           timeout=lsp_bench.TIMEOUT_S)
    files = sorted((out / "crux").glob("*/src/*.cx"))
    modules, paths = {}, {}
    for path in files:
        if path.stem.startswith("unit"):
            text = path.read_text(encoding="utf-8")
            modules[path.stem] = lsp_bench.re.findall(r"^import (?:\w+::)?(unit\d+);", text,
                                                      flags=lsp_bench.re.M)
            paths[path.stem] = path
    active = lsp_bench.mid_dag_module(modules)
    return {"root": out / "crux", "active": paths[active], "files": len(files)}


def wait_fresh(server):
    start = time.perf_counter()
    while not server.request("crux/stats", {}).get("workspace_fresh"):
        if time.perf_counter() - start > lsp_bench.TIMEOUT_S:
            raise RuntimeError("workspace index never became fresh")
        time.sleep(0.005)
    return lsp_bench.ms(start)


def run(crux, case, edits):
    text = case["active"].read_text(encoding="utf-8")
    start = time.perf_counter()
    server, document, first = lsp_bench.open_server(crux, case, text)
    try:
        wait_fresh(server)
        warm = lsp_bench.ms(start)
        errors = [d for d in first["params"]["diagnostics"] if d.get("severity") == 1]
        if errors:
            raise RuntimeError(f"{case['case']}: {len(errors)} errors: {errors[0]['message'][:200]}")
        # A public function: its references need the workspace index (a local answers from the doc).
        where = lsp_bench.lsp_position(text, text.index("\npub fn ") + len("\npub fn "))
        line = lsp_bench.body_line(text)
        lines = text.split("\n")
        edited = "\n".join(lines[:line] + ["    " + lines[line]] + lines[line + 1:])
        whole = {"start": {"line": 0, "character": 0}, "end": {"line": len(lines) + 1, "character": 0}}
        version = 1
        rows = {"change_references": [], "change_inlay_hints": [], "change_fresh": [], "references_warm": []}
        references = {"textDocument": {"uri": document}, "position": where,
                      "context": {"includeDeclaration": True}}
        for _ in range(edits):
            for row in ("change_references", "change_inlay_hints"):
                version += 1
                current = edited if version % 2 == 0 else text
                start = time.perf_counter()
                server.notify("textDocument/didChange", {"textDocument": {"uri": document, "version": version},
                                                         "contentChanges": [{"text": current}]})
                if row == "change_references":
                    server.request("textDocument/references", references)
                else:
                    server.request("textDocument/inlayHint", {"textDocument": {"uri": document}, "range": whole})
                rows[row].append(lsp_bench.ms(start))
            # The background rebuild the last change started (debounce included) -> index fresh.
            start = time.perf_counter()
            wait_fresh(server)
            rows["change_fresh"].append(lsp_bench.ms(start))
            start = time.perf_counter()
            server.request("textDocument/references", references)
            rows["references_warm"].append(lsp_bench.ms(start))
        stats = server.request("crux/stats", {})
    finally:
        server.stop()
    result = {"modules": case["files"], "index_warm_ms": round(warm, 1)}
    for row, samples in rows.items():
        summary = lsp_bench.summary(samples)
        result[row] = {"p50": summary["p50"], "p95": summary["p95"]}
    result["stats"] = {k: v for k, v in stats.items() if "workspace" in k}
    return result


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--crux", type=Path, required=True)
    parser.add_argument("--sizes", default="50,200,1000")
    parser.add_argument("--edits", type=int, default=10)
    parser.add_argument("--work", type=Path, default=Path("C:/repos/tmp/lsp-rebuild") if os.name == "nt"
                        else Path.home() / "tmp" / "lsp-rebuild")
    parser.add_argument("--out", type=Path)
    args = parser.parse_args(argv)
    args.work.mkdir(parents=True, exist_ok=True)
    report = []
    for size in (int(s) for s in args.sizes.split(",")):
        case = generate(size, args.work, args.crux)
        result = {"size": size} | run(args.crux, case, args.edits)
        print(json.dumps(result), flush=True)
        report.append(result)
    if args.out:
        args.out.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    return 0


if __name__ == "__main__":
    sys.exit(main())
