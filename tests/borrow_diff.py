"""Borrow verdict differential between two compilers (borrow-sparse.md sp1, D171).

    python -I tests/borrow_diff.py --reference <cruxc> --candidate <cruxc> --work <dir>
                                   [--tier fast|slow] [--seeds N] [--jobs J] [--only a,b]
                                   [--reference-env K=V ...] [--candidate-env K=V ...]
    python -I tests/borrow_diff.py --oracle <cruxc> --work <dir> [same options]
    python -I tests/borrow_diff.py --logs <dir A> <dir B>

Both compilers check the same programs with CRUX_INTERNAL_BORROW_LOG=<dir> set (one JSON line per borrow-checked
body, written by `check_borrow_functions`); the two logs are compared body by body, key (source hash, function,
function start). Corpora (--only picks by name, default all):
  model      borrow-model generator seeds (tests/borrow_model): fast = baseline.json fast seeds, slow = its slow tier
  seeds      seeds.py compiler seeds (K / P / R)
  examples   every examples/**/*.cx and tests/**/*.cx, as entry files
  shapes     borrow_shapes.scaling_probes at n = 15 and 60 (budget lifted), the loan chain with a rejecting tail,
             the nested-loop depth cases
  budget     borrow_shapes.budget_cases at the default budget (the E0002 refusals)
`--oracle <cruxc>` (sp6b) runs one compiler on both sides: reference CRUX_INTERNAL_BORROW_DENSE=1 (the dense
oracle, D176), candidate the default (the sp6 sparse engine); --*-env adds to either side. Every log record
must name the engine its side asked for (`engine`), else a hard `engine` difference: the switch never reached it.
The sparse engine replays a body it rejects with the dense engine for the diagnostic (D182); the `info:` line counts
those replays, their time and how often the sparse engine's own first error differs (informational, never a diff).
`--logs` compares two existing log directories instead (e.g. the CRUX_INTERNAL_BORROW_LOG directories of two full
ctest runs: the variable passes through ctest to every compiler invocation). Run those with
`ctest -L fast -E "^lsp-([0-9]+|bench|incremental)$"`: the language-server tests are timing driven (which intermediate document
versions get analysed varies run to run), so their bodies differ even base against base.

A body checked several times (different flags, e.g. the borrow-work scale) keeps every record: per key the two sides
are compared as multisets of verdicts, so log / pid order never matters (a different repeat count is soft).

Hard differences (exit 1): a body on one side only, a different verdict (accept / reject), and for bodies with
exactly one error on both sides a different code or primary span (D171). Soft, listed: error count, message,
related notes (multi-error bodies may name another real error). Work units are summarised, never a difference:
a candidate engine changes them by design. Expected (D409, counted + listed, never hard / soft): a reference E0002
budget refusal the candidate accepts, and the bodies only the candidate checked in that file.
Prints the counts and the first 20 differences.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import json
import os
import re
import subprocess
import sys
import time
from collections import Counter
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.dont_write_bytecode = True  # no __pycache__ in the source tree
sys.path.insert(0, str(ROOT / "tests"))
sys.path.insert(0, str(ROOT / "tests" / "borrow_model"))

import borrow_shapes  # noqa: E402
import gen  # noqa: E402
import seeds  # noqa: E402

TIMEOUT_S = 600
SHAPE_SIZES = (15, 60)
SHOWN = 20
CORPORA = ("model", "seeds", "examples", "shapes", "budget")
# --oracle: both engine switches set on both sides, so an inherited variable cannot pick the engine.
# D452: the candidate runs every body sparse (small-body dense cutoff off), or the oracle would compare
# dense with dense on small bodies.
ORACLE_ENV = {"reference": {"CRUX_INTERNAL_BORROW_DENSE": "1"},
              "candidate": {"CRUX_INTERNAL_BORROW_DENSE": "", "CRUX_INTERNAL_BORROW_SMALL": "0"}}


def baseline_tier(tier):
    data = json.loads((ROOT / "tests" / "borrow_model" / "baseline.json").read_text(encoding="utf-8"))
    return data[tier]


def build_corpus(names, work, tier, seed_count):
    """-> [(label, path, extra check args)]; programs are written under `work`/corpus."""
    corpus = []
    folder = work / "corpus"
    folder.mkdir(parents=True, exist_ok=True)
    lifted = ["--borrow-work-scale", "0"]

    def program(label, text, args):
        path = folder / f"{label.replace('/', '_').replace(':', '_')}.cx"
        path.write_text(text, encoding="utf-8")
        corpus.append((label, path, args))

    if "model" in names:
        info = baseline_tier(tier)
        count = seed_count or info["seeds"]
        for seed in range(info.get("start", 0), info.get("start", 0) + count):
            program(f"model/s{seed}", gen.render(gen.generate(seed)), lifted)
    if "seeds" in names:
        for sid, text, _target in seeds.compiler_seeds():
            program(f"seeds/{sid}", text, lifted)
    if "examples" in names:
        for top in ("examples", "tests"):
            for path in sorted((ROOT / top).rglob("*.cx")):
                corpus.append((f"{top}/{path.relative_to(ROOT / top).as_posix()}", path, []))
    if "shapes" in names:
        for n in SHAPE_SIZES:
            for name, body in borrow_shapes.scaling_probes(n).items():
                program(f"shapes/{name}-{n}", "module scaling; " + body, lifted)
            program(f"shapes/chain-reject-{n}", borrow_shapes.loan_chain(n, "y = 1;"), lifted)
            program(f"shapes/chain-wrapped-{n}", borrow_shapes.loan_chain(n, "", 2), lifted)
            program(f"shapes/stores-{n}", "module scaling; " + borrow_shapes.stores(n), lifted)
            program(f"shapes/stores-reject-{n}", "module scaling; " + borrow_shapes.stores(n, True), lifted)
            for name, text in borrow_shapes.liveness_depth_cases(n).items():
                program(f"shapes/depth-{name}-{n}", text, lifted)
            for name, body in borrow_shapes.matrix_shapes(n).items():
                program(f"shapes/{name}-{n}", "module matrix; " + body, lifted)
    if "budget" in names:
        for name, (_function, text) in borrow_shapes.budget_cases().items():
            program("budget/" + name.replace(" ", "-"), "module budget; " + text + " fn main() {}", [])
    return corpus


def parse_env(pairs):
    env = {}
    for pair in pairs or []:
        key, _, value = pair.partition("=")
        if not key or not _:
            raise SystemExit(f"bad --*-env {pair!r}: expected NAME=VALUE")
        env[key] = value
    return env


def run_side(cruxc, env_extra, logs, item):
    label, path, args = item
    env = dict(os.environ, CRUX_INTERNAL_BORROW_LOG=str(logs), **env_extra)
    process = subprocess.Popen([str(cruxc), "check", str(path), "--format", "json", *args], stdout=subprocess.PIPE,
                               stderr=subprocess.PIPE, text=True, encoding="utf-8", errors="replace", env=env,
                               cwd=str(path.parent))
    try:
        process.communicate(timeout=TIMEOUT_S)
    except subprocess.TimeoutExpired:
        process.kill()
        process.communicate()
        return label, process.pid, "timeout"
    return label, process.pid, process.returncode


def remove_stale(path, tries=20):
    """Unlink a previous run's log. On Windows a just-exited compiler (or a scanner) can still hold the file
    (WinError 32), so retry briefly; stale records must not reach `read_logs`, so give up loudly."""
    for attempt in range(tries):
        try:
            path.unlink()
            return
        except FileNotFoundError:
            return
        except PermissionError:
            if attempt + 1 == tries:
                raise
            time.sleep(0.25)


def read_logs(folder):
    """-> ({key: [records, file order]}, {key: label from the first file stem}, bad lines).

    The same body is checked more than once under different flags (budget scale, ...) and can get different
    verdicts, so every record is kept; `compare` matches them as a multiset, never by log order."""
    records, files, bad = {}, {}, 0
    for path in sorted(folder.glob("*.jsonl")):
        for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
            try:
                record = json.loads(line)
                key = (record["hash"], record["function"], record["start"])
            except (ValueError, KeyError):
                bad += 1
                continue
            records.setdefault(key, []).append(record)
            files.setdefault(key, path.stem)
    return records, files, bad


def signature(record):
    """What a verdict is made of (units excluded: a candidate engine changes them by design); sorts by verdict first."""
    return (record["verdict"], record.get("code") or "", record.get("errors", 0), json.dumps(record.get("span")),
            record.get("message") or "", json.dumps(record.get("related")))


def units_masked(record):
    """The message with an E0002 refusal's spent units masked: they are work units (never a difference), and a
    candidate engine charges them in another order by design, so it crosses the budget at another count."""
    message = record.get("message") or ""
    return re.sub(r"\(\d+ > ", "(N > ", message) if record.get("code") == "E0002" else message


def group(value):
    """A key's value (one record or a list) -> {signature: [records]}."""
    groups = {}
    for record in value if isinstance(value, list) else [value]:
        groups.setdefault(signature(record), []).append(record)
    return groups


def compare(reference, candidate):
    """-> (stats, counts, differences); counts key (hard | soft, kind); a difference = (hard, kind, key, detail).

    Per key the records of each side are a multiset of signatures. Equal signatures cancel (a different repeat
    count is soft); the rest are paired in sorted order (verdict first) and compared; an unpaired one is a hard
    `missing`. Equal inputs give 0 differences whatever the file order."""
    stats, counts = Counter(), Counter()
    diffs = []

    def note(hard, kind, key, detail):
        # hard None = expected (D409): counted + printed, neither hard nor soft
        counts[("hard" if hard else "expected" if hard is None else "soft", kind)] += 1
        diffs.append((hard, kind, key, detail))

    budget_files = {}  # hash -> first start the reference refused for budget (its check stopped there)

    def pair(key, a, b):
        stats["compared"] += 1
        stats["accept" if a["verdict"] == "accept" else "reject"] += 1
        if a["units"] != b["units"]:
            stats["units_differ"] += 1
        if a["verdict"] == "reject" and a.get("code") == "E0002" and b["verdict"] == "accept":
            # D409: the reference ran out of its work budget, the candidate fit it: an engine-cost
            # difference, not a verdict bug (a candidate E0002 the reference accepts stays hard)
            budget_files[key[0]] = min(budget_files.get(key[0], key[2]), key[2])
            note(None, "budget", key, "reject E0002 -> accept")
            return
        if a["verdict"] != b["verdict"]:
            note(True, "verdict", key, f"{a['verdict']} {a.get('code', '')} -> {b['verdict']} {b.get('code', '')}")
            return
        if a["verdict"] == "accept":
            return
        one_error = a["errors"] == 1 and b["errors"] == 1
        if a["code"] != b["code"]:
            note(one_error, "code", key, f"{a['code']} -> {b['code']}")
        if a["span"] != b["span"]:
            note(one_error, "span", key, f"{a['code']} {a['span']} -> {b['code']} {b['span']}")
        if a["errors"] != b["errors"]:
            note(False, "errors", key, f"{a['errors']} -> {b['errors']}")
        if units_masked(a) != units_masked(b):
            note(False, "message", key, f"{a['message']!r} -> {b['message']!r}")
        if a["related"] != b["related"]:
            note(False, "related", key, f"{a['related']} -> {b['related']}")

    for key in sorted(set(reference) | set(candidate)):
        if key not in reference or key not in candidate:
            note(True, "missing", key, "only in " + ("candidate" if key not in reference else "reference"))
            continue
        ga, gb = group(reference[key]), group(candidate[key])
        for sig in sorted(set(ga) & set(gb)):
            pair(key, ga[sig][0], gb[sig][0])
            if sorted(r["units"] for r in ga[sig]) != sorted(r["units"] for r in gb[sig]) and \
                    ga[sig][0]["units"] == gb[sig][0]["units"]:
                stats["units_differ"] += 1
            if len(ga[sig]) != len(gb[sig]):
                note(False, "repeats", key, f"{sig[0]} {sig[1]} checked {len(ga[sig])}x -> {len(gb[sig])}x")
        only_a, only_b = sorted(set(ga) - set(gb)), sorted(set(gb) - set(ga))
        for sig_a, sig_b in zip(only_a, only_b):
            pair(key, ga[sig_a][0], gb[sig_b][0])
        for side, rest in (("reference", only_a[len(only_b):]), ("candidate", only_b[len(only_a):])):
            for sig in rest:
                note(True, "missing", key, f"{sig[0]} {sig[1]} only in {side}")
    # D409: a body only the candidate checked after the reference's budget refusal in that file (the
    # reference's check stops there) is part of that expected difference; one before it stays hard
    for i, (hard, kind, key, detail) in enumerate(diffs):
        if hard and kind == "missing" and key[0] in budget_files and detail == "only in candidate" \
                and key[2] > budget_files[key[0]]:
            counts[("hard", kind)] -= 1
            counts[("expected", "budget")] += 1
            diffs[i] = (None, "budget", key, "only in candidate (reference refused the file's budget)")
    for level_kind in [k for k, v in counts.items() if v == 0]:
        del counts[level_kind]
    return stats, counts, diffs


def report(stats, counts, diffs, sizes, labels):
    hard = sum(v for (level, _), v in counts.items() if level == "hard")
    soft = sum(v for (level, _), v in counts.items() if level == "soft")
    print(f"bodies: reference {sizes[0]}, candidate {sizes[1]}, compared {stats['compared']} "
          f"(accept {stats['accept']}, reject {stats['reject']}), units differ in {stats['units_differ']}")
    detail = lambda level: ", ".join(f"{kind} {v}" for (lv, kind), v in sorted(counts.items()) if lv == level) or "-"
    expected = sum(v for (level, _), v in counts.items() if level == "expected")
    print(f"diffs: hard {hard} ({detail('hard')}); soft {soft} ({detail('soft')})"
          + (f"; expected {expected} ({detail('expected')})" if expected else ""))
    for hard_flag, kind, key, text in sorted(diffs, key=lambda d: not d[0])[:SHOWN]:
        where = labels.get(key, "")
        tag = "HARD" if hard_flag else "expected" if hard_flag is None else "soft"
        print(f"  {tag} {kind} {key[1]}@{key[2]} {where} {key[0][:12]}: {text[:300]}")
    if len(diffs) > SHOWN:
        print(f"  ... {len(diffs) - SHOWN} more")
    return hard


def replay_info(records):
    """D182: candidate bodies the sparse engine rejected and replayed with the dense engine; `differs` = the
    sparse engine's own first error (code or span) is not the replayed diagnostic. Informational, never a
    difference: it keeps sparse error-path bugs visible while the diagnostics come from the replay.
    `addressed misses` (D188, sp6d3): bodies whose loan root fell outside A and were rerun dense."""
    rows = [r for value in records.values() for r in value if "replay" in r]
    differs = sum(1 for r in rows if (r["replay"]["code"], r["replay"]["span"]) != (r.get("code"), r.get("span")))
    ms = sum(r["replay"]["us"] for r in rows) / 1000
    units = sum(r["replay"]["units"] for r in rows)
    misses = sum(1 for value in records.values() for r in value if r.get("miss"))
    return (f"info: replays {len(rows)} ({ms:.1f} ms, {units} units), sparse first error differs {differs}, "
            f"addressed misses {misses}")


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--reference")
    ap.add_argument("--candidate")
    ap.add_argument("--oracle", metavar="CRUXC", help="one compiler: dense engine (reference) vs sparse (candidate)")
    ap.add_argument("--logs", nargs=2, metavar=("A", "B"), help="compare two existing log directories")
    ap.add_argument("--work", help="scratch directory (C:\\repos\\tmp\\<short>): corpus + logs, recreated")
    ap.add_argument("--tier", choices=["fast", "slow"], default="fast")
    ap.add_argument("--seeds", type=int, help="model seeds (default: the tier's baseline.json count)")
    ap.add_argument("--only", help="comma-separated corpora: " + ",".join(CORPORA))
    ap.add_argument("--jobs", type=int, default=min(8, os.cpu_count() or 2))
    ap.add_argument("--reference-env", action="append", metavar="NAME=VALUE")
    ap.add_argument("--candidate-env", action="append", metavar="NAME=VALUE")
    args = ap.parse_args(argv)

    if args.logs:
        a, b = (read_logs(Path(p)) for p in args.logs)
        stats, counts, diffs = compare(a[0], b[0])
        return 1 if report(stats, counts, diffs, (len(a[0]), len(b[0])), {**a[1], **b[1]}) or a[2] or b[2] else 0
    if args.oracle:
        if args.reference or args.candidate:
            ap.error("--oracle replaces --reference / --candidate")
        args.reference = args.candidate = args.oracle
    if not (args.reference and args.candidate and args.work):
        ap.error("--reference, --candidate and --work are required (or --oracle CRUXC, or --logs A B)")
    names = args.only.split(",") if args.only else list(CORPORA)
    unknown = [n for n in names if n not in CORPORA]
    if unknown:
        ap.error(f"unknown corpus {unknown}")
    work = Path(args.work)
    logs = {"reference": work / "log-reference", "candidate": work / "log-candidate"}
    for folder in logs.values():
        for stale in folder.glob("*.jsonl") if folder.exists() else []:
            remove_stale(stale)
        folder.mkdir(parents=True, exist_ok=True)
    corpus = build_corpus(names, work, args.tier, args.seeds)
    print(f"corpus: {len(corpus)} programs ({', '.join(names)}; tier {args.tier})", flush=True)
    oracle = ORACLE_ENV if args.oracle else {"reference": {}, "candidate": {}}
    sides = [("reference", args.reference, oracle["reference"] | parse_env(args.reference_env)),
             ("candidate", args.candidate, oracle["candidate"] | parse_env(args.candidate_env))]
    failed = Counter()
    pid_labels = {}
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        jobs = {pool.submit(run_side, cruxc, env, logs[side], item): side
                for item in corpus for side, cruxc, env in sides}
        for job in concurrent.futures.as_completed(jobs):
            label, pid, status = job.result()
            pid_labels.setdefault(str(pid), label)
            if status == "timeout":
                failed["timeout"] += 1
                print(f"  timeout {jobs[job]} {label}", flush=True)
            elif status not in (0, 1):
                # A crash / internal error (neither accept nor reject): a hard difference even when both
                # sides exit alike, since the run proves nothing about that program.
                failed["exit"] += 1
                print(f"  HARD exit {status} {jobs[job]} {label}", flush=True)
    (ref, ref_files, ref_bad), (cand, cand_files, cand_bad) = read_logs(logs["reference"]), read_logs(logs["candidate"])
    labels = {key: pid_labels.get(stem, stem) for key, stem in {**ref_files, **cand_files}.items()}
    stats, counts, diffs = compare(ref, cand)
    if args.oracle:
        for side, records, want in (("reference", ref, "dense"), ("candidate", cand, "sparse")):
            for key, rows in records.items():
                wrong = sum(1 for r in rows if r.get("engine") != want)
                if wrong:
                    counts[("hard", "engine")] += 1
                    diffs.append((True, "engine", key, f"{side}: {wrong} record(s) not from the {want} engine"))
    hard = report(stats, counts, diffs, (len(ref), len(cand)), labels) + failed["exit"]
    print(replay_info(cand))
    if failed or ref_bad or cand_bad:
        print(f"unreadable log lines: reference {ref_bad}, candidate {cand_bad}; timeouts {failed['timeout']}; "
              f"exit codes outside {{0, 1}} (hard) {failed['exit']}")
    return 1 if hard or failed or ref_bad or cand_bad else 0


if __name__ == "__main__":
    sys.exit(main())
