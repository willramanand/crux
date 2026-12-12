"""Differential harness: `--frontend=cxx` vs `--frontend=crux` in the same cruxc (P3,
docs/architecture/frontend-crux.md "Differential harness").

  frontend_diff.py CRUXC --mode MODE [--corpus DIR ...] [--scratch DIR] [--limit N] [--jobs N]
                   [--pending FILE] [--list]

Modes:
  version   the ABI handshake + the 8-thread selftest (CRUX_INTERNAL_FRONTEND_SELFTEST=threads),
            the corpus collected (counts per source), pending.txt parsed. Works from P3.0.
  diags     `check <file> --format json` under both frontends: stdout + exit status identical.
            From P3.1 the crux side lexes with the Crux lexer, so lex errors must match exactly.
  tokens    diags plus CRUX_INTERNAL_DUMP=tokens:<file>: every file / skipping / lazy-body lex
            of the run (the entry and each module it loads), compared as sorted blocks.
  ast       diags plus CRUX_INTERNAL_DUMP=ast:<file> (P3.2): the Module every parse() produced (the
            entry and each module it loads) and every lazily parsed body, as the text dump of
            src/frontend_dump.cpp, compared as sorted blocks.
  resolve   diags plus CRUX_INTERNAL_DUMP=resolve:<file> (P3.3): each loaded program's module
            resolution (src/resolve_dump.cpp `crux-resolve-1`: every unit's imports / paths /
            imported symbols / builtins, the import order), the Crux side from
            compiler/src/names/resolve.cx over the program's facts (shadow mode, D-P3.32).
  types     diags plus CRUX_INTERNAL_DUMP=types:<file> (P3.4a): what each full check's declare
            pass set (src/types_dump.cpp `crux-types-3`: nominal types + traits, link names, fn
            generics, poisoned / placeholder flags, the unit's diagnostics, the budgets), the Crux
            side from compiler/src/check/declare.cx (shadow mode, D-P3.33). A unit the Crux side
            marks `unsupported` takes the crux section on both sides (a counted skip, printed).
  borrow    diags plus CRUX_INTERNAL_DUMP=borrow:<file> (P3.5): each full borrow run's checked fns
            (src/borrow_dump.cpp `crux-borrow-1`: per fn its work units and diagnostics), the
            Crux side from compiler/src/borrow/ over the fns the C++ pass checked (shadow mode).
            A fn the Crux side marks `unsupported <reason>` takes the crux section on both sides
            (a counted skip, printed).
  summaries diags plus CRUX_INTERNAL_DUMP=summaries:<file> (P3.3c): the canonical
            `crux-summary-3` bytes collected after borrow checking, formatted and round-trip
            parsed through compiler/src/names/summary.cx on the Crux side.

Corpus (stable ids, sorted): every case of docs/{conformance,syntax_adjustment,c_interop}_cases.json
(`case:<file>/<id>`, materialized under --scratch as first_diag_parity.py does), every .cx under
stdlib/, examples/, tools/fmt-cx/, compiler/, tests/frontend_diff/ (the lex-error fixtures) and
tests/fuzz/*/ (repo-relative path), and every
*/main.cx under each --corpus DIR (a tests/test_compiler.py run dir; `corpus:<n>/<rel>`). The
generated 10k / 100k / Vortex shapes join from P3.1 (--gen, not yet).

pending.txt: one known diff per line, `<mode> <corpus id> <port-queue feature>`; `#` comments.
A compare mode fails on any diff not listed and on any listed entry of that mode that no longer
differs or is not in the corpus (stale). Exit 0 = clean, 1 = diffs / stale, 2 = usage / setup.
"""
import argparse
import os
import subprocess
import sys
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(Path(__file__).resolve().parent))
from first_diag_parity import case_fixtures  # noqa: E402

STUB_MODES = {}
COMPARE_MODES = ["diags", "tokens", "ast", "resolve", "types", "borrow", "summaries"]
DUMP_MODES = ("tokens", "ast", "resolve", "types", "borrow", "summaries")  # the modes that also compare a CRUX_INTERNAL_DUMP=<mode>:<file>
# --frontend=crux parses through the Crux parser (P3.2 hook, parse_hooked()): a crux run whose
# ast blocks are not headed `crux` shows up as a diff. CRUX_INTERNAL_AST_ROUNDTRIP=1 in the
# environment makes the crux side export the C++ parse and import it back (the arena-format
# proof: 0 ast diffs); CRUX_INTERNAL_PARSE_STATS=1 counts the files that fell back to C++.
PARSER_HOOKED = True
TREES = ["stdlib", "examples", "tools/fmt-cx", "compiler", "tests/syntax_fixtures"]
PENDING = ROOT / "tests" / "frontend_diff" / "pending.txt"


def collect(scratch, corpora):
    """[(id, path)] sorted by id, plus counts per source."""
    items, counts = [], {}
    cases = case_fixtures(scratch)
    for path in cases:
        rel = path.relative_to(scratch).parent.as_posix()
        items.append(("case:" + rel, path))
    counts["cases"] = len(cases)
    for tree in TREES:
        found = [p for p in sorted((ROOT / tree).rglob("*.cx")) if ".crux" not in p.parts]
        items += [(p.relative_to(ROOT).as_posix(), p) for p in found]
        counts[tree] = len(found)
    seeds = sorted((ROOT / "tests" / "fuzz").glob("*/*.cx"))
    items += [(p.relative_to(ROOT).as_posix(), p) for p in seeds]
    counts["tests/fuzz"] = len(seeds)
    for n, corpus in enumerate(corpora):
        found = [p for p in sorted(Path(corpus).rglob("main.cx")) if ".crux" not in p.parts]
        items += [(f"corpus:{n}/{p.relative_to(corpus).as_posix()}", p) for p in found]
        counts[f"corpus:{n}"] = len(found)
    items.sort(key=lambda item: item[0])
    return items, counts


def read_pending(path):
    entries = []
    if not path.exists():
        return entries
    for number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        text = line.split("#", 1)[0].strip()
        if not text:
            continue
        parts = text.split(None, 2)
        if len(parts) != 3 or (parts[0] not in STUB_MODES and parts[0] not in COMPARE_MODES):
            raise ValueError(f"{path}:{number}: want '<mode> <corpus id> <port-queue feature>'")
        entries.append(tuple(parts))
    return entries


def run(cruxc, path, frontend, scratch, env=None, dump=None, kind="tokens"):
    # Each run gets its own cache root so the two frontends never meet in one cache.
    cache = Path(scratch) / "cache" / frontend
    if dump is not None:
        dump.parent.mkdir(parents=True, exist_ok=True)
        dump.unlink(missing_ok=True)
        env = dict(env or os.environ, CRUX_INTERNAL_DUMP=f"{kind}:{dump}")
    result = subprocess.run(
        [cruxc, "check", str(path), "--format", "json", f"--frontend={frontend}",
         "--cache-root", str(cache)],
        cwd=path.parent, capture_output=True, timeout=300, env=env)
    if dump is None:
        return result.returncode, result.stdout
    strict = kind != "ast" or PARSER_HOOKED
    return result.returncode, result.stdout, dump_blocks(dump, frontend, strict)


def dump_blocks(dump, frontend, strict=True):
    """The dump's blocks (`file ...` header + body lines), sorted: modules load on pool threads,
    so their order is not stable. Each header's last field names the lexer / parser that ran;
    one that is not `frontend`'s is kept, so it shows up as a diff. Removes the dump."""
    if not dump.exists():
        return []
    blocks, current = [], []
    for line in dump.read_bytes().splitlines():
        if line.startswith(b"file "):
            if current:
                blocks.append(b"\n".join(current))
                current = []
            head, _, lexer = line.rpartition(b" ")
            line = head if lexer == frontend.encode() or not strict else line
        current.append(line)
    if current:
        blocks.append(b"\n".join(current))
    dump.unlink()
    return sorted(blocks)


def unit_sections(block):
    """(head lines, [unit section lines]) of one types block."""
    head, units = [], []
    for line in block.split(b"\n"):
        if line.startswith(b"unit "):
            units.append([line])
        elif units:
            units[-1].append(line)
        else:
            head.append(line)
    return head, units


def body_sections(unit):
    """(unit lines before the first fn, [fn section lines], rest section lines) of one bodies
    unit section."""
    head, bodies, rest = [], [], []
    current = head
    for line in unit:
        if line.startswith(b"  body "):
            bodies.append([line])
            current = bodies[-1]
        elif line == b"  rest":
            current = rest
            rest.append(line)
        else:
            current.append(line)
    return head, bodies, rest


def splice_bodies(block, twin, stats):
    """D-P3.70: the cxx bodies block with each fn the crux twin marks `unsupported` (or the
    C++ side never checked: `skipped`) replaced by the crux section and the C++ `rest`
    diagnostics (statics, static asserts, result layouts: no fn) dropped; counts bodies."""
    def count(reason):
        stats["reasons"][reason] = stats["reasons"].get(reason, 0) + 1

    head, units = unit_sections(block)
    _, crux_units = unit_sections(twin)
    for n, section in enumerate(units):
        if n >= len(crux_units):
            break
        if crux_units[n][0].endswith(b" unsupported"):
            count("body-unit")
            units[n] = crux_units[n]
            continue
        unit_head, bodies, rest = body_sections(section)
        _, crux_bodies, _ = body_sections(crux_units[n])
        if rest:
            count("body:rest")
        # In the crux order (the arena's fns); a C++-only fn (an instance, a desugared member)
        # drops and a crux-only one stands, both counted.
        by_name = {}
        for body in bodies:
            by_name.setdefault(body[0].split(b" ")[3], []).append(body)
        spliced = []
        for mine in crux_bodies:
            twins = by_name.get(mine[0].split(b" ")[3])
            fields = mine[0].split(b" ")
            stats["bodies"] = stats.get("bodies", 0) + 1
            if not twins:
                count("body:crux-only")
                spliced.append(mine)
                continue
            body = twins.pop(0)
            if len(fields) > 5 and fields[4] == b"unsupported":
                count("body:" + fields[5].decode())
                body = mine
            elif body[0].endswith(b" skipped") and mine != body:
                count("body:cxx-skipped")
                body = mine
            elif body == mine:
                stats["bodies_checked"] = stats.get("bodies_checked", 0) + 1
            spliced.append(body)
        for left in by_name.values():
            for _ in left:
                count("body:cxx-only")
        units[n] = unit_head + [line for body in spliced for line in body]
    return b"\n".join(head + [line for section in units for line in section])


def splice_unsupported(cxx_blocks, crux_blocks, stats):
    """The cxx types blocks with each unit the matching crux block marks `unsupported` replaced
    by the crux section (D-P3.33: a counted skip, not a diff); counts units into `stats`."""
    by_head = {}
    for block in crux_blocks:
        by_head.setdefault(block.split(b"\n", 1)[0], []).append(block)
    out = []
    for block in cxx_blocks:
        twins = by_head.get(block.split(b"\n", 1)[0])
        if not twins:
            out.append(block)
            continue
        if block.split(b"\n", 1)[0].endswith(b" bodies"):
            out.append(splice_bodies(block, twins.pop(0), stats))
            continue
        head, units = unit_sections(block)
        _, crux_units = unit_sections(twins.pop(0))
        for n, section in enumerate(crux_units):
            stats["units"] += 1
            if b" unsupported " in section[0]:
                stats["unsupported"] += 1
                reason = section[0].rsplit(b" ", 1)[1].decode()
                stats["reasons"][reason] = stats["reasons"].get(reason, 0) + 1
                if n < len(units):
                    units[n] = section
                continue
            # P3.4b s3: a fields punt; the cxx prefix up to that line must match, the rest of the
            # section is the C++ one (a partial skip, counted by reason).
            tail = next((k for k, line in enumerate(section)
                         if line.startswith(b"  unsupported-tail ")), None)
            if tail is not None:
                stats["partial"] = stats.get("partial", 0) + 1
                reason = "tail:" + section[tail].split(b" ", 3)[3].decode()
                stats["reasons"][reason] = stats["reasons"].get(reason, 0) + 1
                if n < len(units):
                    units[n] = units[n][:tail] + section[tail:]
        out.append(b"\n".join(head + [line for section in units for line in section]))
    return out


def splice_borrow(cxx_blocks, crux_blocks, stats):
    """P3.5 B0: the cxx borrow blocks with each fn section the matching crux block marks
    `unsupported <reason>` replaced by the crux line (a counted skip, not a diff); counts fns. The
    fn lists must agree: a missing or extra fn stays a diff."""
    def sections(block):
        head, fns = [], []
        for line in block.split(b"\n"):
            if line.startswith(b"  fn "):
                fns.append([line])
            elif fns and line.startswith(b"    "):
                fns[-1].append(line)
            elif fns:
                fns.append([line])  # a `unit` line: its own section, never spliced
            else:
                head.append(line)
        return head, fns

    by_head = {}
    for block in crux_blocks:
        by_head.setdefault(block.split(b"\n", 1)[0], []).append(block)
    out = []
    for block in cxx_blocks:
        twins = by_head.get(block.split(b"\n", 1)[0])
        if not twins:
            out.append(block)
            continue
        head, fns = sections(block)
        _, crux_fns = sections(twins.pop(0))
        for n, mine in enumerate(crux_fns):
            if not mine[0].startswith(b"  fn "):
                continue
            stats["fns"] = stats.get("fns", 0) + 1
            fields = mine[0].rsplit(b" ", 2)
            if len(fields) == 3 and fields[1] == b"unsupported" and n < len(fns) and \
                    fns[n][0] == fields[0]:
                reason = fields[2].decode()
                stats["reasons"][reason] = stats["reasons"].get(reason, 0) + 1
                fns[n] = mine
                continue
            # P3.5 B1: a partial fn; its CFG lines must match, the crux `    unsupported <reason>`
            # line stands for the cxx work / diag lines (a counted partial skip).
            punt = next((line for line in mine if line.startswith(b"    unsupported ")), None)
            if punt is not None and n < len(fns) and fns[n][0] == mine[0]:
                stats["partial"] = stats.get("partial", 0) + 1
                reason = "fn:" + punt.split(b" ")[-1].decode()
                stats["reasons"][reason] = stats["reasons"].get(reason, 0) + 1
                kept, placed = [], False
                for line in fns[n]:
                    if line.startswith((b"    work ", b"    diag ", b"      related ")):
                        if not placed:
                            kept.append(punt)
                            placed = True
                        continue
                    kept.append(line)
                fns[n] = kept
                continue
            # P3.5 B4 (D-P3.192): a checked fn; `    work -` stands for the cxx work count (the
            # budget meter is B6), its diag / related lines are compared as they are.
            if b"    work -" in mine and n < len(fns) and fns[n][0] == mine[0]:
                stats["checked"] = stats.get("checked", 0) + 1
                fns[n] = [b"    work -" if line.startswith(b"    work ") else line
                          for line in fns[n]]
        out.append(b"\n".join(head + [line for section in fns for line in section]))
    return out


def first_difference(a, b):
    """` at line N: <cxx line> | <crux line>` for the first line where two AST blocks differ (the
    indentation path above it is what places the field)."""
    left, right = a.split(b"\n"), b.split(b"\n")
    for n, (x, y) in enumerate(zip(left, right)):
        if x != y:
            return (f" at line {n + 1}: {x.decode('utf-8', 'replace').strip()[:120]} | "
                    f"{y.decode('utf-8', 'replace').strip()[:120]}")
    return f" at line {min(len(left), len(right)) + 1}: lengths {len(left)} vs {len(right)}"


def mode_version(args, items, counts, scratch):
    hello = Path(scratch) / "hello" / "hello.cx"
    hello.parent.mkdir(parents=True, exist_ok=True)
    hello.write_text("module hello;\nfn main(): i32 {\n    return 0;\n}\n", encoding="utf-8")
    env = dict(os.environ, CRUX_INTERNAL_FRONTEND_SELFTEST="threads")
    result = subprocess.run([args.cruxc, "check", str(hello), "--frontend=crux"], cwd=hello.parent,
                            capture_output=True, text=True, timeout=120, env=env)
    ok = result.returncode == 0 and "cxfront selftest threads: ok" in result.stderr
    print(f"frontend_diff: handshake + 8-thread selftest {'ok' if ok else 'FAILED'}")
    if not ok:
        print(result.stdout + result.stderr)
    total = sum(counts.values())
    print("frontend_diff: corpus " + str(total) + " (" +
          ", ".join(f"{k} {v}" for k, v in counts.items()) + ")")
    return 0 if ok and total > 0 else 1


def mode_compare(args, items, scratch, pending):
    limit = items[:args.limit] if args.limit else items
    ids = {item_id for item_id, _ in items}
    known = {(e[0], e[1]) for e in pending if e[0] == args.mode}

    index = {item_id: n for n, (item_id, _) in enumerate(items)}

    dumped = args.mode in DUMP_MODES
    stats = {"runs": 0, "blocks": 0, "bytes": 0, "units": 0, "unsupported": 0, "reasons": {}}

    def one(item):
        item_id, path = item
        dumps = Path(scratch) / "dump"
        cxx = run(args.cruxc, path, "cxx", scratch, kind=args.mode,
                  dump=dumps / f"{index[item_id]}.cxx" if dumped else None)
        crux = run(args.cruxc, path, "crux", scratch, kind=args.mode,
                   dump=dumps / f"{index[item_id]}.crux" if dumped else None)
        if args.mode == "types":
            cxx = cxx[:2] + (splice_unsupported(cxx[2], crux[2], stats),)
        elif args.mode == "borrow":
            cxx = cxx[:2] + (splice_borrow(cxx[2], crux[2], stats),)
        differs = cxx != crux
        any_dump = dumped and bool(cxx[2])
        if dumped:
            stats["runs"] += 1  # (GIL-atomic enough for a progress line)
            stats["blocks"] += len(cxx[2])
            stats["bytes"] += sum(len(b) for b in cxx[2])
        if dumped and not differs:
            # Equal dumps are big (every loaded std module): keep only what a report needs.
            cxx, crux = cxx[:2] + ([],), crux[:2] + ([],)
        return item_id, differs, cxx, crux, any_dump

    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        results = list(pool.map(one, limit))
    if dumped and results and not any(r[4] for r in results):
        # A lex error dumps nothing, but a whole corpus without one block = broken plumbing.
        print(f"frontend_diff: {args.mode}: no run dumped anything (CRUX_INTERNAL_DUMP ignored?)")
        return 1
    if dumped:
        print(f"frontend_diff: {args.mode} dumps: {stats['blocks']} blocks, "
              f"{stats['bytes'] / 1e6:.1f} MB over {stats['runs']} runs (cxx side)")
    if args.mode == "types":
        units = {k: v for k, v in stats["reasons"].items() if not k.startswith("body")}
        bodies = {k: v for k, v in stats["reasons"].items() if k.startswith("body")}
        print(f"frontend_diff: types units: {stats['units'] - stats['unsupported']} checked, "
              f"{stats['unsupported']} unsupported, {stats.get('partial', 0)} with a fields "
              f"tail (counted skips: " +
              ", ".join(f"{k} {v}" for k, v in sorted(units.items())) + ")")
        print(f"frontend_diff: types bodies: {stats.get('bodies_checked', 0)} same of "
              f"{stats.get('bodies', 0)} (counted skips: " +
              ", ".join(f"{k} {v}" for k, v in sorted(bodies.items())) + ")")
    if args.mode == "borrow":
        skipped = sum(stats["reasons"].values())
        print(f"frontend_diff: borrow fns: {stats.get('fns', 0) - skipped} checked "
              f"({stats.get('checked', 0)} with work / diags), {skipped} "
              f"unsupported (counted skips: " +
              ", ".join(f"{k} {v}" for k, v in sorted(stats["reasons"].items())) + ")")
    new, still = [], set()
    for item_id, differs, cxx, crux, _ in results:
        if not differs:
            continue
        if (args.mode, item_id) in known:
            still.add((args.mode, item_id))
            continue
        new.append(item_id)
        detail = ""
        if dumped:
            detail = f", blocks {len(cxx[2])} vs {len(crux[2])}"
            for a, b in zip(cxx[2], crux[2]):
                if a != b:
                    detail += ", first differing block " + a.split(b"\n", 1)[0].decode(
                        "utf-8", "replace")
                    if args.mode in ("ast", "resolve", "types"):
                        detail += first_difference(a, b)
                    break
        print(f"DIFF {args.mode} {item_id}: cxx exit {cxx[0]}, crux exit {crux[0]}{detail}")
    checked = {item_id for item_id, _ in limit}
    stale = [key for key in sorted(known) if key not in still and
             (key[1] not in ids or key[1] in checked)]
    for mode, item_id in stale:
        print(f"STALE pending.txt entry: {mode} {item_id}")
    print(f"frontend_diff: {args.mode} {len(results)} compared, {len(new)} new diffs, "
          f"{len(still)} pending, {len(stale)} stale")
    return 1 if new or stale else 0


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("cruxc")
    parser.add_argument("--mode", required=True,
                        choices=["version", *COMPARE_MODES, *STUB_MODES])
    parser.add_argument("--corpus", action="append", default=[])
    parser.add_argument("--scratch")
    parser.add_argument("--limit", type=int, default=0, help="compare the first N ids only")
    parser.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 2) // 2))
    parser.add_argument("--pending", type=Path, default=PENDING)
    parser.add_argument("--list", action="store_true", help="print the corpus ids and exit")
    args = parser.parse_args()
    if not Path(args.cruxc).exists():
        print(f"frontend_diff: no compiler at {args.cruxc}", file=sys.stderr)
        return 2
    try:
        pending = read_pending(args.pending)
    except ValueError as error:
        print(f"frontend_diff: {error}", file=sys.stderr)
        return 2
    with tempfile.TemporaryDirectory(prefix="frontend-diff-") as temp:
        scratch = Path(args.scratch) if args.scratch else Path(temp)
        scratch.mkdir(parents=True, exist_ok=True)
        items, counts = collect(scratch / "cases", args.corpus)
        if args.list:
            for item_id, _ in items:
                print(item_id)
            return 0
        if args.mode in STUB_MODES:
            print(f"frontend_diff: mode {args.mode} not ported until {STUB_MODES[args.mode]}")
            return 0
        started = time.monotonic()
        if args.mode == "version":
            status = mode_version(args, items, counts, scratch)
        else:
            status = mode_compare(args, items, scratch, pending)
        print(f"frontend_diff: {args.mode} took {time.monotonic() - started:.1f}s")
        return status


if __name__ == "__main__":
    sys.exit(main())
