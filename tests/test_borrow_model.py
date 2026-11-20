"""Differential borrow-model test (r4-foundations.md R4a a2, D108).

    python -I tests/test_borrow_model.py <cruxc> <work dir> [--seeds N] [--start S] [--jobs J]
                                         [--tier fast|slow] [--record]

1. Self-test: the model's verdict on hand cases and the modelled adversarial seeds
   (generics-borrowing.md "Adversarial catalogue" K1-K8) must equal the expected verdict.
2. Generated programs (seeds S..S+N-1) are checked by the model and by `cruxc check`; each is
   classified:
     agree       both accept, or both reject
     imprecise   model accepts, compiler E0902 (conservative analysis)
     over-strict model accepts, compiler rejects with a borrow error (E02xx)
     unsound     compiler accepts, model rejects            -> gate: must be 0
     invalid     any other compiler diagnostic / crash      -> generator bug, must be 0
   imprecise and over-strict must not exceed the tier's recorded baseline
   (tests/borrow_model/baseline.json; --record rewrites it, the commit says why).
3. The K seeds' compiler verdicts must equal seeds.RECORDED (r4-foundations.md Notes a2); a step
   that changes one updates the record with the reason in its commit.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import json
import os
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent / "borrow_model"
sys.dont_write_bytecode = True  # no __pycache__ in the source tree
sys.path.insert(0, str(HERE))

import gen  # noqa: E402
import model  # noqa: E402
import seeds  # noqa: E402

BASELINE = HERE / "baseline.json"
BUDGET = 200_000


def compile_verdict(cruxc, path):
    """-> ('accept' | 'reject' | 'imprecise' | 'invalid', codes, detail)."""
    try:
        r = subprocess.run([cruxc, "check", str(path), "--format", "json", "--borrow-work-scale", "0"],
                           capture_output=True, text=True, timeout=120)
    except subprocess.TimeoutExpired:
        return "invalid", [], "timeout"
    try:
        data = json.loads(r.stdout)
    except ValueError:
        return "invalid", [], f"exit {r.returncode}: {r.stderr[-300:]}"
    codes = [d["code"] for d in data.get("diagnostics", []) if d.get("severity", "error") == "error"]
    if r.returncode == 0 and data.get("status") == "success":
        return "accept", codes, ""
    # E02xx borrow errors and E0301 result obligations (R4a.7 seeds) are model rejects.
    if codes and all(c.startswith("E02") or c in ("E0301", "E0902") for c in codes):
        if all(c == "E0902" for c in codes):
            return "imprecise", codes, ""
        return "reject", codes, ""
    msgs = "; ".join(f"{d['code']} {d['message']}" for d in data.get("diagnostics", []))
    return "invalid", codes, msgs[:300]


def classify(model_ok, compiler):
    if compiler == "invalid":
        return "invalid"
    if model_ok:
        return {"accept": "agree", "imprecise": "imprecise", "reject": "over_strict"}[compiler]
    return "unsound" if compiler == "accept" else "agree"


def run_seed(cruxc, work, seed):
    program = gen.generate(seed)
    text = gen.render(program)
    try:
        verdict = model.check(program, BUDGET)
        model_ok, why = verdict.ok, f"{verdict.function}: {verdict.kind} {verdict.detail}"
    except model.Budget:
        return seed, "model_budget", "", [], text
    path = work / f"s{seed}.cx"
    path.write_text(text, encoding="utf-8")
    compiler, codes, detail = compile_verdict(cruxc, path)
    cls = classify(model_ok, compiler)
    if cls == "agree":
        path.unlink()
        cls = "agree_accept" if model_ok else "agree_reject"
    return seed, cls, why if not model_ok else detail, codes, text


def self_test():
    failures = []
    for name, program, expect in seeds.model_cases():
        got = model.check(program, BUDGET).ok
        if got != expect:
            failures.append(f"model case {name}: expected {'accept' if expect else 'reject'}")
    return failures


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("cruxc")
    ap.add_argument("work")
    ap.add_argument("--tier", choices=["fast", "slow"], default="fast")
    ap.add_argument("--seeds", type=int)
    ap.add_argument("--start", type=int, default=0)
    ap.add_argument("--jobs", type=int, default=min(8, os.cpu_count() or 2))
    ap.add_argument("--record", action="store_true")
    ap.add_argument("--no-baseline", action="store_true", help="report only (fail-on-old runs)")
    args = ap.parse_args()
    baseline = json.loads(BASELINE.read_text(encoding="utf-8")) if BASELINE.exists() else {}
    tier = baseline.get(args.tier, {})
    count = args.seeds or tier.get("seeds") or (300 if args.tier == "fast" else 20000)
    work = Path(args.work)
    work.mkdir(parents=True, exist_ok=True)
    for stale in work.glob("s*.cx"):  # disagreements of an earlier run
        stale.unlink()

    failures = self_test()
    print(f"self-test: {len(seeds.model_cases()) - len(failures)}/{len(seeds.model_cases())} model cases")

    for sid, text, target in seeds.compiler_seeds():
        path = work / f"{sid}.cx"
        path.write_text(text, encoding="utf-8")
        compiler, codes, detail = compile_verdict(args.cruxc, path)
        print(f"seed {sid}: target {target}; cruxc {compiler} {','.join(codes) or '-'} {detail[:80]}")
        got = "accept" if compiler == "accept" else ",".join(sorted(set(codes))) or compiler
        want = seeds.RECORDED.get(sid)
        if got != want:
            failures.append(f"seed {sid}: cruxc {got}, recorded {want}")

    counts = {k: 0 for k in ("agree_accept", "agree_reject", "imprecise", "over_strict", "unsound",
                             "invalid", "model_budget")}
    examples = {}
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        jobs = [pool.submit(run_seed, args.cruxc, work, s) for s in range(args.start, args.start + count)]
        for job in concurrent.futures.as_completed(jobs):
            seed, cls, why, codes, text = job.result()
            counts[cls] += 1
            examples.setdefault(cls, []).append((seed, why, codes))
    for cls in ("unsound", "invalid", "model_budget", "over_strict", "imprecise"):
        for seed, why, codes in sorted(examples.get(cls, []))[:5]:
            print(f"  {cls} seed {seed}: {','.join(codes) or '-'} {why[:120]}  ({work / f's{seed}.cx'})")
    line = " ".join(f"{k}={v}" for k, v in counts.items())
    print(f"borrow-model {args.tier} seeds {args.start}..{args.start + count - 1}: {line}")

    if counts["unsound"]:
        failures.append(f"unsound = {counts['unsound']} (compiler accepts, model rejects)")
    if counts["invalid"]:
        failures.append(f"invalid = {counts['invalid']} (generator emitted a non-borrow error)")
    if counts["model_budget"]:
        failures.append(f"model_budget = {counts['model_budget']}")
    if args.record:
        baseline[args.tier] = {"seeds": count, "start": args.start,
                               "imprecise": counts["imprecise"], "over_strict": counts["over_strict"]}
        BASELINE.write_text(json.dumps(baseline, indent=2) + "\n", encoding="utf-8")
        print(f"recorded {args.tier} baseline")
    elif not args.no_baseline:
        if not tier or tier.get("seeds") != count or tier.get("start", 0) != args.start:
            failures.append(f"no {args.tier} baseline for seeds {args.start}+{count}")
        else:
            for k in ("imprecise", "over_strict"):
                if counts[k] > tier[k]:
                    failures.append(f"{k} = {counts[k]} > baseline {tier[k]}")
    for f in failures:
        print("FAIL:", f)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
