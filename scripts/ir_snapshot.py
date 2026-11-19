"""Snapshot the LLVM IR the compiler emits for a fixture corpus, and diff two snapshots.

  freeze SUITE_RUN CORPUS     copy every */main.cx fixture dir left by a test_compiler.py run
  snapshot COMPILER CORPUS OUT  build each fixture (plain + --trace-resources), keep its IR
                                (the ir/<cgu>.ll texts concatenated in CGU order, P1c D35)
  diff A B [--normalize-prologue] [--normalize-host]
  verify SNAPSHOT [--llvm-as PATH]  parse + verify every snapshot .ll with llvm-as

The IR embeds the absolute source path, so both compilers must snapshot the same frozen
corpus. --normalize-prologue compares each function's entry-block alloca prologue as a sorted
multiset, renumbers %otN/%matchN/%deferN by first use in the body and drops allocas the body
never references (reported); everything after the prologue must match exactly.
--normalize-host compares snapshots taken on different hosts (Windows vs Linux): the embedded
source path globals, the target datalayout + triple and the non-Windows "probe-stack" attribute are masked.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
import difflib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

MODES = {"plain": [], "trace": ["--trace-resources"]}


def fixtures(corpus):
    return sorted(path.parent for path in corpus.rglob("main.cx") if ".crux" not in path.parent.parts)


def freeze(args):
    source, corpus = args.suite_run.resolve(), args.corpus.resolve()
    if corpus.exists():
        sys.exit(f"{corpus} exists; choose a new corpus directory")
    # Fixture dirs may nest modules (and further main.cx files); copy each top-level dir whole.
    for folder in sorted(source.iterdir()):
        if folder.is_dir() and folder.name != ".crux":
            shutil.copytree(folder, corpus / folder.name,
                            ignore=shutil.ignore_patterns(".crux", "*.exe", "*.o", "*.obj", "*.pdb", "*.ilk"))
    print(f"froze {len(fixtures(corpus))} fixtures into {corpus}")


def build(compiler, corpus, out, folder, mode):
    name = folder.relative_to(corpus).as_posix()
    work = out / "work" / mode / name
    work.mkdir(parents=True, exist_ok=True)
    binary = work / ("program.exe" if os.name == "nt" else "program")
    command = [str(compiler), "build", str(folder / "main.cx"), "-o", str(binary), "--format", "json",
               "--cache-root", str(work / "cache"), "--emit-llvm", *MODES[mode]]
    try:
        run = subprocess.run(command, cwd=folder, capture_output=True, text=True, encoding="utf-8",
                             errors="replace", timeout=120)
    except subprocess.TimeoutExpired:
        return name, mode, "timeout"
    status = "ok"
    if run.returncode:
        try:
            diagnostics = json.loads(run.stdout)["diagnostics"]
            status = diagnostics[0]["code"] if diagnostics else f"exit {run.returncode}"
        except (json.JSONDecodeError, KeyError):
            status = f"exit {run.returncode}"
    irs = None
    for metadata in (work / "cache").glob("cache/*/metadata.json"):
        if Path(json.loads(metadata.read_text())["output"]) == binary:
            # One text per CGU (P1c D35), concatenated in CGU order.
            irs = sorted((metadata.parent / "ir").glob("*.ll"), key=lambda path: int(path.stem))
    if status == "ok" and not irs:
        status = "no-ir"
    if irs:
        target = out / "ir" / mode / (name + ".ll")
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(b"".join(path.read_bytes() for path in irs))
    shutil.rmtree(work, ignore_errors=True)
    return name, mode, status


def snapshot(args):
    compiler, corpus, out = args.compiler.resolve(), args.corpus.resolve(), args.out.resolve()
    if out.exists():
        sys.exit(f"{out} exists; choose a new snapshot directory")
    out.mkdir(parents=True)
    jobs = [(folder, mode) for folder in fixtures(corpus) for mode in MODES]
    index = {"compiler": str(compiler), "corpus": str(corpus), "status": {}}
    with ThreadPoolExecutor(args.jobs) as pool:
        for done, (name, mode, status) in enumerate(
                pool.map(lambda job: build(compiler, corpus, out, *job), jobs), 1):
            index["status"][f"{mode}/{name}"] = status
            if done % 200 == 0:
                print(f"{done}/{len(jobs)}", flush=True)
    shutil.rmtree(out / "work", ignore_errors=True)
    (out / "index.json").write_text(json.dumps(index, indent=1, sort_keys=True) + "\n", encoding="utf-8")
    ok = sum(status == "ok" for status in index["status"].values())
    print(f"{len(jobs)} builds, {ok} with IR, snapshot {out}")


ALLOCA = re.compile(r"^  (%[\w.$]+) = alloca ")
STORE = re.compile(r"^  store .+, ptr (%[\w.$]+)$")
FAMILY = re.compile(r"%(otlive|ot|match|defer)(\d+)(?!\d)")


def normalize_function(lines, stats):
    """lines: the body of one define, from 'entry:' through '}'."""
    if not lines or lines[0] != "entry:":
        return lines
    groups, i = [], 1
    while i < len(lines):
        match = ALLOCA.match(lines[i])
        if not match:
            break
        group, name = [lines[i]], match[1]
        i += 1
        while i < len(lines) and (store := STORE.match(lines[i])) and store[1] == name:
            group.append(lines[i])
            i += 1
        groups.append((name, group))
    body = lines[i:]
    text = "\n".join(body)
    order = {}
    for match in FAMILY.finditer(text):
        key = ("ot" if match[1] == "otlive" else match[1], match[2])
        order.setdefault(key, len([k for k in order if k[0] == key[0]]))
    referenced = set(re.findall(r"%[\w.$]+", text))
    kept = []
    for name, group in groups:
        if name not in referenced:
            stats["dropped_allocas"] += 1
            continue
        kept.append(group)

    def rename(match):
        key = ("ot" if match[1] == "otlive" else match[1], match[2])
        return f"%{match[1]}#{order[key]}" if key in order else match[0]

    prologue = sorted("\n".join(FAMILY.sub(rename, line) for line in group) for group in kept)
    return ["entry:", *prologue, *(FAMILY.sub(rename, line) for line in body)]


def normalize(text, stats):
    out, function = [], None
    for line in text.splitlines():
        if function is None:
            out.append(line)
            if line.startswith("define ") and line.endswith("{"):
                function = []
        else:
            function.append(line)
            if line == "}":
                out.extend(normalize_function(function, stats))
                function = None
    return "\n".join(out) + "\n"


HOST_SOURCE = re.compile(r'^(@\.source(?:\.\d+)?) = private unnamed_addr constant \[\d+ x i8\] c".*"$', re.M)
HOST_TRIPLE = re.compile(r'^target triple = ".*"$', re.M)
HOST_LAYOUT = re.compile(r'^target datalayout = ".*"$', re.M)


def normalize_host(text):
    text = HOST_SOURCE.sub(r"\1 = <source path>", text)
    text = HOST_TRIPLE.sub("target triple = <host>", text)
    text = HOST_LAYOUT.sub("target datalayout = <host>", text)
    return text.replace(' "probe-stack"="inline-asm"', "")


def diff(args):
    a, b = args.a.resolve(), args.b.resolve()
    status_a = json.loads((a / "index.json").read_text())["status"]
    status_b = json.loads((b / "index.json").read_text())["status"]
    failures = 0
    if status_a != status_b:
        changed = sorted(k for k in set(status_a) | set(status_b) if status_a.get(k) != status_b.get(k))
        print(f"build status differs for {len(changed)} fixtures, e.g. "
              + ", ".join(f"{k}: {status_a.get(k)} -> {status_b.get(k)}" for k in changed[:5]))
        failures += len(changed)
    files_a = {p.relative_to(a / "ir").as_posix() for p in (a / "ir").rglob("*.ll")}
    files_b = {p.relative_to(b / "ir").as_posix() for p in (b / "ir").rglob("*.ll")}
    if files_a != files_b:
        print(f"IR file sets differ: {len(files_a ^ files_b)}")
        failures += len(files_a ^ files_b)
    stats_a, stats_b = {"dropped_allocas": 0}, {"dropped_allocas": 0}
    identical = raw_diff = 0
    shown = 0
    for name in sorted(files_a & files_b):
        text_a = (a / "ir" / name).read_text(encoding="utf-8")
        text_b = (b / "ir" / name).read_text(encoding="utf-8")
        if args.normalize_host:
            text_a, text_b = normalize_host(text_a), normalize_host(text_b)
        if text_a == text_b:
            identical += 1
            if args.normalize_prologue:
                normalize(text_a, stats_a)
                normalize(text_b, stats_b)
            continue
        raw_diff += 1
        if args.normalize_prologue:
            text_a, text_b = normalize(text_a, stats_a), normalize(text_b, stats_b)
            if text_a == text_b:
                continue
        failures += 1
        if shown < args.show:
            shown += 1
            print(f"--- {name}")
            sys.stdout.writelines(list(difflib.unified_diff(text_a.splitlines(True), text_b.splitlines(True),
                                                            "a/" + name, "b/" + name, n=2))[:60])
    print(f"{len(files_a & files_b)} IR files: {identical} byte-identical, {raw_diff} differ raw"
          + (f", {failures} differ after prologue normalization; unreferenced allocas dropped "
             f"a={stats_a['dropped_allocas']} b={stats_b['dropped_allocas']}" if args.normalize_prologue else ""))
    sys.exit(1 if failures else 0)


def verify(args):
    snapshot_dir = args.snapshot.resolve()
    files = sorted((snapshot_dir / "ir").rglob("*.ll"))

    def check(path):
        # A snapshot file is the CGU texts concatenated (P1c D35); each CGU is its own module,
        # starting at the lowering header line.
        text = path.read_text(encoding="utf-8")
        parts = re.split(r"(?m)^(?=; Crux typed value lowering)", text)
        for part in (part for part in parts if part.strip()):
            run = subprocess.run([args.llvm_as, "-", "-o", os.devnull], input=part, capture_output=True,
                                 text=True, encoding="utf-8", errors="replace")
            if run.returncode:
                return path, run.returncode, run.stderr
        return path, 0, ""

    failures = []
    with ThreadPoolExecutor(args.jobs) as pool:
        for path, code, err in pool.map(check, files):
            if code:
                failures.append((path, err))
    for path, err in failures[:args.show]:
        print(f"--- {path.relative_to(snapshot_dir).as_posix()}\n{err.strip()[:2000]}")
    print(f"{len(files)} IR files verified with {args.llvm_as}: {len(failures)} rejected")
    sys.exit(1 if failures or not files else 0)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest="command", required=True)
    command = commands.add_parser("freeze")
    command.add_argument("suite_run", type=Path)
    command.add_argument("corpus", type=Path)
    command.set_defaults(handler=freeze)
    command = commands.add_parser("snapshot")
    command.add_argument("compiler", type=Path)
    command.add_argument("corpus", type=Path)
    command.add_argument("out", type=Path)
    command.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 2) // 2))
    command.set_defaults(handler=snapshot)
    command = commands.add_parser("diff")
    command.add_argument("a", type=Path)
    command.add_argument("b", type=Path)
    command.add_argument("--normalize-prologue", action="store_true")
    command.add_argument("--normalize-host", action="store_true",
                         help="mask source path globals, target triple and probe-stack attributes")
    command.add_argument("--show", type=int, default=3, help="unified diffs to print")
    command.set_defaults(handler=diff)
    command = commands.add_parser("verify")
    command.add_argument("snapshot", type=Path)
    command.add_argument("--llvm-as", default=shutil.which("llvm-as") or "/usr/lib/llvm-23/bin/llvm-as")
    command.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 2) // 2))
    command.add_argument("--show", type=int, default=3, help="rejections to print")
    command.set_defaults(handler=verify)
    args = parser.parse_args()
    args.handler(args)


if __name__ == "__main__":
    main()
