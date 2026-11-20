#!/usr/bin/env python3
"""Reference cache for scripts/benchmark_builds.py (dev tooling, never ships; T1.3, D92-D94).

A phase end compares the candidate against budgets and against the previous release. The previous release's
rows (and the C / C++ twins') do not change between phase ends, so they come from committed result JSONs
through an index, `benchmarks/performance/baselines.json`, instead of being measured again:

  {"schema": "crux-baseline-index/1", "entries": [{
      "tool": "crux" | "c" | "cpp",   the name injected into a run ("crux" rows are injected as "crux-baseline")
      "source_tool": "crux",          the row name inside `source` (default: tool)
      "version": "0.3.13",            crux only: what --baseline-version names
      "identity": "crux 0.3.13-prototype",   `crux --version`; for twins the clang + ninja version line
      "os": "windows", "host": {cpu_model, logical_cpus, memory_bytes, platform},
      "seed": 1, "format_version": 2,         the generator's program
      "measure_version": 1,           MEASURE_VERSION: bumped when the timing method changes
      "commit": "<40 hex>",           the source revision the rows were measured at (baseline builds start here)
      "source": "benchmarks/performance/.../x.json"}]}

An entry is a hit only when every key field equals this run's (os, host.*, seed, format_version,
measure_version; identity for twins, version for the baseline) and its source holds an ok row for each
(size, opt, scenario) the run asks for. Any mismatch is a miss: the caller measures paired, as before.
Cached comparisons go into the run's `cached_ab` (ratio of medians); `ab` stays paired-only.

`--budgets`: a row whose candidate median is >= (1 - margin) x its budget is re-run paired against the baseline
binary (D93). A missing baseline binary is built once from the index commit into
C:\\repos\\tmp\\baselines\\<version>\\ (~/tmp/baselines/<version>/ on Linux), a cache that is kept.

CLI (adds / replaces an index entry from a result JSON):
  python -I scripts/bench_baselines.py add --source benchmarks/performance/.../x.json --tool crux
      --commit REV [--source-tool crux] [--version 0.3.13] [--measure-version N] [--index PATH]
"""
import argparse
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tarfile

ROOT = Path(__file__).resolve().parents[1]
INDEX_SCHEMA = "crux-baseline-index/1"
BUDGETS_SCHEMA = "crux-build-budgets/1"
# Bumped when the timing method changes (what a sample measures, how it is edited / restored / aggregated),
# not on every harness edit: cached rows from an older method are then misses, never silently mixed in.
MEASURE_VERSION = 1
DEFAULT_INDEX = ROOT / "benchmarks" / "performance" / "baselines.json"
DEFAULT_BUDGETS = ROOT / "benchmarks" / "budgets.json"
HOST_FIELDS = ("cpu_model", "logical_cpus", "memory_bytes", "platform")
NEAR_BUDGET = 0.05   # rerun rows whose candidate median is within this fraction of the budget (D93)
NEAR_SAMPLES = 7     # samples of a near-budget paired rerun (D93)
VERSION_PATTERN = re.compile(r"^[0-9A-Za-z][0-9A-Za-z._-]*$")


class BaselineError(Exception):
    """A baseline could not be found or built; the message says why."""


def load_index(path):
    path = Path(path)
    if not path.is_file():
        return {"schema": INDEX_SCHEMA, "entries": []}
    data = json.loads(path.read_text(encoding="utf-8"))
    if data.get("schema") != INDEX_SCHEMA or not isinstance(data.get("entries"), list):
        raise BaselineError(f"{path}: not a {INDEX_SCHEMA} index")
    return data


def run_key(host, seed, format_version, measure_version=MEASURE_VERSION):
    """The fields a cached row must share with this run (host = benchmark_builds.host_info())."""
    return {"os": host["os"], "host": {name: host.get(name) for name in HOST_FIELDS}, "seed": seed,
            "format_version": format_version, "measure_version": measure_version}


def mismatches(entry, key):
    """[(field, cached, this run)] where the entry differs from `key`: os, seed, format_version,
    measure_version, host.<field>. Empty = the entry is valid for this run."""
    bad = [(name, entry.get(name), key[name]) for name in ("os", "seed", "format_version", "measure_version")
           if entry.get(name) != key[name]]
    have = entry.get("host") or {}
    bad += [(f"host.{name}", have.get(name), key["host"][name]) for name in HOST_FIELDS
            if have.get(name) != key["host"][name]]
    return bad


class Resolution:
    """Outcome of looking one tool up: `hit` + the rows {(size, opt, scenario): (entry, row)}, else `why`
    (a sentence naming the mismatched field(s) or the missing rows) and `fields` (the names alone)."""

    def __init__(self, tool, hit, why="", fields=(), rows=None, identity=None, entries=()):
        self.tool, self.hit, self.why, self.fields = tool, hit, why, list(fields)
        self.rows, self.identity, self.entries = rows or {}, identity, list(entries)


_sources = {}


def source_rows(root, entry):
    """{(size, opt, scenario): (entry, row)} of the entry's ok rows (the source JSON is read once)."""
    path = Path(root) / entry["source"]
    if path not in _sources:
        try:
            _sources[path] = json.loads(path.read_text(encoding="utf-8"))
        except (OSError, ValueError) as error:
            raise BaselineError(f"index entry source {entry['source']} unreadable: {error}") from error
    wanted = entry.get("source_tool", entry["tool"])
    return {(row["size"], row["opt"], row["scenario"]): (entry, row) for row in _sources[path]["results"]
            if row["tool"] == wanted and row["status"] == "ok" and row.get("median_ms") is not None}


def resolve(index, tool, key, needed, identity=None, version=None, root=None):
    """Look `tool` up. `identity` (twins) or `version` (crux baseline) picks the candidate entries; `key` =
    run_key(...); `needed` = [(size, opt, scenario)] the run asks for; entry sources are under `root` (the repo)."""
    root = root or ROOT
    what = f"{tool} {version or identity}"
    candidates = [e for e in index["entries"] if e["tool"] == tool
                  and (identity is None or e.get("identity") == identity)
                  and (version is None or e.get("version") == version)]
    if not candidates:
        return Resolution(tool, False, f"no cache entry for {what}", ["identity" if identity else "version"])
    valid = [e for e in candidates if not mismatches(e, key)]
    if not valid:
        best = min(candidates, key=lambda e: len(mismatches(e, key)))
        bad = mismatches(best, key)
        why = "; ".join(f"{field}: cached {cached!r}, this run {now!r}" for field, cached, now in bad)
        return Resolution(tool, False, f"cache entry for {what} does not match: {why}", [f for f, _, _ in bad])
    rows = {}
    for entry in valid:
        for where, found in source_rows(root, entry).items():
            rows.setdefault(where, found)
    missing = [where for where in needed if where not in rows]
    if missing:
        shown = ", ".join(" ".join(where) for where in missing[:4]) + (" ..." if len(missing) > 4 else "")
        return Resolution(tool, False, f"cache entry for {what} lacks {len(missing)} rows ({shown})", ["rows"])
    return Resolution(tool, True, rows=rows, identity=valid[0]["identity"], entries=valid)


def cached_rows(found, name, needed):
    """The resolution's rows for `needed`, renamed `name`, marked `cached_from` (the per-sample `load` is
    dropped: it describes the source run's host, the source JSON keeps it)."""
    rows = []
    for where in needed:
        entry, row = found.rows[where]
        copy = {k: v for k, v in row.items() if k != "load"}
        copy["tool"] = name
        copy["cached_from"] = {"source": entry["source"], "commit": entry["commit"], "identity": entry["identity"],
                               "source_tool": entry.get("source_tool", entry["tool"])}
        rows.append(copy)
    return rows


def ratio(a, b):
    return round(a / b, 4) if a is not None and b else None


def cached_ab(results, candidate="crux"):
    """Cached comparisons: the live `candidate` row over each cached row of the same (size, opt, scenario)
    (ratio of medians, wall and CPU). Rows measured paired are in `ab`, never here."""
    index = {(r["size"], r["opt"], r["scenario"], r["tool"]): r for r in results}
    rows = []
    for (size, opt, scenario, tool), reference in index.items():
        live = index.get((size, opt, scenario, candidate))
        if ("cached_from" not in reference or reference["status"] != "ok" or live is None
                or live["status"] != "ok" or "cached_from" in live):
            continue
        rows.append({"size": size, "opt": opt, "scenario": scenario, "a": candidate, "b": tool,
                     "ratio_median": ratio(live["median_ms"], reference["median_ms"]),
                     "cpu_ratio_median": ratio(live.get("cpu_median_ms"), reference.get("cpu_median_ms")),
                     "a_median_ms": live["median_ms"], "b_median_ms": reference["median_ms"],
                     "cached_from": reference["cached_from"]})
    return rows


def load_budgets(path):
    """benchmarks/budgets.json -> {(size, opt, scenario): ms}."""
    data = json.loads(Path(path).read_text(encoding="utf-8"))
    if data.get("schema") != BUDGETS_SCHEMA:
        raise BaselineError(f"{path}: not a {BUDGETS_SCHEMA} file")
    return {(size, opt, scenario): ms for size, opts in data["budgets"].items()
            for opt, scenarios in opts.items() for scenario, ms in scenarios.items()}


def near_budget(median_ms, budget_ms, margin=NEAR_BUDGET):
    """True when the median is >= (1 - margin) x budget (over budget included)."""
    return median_ms / budget_ms >= 1 - margin - 1e-9


def near_rows(results, budgets, margin=NEAR_BUDGET):
    """Live candidate rows near / over their budget that no live baseline row already pairs
    -> [{size, opt, scenario, median_ms, budget_ms}] (D93)."""
    paired = {(r["size"], r["opt"], r["scenario"]) for r in results
              if r["tool"] == "crux-baseline" and "cached_from" not in r and r["status"] == "ok"}
    rows = []
    for row in results:
        where = (row["size"], row["opt"], row["scenario"])
        if (row["tool"] != "crux" or row["status"] != "ok" or row.get("median_ms") is None
                or where in paired or where not in budgets):
            continue
        if near_budget(row["median_ms"], budgets[where], margin):
            rows.append({"size": where[0], "opt": where[1], "scenario": where[2], "median_ms": row["median_ms"],
                         "budget_ms": budgets[where]})
    return rows


# ---------------------------------------------------------------------------------------------
# Baseline binary: built once from the index commit.

def baselines_root():
    return Path(r"C:\repos\tmp\baselines") if os.name == "nt" else Path.home() / "tmp" / "baselines"


def baseline_crux(dest):
    """Where the Release crux of a baseline build lands (cruxc sits beside it)."""
    exe = "crux.exe" if os.name == "nt" else "crux"
    return dest / "build" / exe if os.name == "nt" else dest / "src" / "build-linux-release" / exe


def build_command(dest):
    src = dest / "src"
    if os.name == "nt":
        return [shutil.which("pwsh") or "powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File",
                str(src / "scripts" / "build.ps1"), "-Configuration", "Release", "-SkipTests", "-BuildDirectory",
                str(dest / "build")]
    return ["bash", str(src / "scripts" / "build-linux.sh"), "--skip-tests", "Release"]


GITDIR_ENV = "CRUX_BASELINE_GITDIR"


def git_command():
    """`git` bound to the repo holding the baseline commits: this tree, or $CRUX_BASELINE_GITDIR (a git dir)
    when this tree has no .git (the WSL mirror of scripts/phase_end.ps1, T1.4 D139)."""
    gitdir = os.environ.get(GITDIR_ENV)
    return ["git", "--git-dir", gitdir] if gitdir else ["git", "-C", str(ROOT)]


def ensure_baseline_binary(entry, root=None, log=print, run=subprocess.run):
    """crux of the baseline `entry` (version + commit): reused when built before, else `git archive` of the
    commit into <root>/<version>/src and a Release build (a minutes-long build, logged to build.log)."""
    version, commit = entry["version"], entry["commit"]
    if not VERSION_PATTERN.match(version) or not re.fullmatch(r"[0-9a-f]{40}", commit):
        raise BaselineError(f"index entry has an unusable version {version!r} / commit {commit!r}")
    dest = Path(root or baselines_root()) / version
    marker = dest / "baseline.json"
    crux = baseline_crux(dest)
    if marker.is_file():
        built = json.loads(marker.read_text(encoding="utf-8")).get("commit")
        if built != commit:
            raise BaselineError(f"{dest} holds a build of {built}, the index says {commit}: move it aside")
        if crux.is_file() and crux.with_name("cruxc" + crux.suffix).is_file():
            return crux
    log(f"baseline {version}: building {commit[:9]} into {dest} (log {dest / 'build.log'})")
    for part in ("src", "build"):  # an earlier attempt that never wrote its marker
        shutil.rmtree(dest / part, ignore_errors=True)
    (dest / "src").mkdir(parents=True, exist_ok=True)
    archive = subprocess.Popen(git_command() + ["archive", "--format=tar", commit], stdout=subprocess.PIPE)
    unreadable = None
    try:
        with tarfile.open(fileobj=archive.stdout, mode="r|") as tar:
            tar.extractall(dest / "src", filter="data")
    except tarfile.TarError as error:   # a failed `git archive` writes nothing: its exit status names the cause
        unreadable = error
    finally:
        archive.stdout.close()
        status = archive.wait()
    if status:
        raise BaselineError(f"git archive {commit} failed (rc {status})")
    if unreadable:
        raise BaselineError(f"git archive {commit} wrote an unreadable archive: {unreadable}")
    done = run(build_command(dest), capture_output=True, text=True)
    (dest / "build.log").write_text(f"{build_command(dest)}\n--- stdout\n{done.stdout}\n--- stderr\n{done.stderr}\n",
                                    encoding="utf-8")
    if done.returncode or not crux.is_file() or not crux.with_name("cruxc" + crux.suffix).is_file():
        tail = "\n".join((done.stdout + done.stderr).strip().splitlines()[-15:])
        raise BaselineError(f"baseline {version} build failed (rc {done.returncode}, log {dest / 'build.log'}):\n{tail}")
    marker.write_text(json.dumps({"version": version, "commit": commit}) + "\n", encoding="utf-8")
    return crux


# ---------------------------------------------------------------------------------------------
# CLI.

def entry_from_document(doc, source, tool, commit, source_tool=None, version=None,
                        measure_version=MEASURE_VERSION):
    source_tool = source_tool or tool
    info = (doc.get("tools") or {}).get(source_tool) or {}
    identity = info.get("version")
    if not identity:
        raise BaselineError(f"{source}: no tools.{source_tool}.version")
    if not any(r["tool"] == source_tool and r["status"] == "ok" for r in doc["results"]):
        raise BaselineError(f"{source}: no ok rows of {source_tool}")
    if tool == "crux" and not version:
        match = re.search(r"(\d+\.\d+\.\d+)", identity)
        version = match.group(1) if match else None
        if not version:
            raise BaselineError(f"cannot derive a version from {identity!r}: pass --version")
    host = doc["host"]
    entry = {"tool": tool, "source_tool": source_tool}
    if tool == "crux":
        entry["version"] = version
    entry |= {"identity": identity, "os": host["os"], "host": {name: host.get(name) for name in HOST_FIELDS},
              "seed": doc["settings"]["seed"], "format_version": doc["generator"]["format_version"],
              "measure_version": measure_version, "commit": commit, "source": source}
    return entry


def add_entry(index, entry):
    """Replace the entry with the same (tool, source_tool, source), else append; entries stay sorted."""
    def ident(e):
        return e["tool"], e.get("source_tool", e["tool"]), e["source"]
    index["entries"] = sorted([e for e in index["entries"] if ident(e) != ident(entry)] + [entry],
                              key=lambda e: (e["tool"], e.get("version", ""), e["os"], e["source"]))
    return index


def main(argv=None):
    parser = argparse.ArgumentParser(description="Reference cache index (T1.3).")
    sub = parser.add_subparsers(dest="command", required=True)
    add = sub.add_parser("add", help="add / replace an index entry from a result JSON")
    add.add_argument("--source", type=Path, required=True, help="result JSON (under the repo)")
    add.add_argument("--tool", required=True, choices=("crux", "c", "cpp"))
    add.add_argument("--source-tool", help="row name in the source (default: --tool)")
    add.add_argument("--commit", required=True, help="revision the rows were measured at")
    add.add_argument("--version", help="crux: what --baseline-version names (default: from the identity)")
    add.add_argument("--measure-version", type=int, default=MEASURE_VERSION)
    add.add_argument("--index", type=Path, default=DEFAULT_INDEX)
    args = parser.parse_args(argv)
    try:
        source = args.source.resolve().relative_to(ROOT).as_posix()
        done = subprocess.run(["git", "-C", str(ROOT), "rev-parse", "--verify", args.commit + "^{commit}"],
                              capture_output=True, text=True)
        if done.returncode:
            raise BaselineError(f"unknown revision {args.commit}")
        entry = entry_from_document(json.loads(args.source.read_text(encoding="utf-8")), source, args.tool,
                                    done.stdout.strip(), args.source_tool, args.version, args.measure_version)
    except (BaselineError, ValueError, OSError) as error:
        print(f"bench_baselines: {error}", file=sys.stderr)
        return 2
    index = add_entry(load_index(args.index), entry)
    args.index.parent.mkdir(parents=True, exist_ok=True)
    args.index.write_text(json.dumps(index, indent=1) + "\n", encoding="utf-8")
    print(f"{args.index}: {entry['tool']} {entry.get('version', '')} {entry['os']} <- {source}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
