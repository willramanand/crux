"""P3.0 Crux frontend seam (docs/architecture/frontend-crux.md "Steps" P3.0).

  test_frontend_cx.py CRUXC CRUX WORK

- `--frontend=crux` / CRUX_FRONTEND=crux: the ABI handshake + selftest pass, the build succeeds;
  `cx.start` shows in --timings; bad values are E0005.
- CRUX_INTERNAL_FRONTEND_SELFTEST: `threads` (8 pool threads, one session each), `forged-handle`
  (forged, foreign, null and double-freed handles refused), `abi-mismatch` (E9000), `panic` (a Crux
  panic ends cruxc with the E9000 crash report, exit 70, human and JSON).
- D-P3.7: a crux build never takes the cxx input manifest (no `(cache hit)` across frontends).
- The crux driver passes CRUX_FRONTEND through to cruxc.
- P3.1 lexer: selftest `lex` (cxf_lex bounds + skip refusals), every lex of a crux run goes through the
  hook (token dump), lex errors / E0002 nesting identical to C++, skipping + lazy-body lexes hooked.
- P3.2 AST dump: CRUX_INTERNAL_DUMP=ast:<path> writes one `crux-ast-1` block per parsed module,
  byte-identical across runs.
- P3.2 importer: CRUX_INTERNAL_AST_ROUNDTRIP=1 (C++ parse -> arena -> Module) keeps the ast dump
  and diagnostics; selftest `ast` / `ast:<case>`: every Reader bound is E9000.
- P3.2 parser: a program of every ported declaration form parses in Crux (fallback 0) to the C++
  ast dump with the same diagnostics; selftest `parse`: every cxf_parse bound (`invalid`), lazy
  locals + refusal, nesting / expression limits and syntax errors stop (`unsupported`).
- P3.3 resolver: CRUX_INTERNAL_DUMP=resolve:<path> from the Crux resolver (module / symbol /
  re-exported / builtin imports, a package plan) equals the C++ loader's; selftest `resolve`:
  every cxf_resolve facts bound (`invalid`).
- P3.4a checker: CRUX_INTERNAL_DUMP=types:<path> from the Crux declare pass equals the C++
  checker's; selftest `check`: every cxf_check facts + arena bound (`invalid`).
"""
import json
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

failures = []
HELLO = "module hello;\nfn main(): i32 {\n    return 0;\n}\n"


def check(condition, label, result=None):
    if condition:
        return
    detail = ""
    if result is not None:
        detail = f"\n  exit {result.returncode}\n  stdout: {result.stdout[-800:]}\n  stderr: {result.stderr[-800:]}"
    failures.append(label + detail)


def run(command, cwd, **env):
    environment = dict(os.environ)
    for key in ("CRUX_FRONTEND", "CRUX_INTERNAL_FRONTEND_SELFTEST"):
        environment.pop(key, None)
    environment.update(env)
    return subprocess.run([str(part) for part in command], cwd=cwd, capture_output=True,
                          text=True, timeout=300, env=environment)


def both(cruxc, path, work, *extra, **env):
    """(cxx run, crux run) of `check path`, each with its own cache."""
    return tuple(run([cruxc, "check", path, f"--frontend={side}", "--cache-root",
                      work / ("cache-" + side), *extra], work, **env) for side in ("cxx", "crux"))


def lexer(cruxc, work):
    """P3.1: the Crux lexer behind the hook (src/frontend_cx/tokens.cpp)."""
    hello = work / "hello.cx"
    # The cxf_lex boundary: u32 offsets (2^32 length), from/to order, null pointers, more skips
    # than bytes, refused skips (comment across a span, out of order, past the end, not `{..}`).
    result = run([cruxc, "check", hello, "--frontend=crux"], work,
                 CRUX_INTERNAL_FRONTEND_SELFTEST="lex")
    check(result.returncode == 0 and "cxfront selftest lex: ok" in result.stderr,
          "selftest lex (cxf_lex bounds + refusals)", result)

    # The hook really runs: every lex of a crux run dumps as `crux`, of a cxx run as `cxx`.
    dump = work / "tokens.dump"
    for side in ("cxx", "crux"):
        dump.unlink(missing_ok=True)
        result = run([cruxc, "check", hello, f"--frontend={side}"], work,
                     CRUX_INTERNAL_DUMP=f"tokens:{dump}")
        heads = [line for line in dump.read_text(encoding="utf-8").splitlines()
                 if line.startswith("file ")] if dump.exists() else []
        check(result.returncode == 0 and heads and all(h.endswith(" " + side) for h in heads),
              f"--frontend={side} lexes with the {side} lexer", result)

    # Lex errors: same code, span, message and note (the lifetime note) as C++.
    errors = {"unterminated.cx": 'module m;\nfn f() {\n    let a = "abc',
              "lifetime.cx": "module m;\nfn f(x: &'a i32) {}\n",
              "comment.cx": "module m;\n/* open"}
    for name, text in errors.items():
        path = work / name
        path.write_text(text, encoding="utf-8")
        cxx, crux = both(cruxc, path, work)
        check(cxx.returncode == 1 and (cxx.returncode, cxx.stderr) == (crux.returncode,
                                                                         crux.stderr),
              f"lex error parity {name}", crux)
    # E0002 past the stack-derived nesting limit (lowered so the fixture stays small).
    nested = work / "nested.cx"
    nested.write_text('module m;\nfn f() {\n    let a = ' + '$"{' * 64 + "1" + '}"' * 64 +
                      ";\n}\n", encoding="utf-8")
    cxx, crux = both(cruxc, nested, work, CRUX_INTERNAL_STACK_SIZE="4194304")
    check("nesting exceeds" in cxx.stderr and (cxx.returncode, cxx.stderr) ==
          (crux.returncode, crux.stderr), "nesting limit parity", crux)

    # A rebuild reads summaries: the imported module lexes with skips through the hook.
    project = work / "lazy"
    project.mkdir(exist_ok=True)
    out = project / ("main" + (".exe" if os.name == "nt" else ""))
    entry = project / "main.cx"
    main_text = "module app; import lib; fn main(): i32 { let a = lib::twice(3); return a - 6; }\n"
    entry.write_text(main_text, encoding="utf-8")
    (project / "lib.cx").write_text(
        "module lib; import leaf;\npub fn twice(x: i32): i32 { let y = leaf::one(x) * 2; "
        "return y; }\n", encoding="utf-8")
    leaf = project / "leaf.cx"
    leaf.write_text("module leaf; pub fn one(x: i32): i32 { let z = x; return z; }\n",
                    encoding="utf-8")
    build = [cruxc, "build", entry, "-o", out, "--cache-root", project / "cache",
             "--frontend=crux"]
    first = run(build, project)
    entry.write_text(main_text + "// edit\n", encoding="utf-8")
    dump.unlink(missing_ok=True)
    again = run(build, project, CRUX_INTERNAL_DUMP=f"tokens:{dump}")
    text = dump.read_text(encoding="utf-8") if dump.exists() else ""
    check(first.returncode == 0 and again.returncode == 0 and " skipping " in text and
          " cxx" not in text, "crux rebuild lexes with skips", again)
    # leaf's surface changes: lib's prediction misses, so its skipped bodies parse lazily.
    leaf.write_text(leaf.read_text(encoding="utf-8") +
                    "pub fn extra(): i32 { let q = 1; return q; }\n", encoding="utf-8")
    dump.unlink(missing_ok=True)
    lazy = run(build, project, CRUX_INTERNAL_DUMP=f"tokens:{dump}")
    text = dump.read_text(encoding="utf-8") if dump.exists() else ""
    check(lazy.returncode == 0 and " lazy " in text and " cxx" not in text,
          "crux lazy bodies lex through the hook", lazy)


AST_PROGRAM = """module shapes;
struct Point {
    x: i32;
    y: i32;
}
enum Event {
    quit,
    resize { width: i32, height: i32 },
}
fn pick<T: Copy>(a: T, b: T): T {
    return a;
}
fn main(): i32 {
    let k = 2;
    let add = fn(x: i32): i32 => x + k;
    let event = Event.resize { width: 20, height: 22 };
    let p = Point { x: pick<i32>(1, 2), y: add(3) };
    return match event {
        .quit => p.x,
        .resize { width, height } => width + height + p.y,
    };
}
"""


def ast_dump(cruxc, work):
    """P3.2: CRUX_INTERNAL_DUMP=ast:<path> dumps every parsed Module, deterministically."""
    program = work / "shapes.cx"
    program.write_text(AST_PROGRAM, encoding="utf-8")
    dumps = []
    for n in range(2):
        dump = work / f"ast{n}.dump"
        dump.unlink(missing_ok=True)
        result = run([cruxc, "check", program, "--frontend=cxx"], work,
                     CRUX_INTERNAL_DUMP=f"ast:{dump}")
        dumps.append(dump.read_bytes() if dump.exists() else b"")
        check(result.returncode == 0, "ast dump run", result)
    text = dumps[0].decode("utf-8", "replace")
    blocks = re.split(r"(?m)^file ", text)[1:]
    ours = [b for b in blocks if b.split("\n", 1)[0].endswith("shapes.cx file cxx")]
    check(len(ours) == 1 and ours[0].split("\n")[1] == "crux-ast-1",
          "ast dump: one `file` block for the entry, headed crux-ast-1 (" + text[:200] + ")")
    for needle in ('name "shapes"', 'Function "main"', 'Function "pick"', 'Structure "Point"',
                   'Enumeration "Event"', "generics 1", "MatchArm", "Expr Binary", "\n    closure\n"):
        check(needle in text, f"ast dump has {needle!r}")
    check(dumps[0] != b"" and dumps[0] == dumps[1], "ast dump is byte-identical across runs")


# ast_import.cpp ast_selftest_cases(): one tampered view per Reader bound, each with the words its
# E9000 must name.
AST_BOUNDS = {
    "root": "root", "kind": "kind out of range", "pairs": "pairs out of bounds",
    "child": "out of bounds", "child-kind": "has kind", "string": "text out of bounds",
    "string-ends": "string", "span": "span out of bounds", "span-past": "span out of bounds",
    "tag": "unknown tag", "tag-range": "out of range", "duplicate": "repeated", "cycle": "contains itself",
    "depth": "deeper than", "enum": "out of range", "flag": "bool value", "type": "lacks a part",
    "recipe": "recipe", "ref": "outside the tree", "diag": "past its words",
    "diag-text": "diagnostic text out of bounds", "diag-code": "diagnostic code",
    "null-column": "without node columns", "pattern-kind": "sub-kind 7 out of range",
    "tuple-arity": "lacks a part",
}


def ast_blocks(dump):
    """The dump's blocks without the header's parser field, sorted (pool-thread order)."""
    if not dump.exists():
        return []
    text = dump.read_text(encoding="utf-8", errors="replace")
    blocks = []
    for block in re.split(r"(?m)^file ", text)[1:]:
        head, _, body = block.partition("\n")
        blocks.append(head.rpartition(" ")[0] + "\n" + body)
    return sorted(blocks)


def ast_import(cruxc, work):
    """P3.2 importer: the C++ parse exported to the arena and imported back is the same Module
    (CRUX_INTERNAL_AST_ROUNDTRIP=1), error replay included; every Reader bound is E9000."""
    program = work / "shapes.cx"
    program.write_text(AST_PROGRAM, encoding="utf-8")
    broken = work / "broken.cx"
    broken.write_text("module broken;\nfn main(): i32 {\n    let = 1;\n    return 0\n}\n",
                      encoding="utf-8")
    for path in (program, broken):
        dumps = {}
        results = {}
        for side in ("cxx", "crux"):
            dump = work / f"roundtrip-{side}.dump"
            dump.unlink(missing_ok=True)
            results[side] = run([cruxc, "check", path, f"--frontend={side}", "--format", "json",
                                 "--cache-root", work / ("cache-rt-" + side)], work,
                                CRUX_INTERNAL_DUMP=f"ast:{dump}", CRUX_INTERNAL_AST_ROUNDTRIP="1",
                                CRUX_INTERNAL_PARSE_STATS="1")
            dumps[side] = ast_blocks(dump)
        cxx, crux = results["cxx"], results["crux"]
        fallback = re.search(r"parse fallback (\d+) of (\d+)", crux.stderr)
        check(cxx.returncode == crux.returncode and cxx.stdout == crux.stdout,
              f"ast round trip {path.name}: same exit + diagnostics", crux)
        check(dumps["cxx"] == dumps["crux"] and (path == broken or dumps["crux"] != []),
              f"ast round trip {path.name}: same ast dump")
        check(fallback is not None and fallback.group(1) == "0" and int(fallback.group(2)) > 0,
              f"ast round trip {path.name}: every file parse went through the hook", crux)

    hello = work / "hello.cx"
    result = run([cruxc, "check", hello, "--frontend=crux"], work,
                 CRUX_INTERNAL_FRONTEND_SELFTEST="ast")
    check(result.returncode == 0 and "cxfront selftest ast: ok" in result.stderr,
          "selftest ast (sample imports, every tampered view refused)", result)
    for case, words in AST_BOUNDS.items():
        result = run([cruxc, "check", hello, "--frontend=crux"], work,
                     CRUX_INTERNAL_FRONTEND_SELFTEST="ast:" + case)
        check(result.returncode == 1 and "E9000: internal compiler error: Crux AST" in result.stderr
              and words in result.stderr, f"ast bound {case} is E9000", result)


# Every declaration form grammar.cx ports, built-in `@ns::name` annotations included.
DECLS_PROGRAM = """module decls;

import std::io;

const LIMIT: i32 = 4;
type Count = i32;

enum Shade {
    light,
    dark,
}

struct Point {
    x: i32 = 0;
    y: i32 = 0;
}

distinct Meters: i32;
c enum OpenCEnum { A = 1, B = 2 }

interface Sized {
    type Unit;
    fn size(self: &Self): i32;
}

Point impl Sized;
type Point.Unit = i32;

fn Point.size(self: &Point): i32 {
    return self.x + self.y;
}

static_assert(LIMIT == 4);

@target::os("windows")
@link::name("GetTickCount")
extern C fn ticks(): u32;

@layout::packed
struct Packed {
    @layout::bits(4) low: u8;
    @layout::bits(0x4) high: u8;
}

@layout::align(16)
struct Wide {
    v: i32;
}

struct Holder<T> {
    v: T;
}

fn Holder<T: Copy>.get(self: &Self): T {
    return self.v;
}

struct Lin<linear T> {
    v: T;
}

fn Lin<T>.peek(self: &Self): i32 {
    return 0;
}

@codegen::target_feature("avx2", "fma")
fn fast(): i32 {
    return 1;
}

pub(std) fn helper(): Count {
    var n: Count = LIMIT;
    @target::os("linux") {
        n = LIMIT;
    }
    return n;
}

let BASE: i32 = 0;

fn main(): i32 {
    let p = Point { x: 1, y: 2 };
    let shade = Shade.dark;
    if (shade == Shade.light) {
        return 1;
    }
    let label = $"p={p.x} {{x}} \\u{41}{p.y,4:x}";
    let raw = $\"\"\"
        q{p.x}
          {{s}} {p.y}
        \"\"\";
    let blob = @build::embed("data.bin");
    let note = @build::embed_text("data.bin");
    let k = 1;
    let twice = fn(x: i32): i32 => x * 2;
    let boxed = new fn [move k](x: i32): i32 {
        return x + k;
    };
    let total = p.size() + helper() + BASE + twice(0);
    return total - 7;
}

test "point size" {
    let p = Point { x: 3, y: 4 };
    assert(p.size() == 7);
}
"""


def crux_parser(cruxc, work):
    """P3.2 parser (compiler/src/syntax/grammar.cx): the Crux parse is the C++ parse."""
    program = work / "decls.cx"
    program.write_text(DECLS_PROGRAM, encoding="utf-8")
    (work / "data.bin").write_bytes(b"hi")
    dumps = {}
    results = {}
    for side in ("cxx", "crux"):
        dump = work / f"parse-{side}.dump"
        dump.unlink(missing_ok=True)
        results[side] = run([cruxc, "check", program, f"--frontend={side}", "--format", "json",
                             "--cache-root", work / ("cache-parse-" + side)], work,
                            CRUX_INTERNAL_DUMP=f"ast:{dump}", CRUX_INTERNAL_PARSE_STATS="1")
        dumps[side] = ast_blocks(dump)
    cxx, crux = results["cxx"], results["crux"]
    fallback = re.search(r"parse fallback (\d+) of (\d+)", crux.stderr)
    check(fallback is not None and fallback.group(1) == "0" and int(fallback.group(2)) > 0,
          "crux parser takes every declaration form (no fallback)", crux)
    check(dumps["crux"] != [] and dumps["cxx"] == dumps["crux"],
          "crux parser: same ast dump as the C++ parser")
    # The global `let` is E0901 in the checker: diagnostics after a Crux parse match.
    check(cxx.returncode == crux.returncode and cxx.stdout == crux.stdout and "E0901" in crux.stdout,
          "crux parser: same exit + diagnostics", crux)

    hello = work / "hello.cx"
    result = run([cruxc, "check", hello, "--frontend=crux"], work,
                 CRUX_INTERNAL_FRONTEND_SELFTEST="parse")
    check(result.returncode == 0 and "cxfront selftest parse: ok" in result.stderr,
          "selftest parse (cxf_parse bounds, lazy refusal, depth limits)", result)


RESOLVE_FILES = {
    "main.cx": "module main;\nimport std::string::StringView;\nimport util;\nimport util::helper;\n"
               "import util::Point;\nimport shapes as geo;\n\nfn main(): i32 {\n"
               "    let p = Point { x: helper() };\n    let s: StringView = \"hi\";\n"
               "    let t = s;\n    return p.x - util::helper() + geo::area(p);\n}\n",
    "util.cx": "module util;\nimport shapes;\npub import shapes::Point;\n\n"
               "pub fn helper(): i32 {\n    return 1;\n}\n",
    "shapes.cx": "module shapes;\n\npub struct Point {\n    pub x: i32;\n}\n\n"
                 "pub fn area(p: Point): i32 {\n    return p.x - 1;\n}\n",
}


def resolve_text(dump):
    """The resolve dump's blocks with each header's frontend field split off: ([body], [frontend])."""
    if not dump.exists():
        return [], []
    blocks = dump.read_text(encoding="utf-8").split("file ")[1:]
    heads = [block.split("\n", 1)[0].rpartition(" ")[2] for block in blocks]
    return [block.split("\n", 1)[1] for block in blocks], heads


def crux_resolver(cruxc, crux, work):
    """P3.3 resolver (compiler/src/names/resolve.cx): module, symbol, re-exported and builtin
    imports + a package plan resolve to the C++ loader's maps (`crux-resolve-1` dump)."""
    project = work / "resolve"
    project.mkdir()
    for name, text in RESOLVE_FILES.items():
        (project / name).write_text(text, encoding="utf-8")
    shutil.copytree(Path(__file__).resolve().parents[1] / "examples" / "packages",
                    work / "packages")
    runs = {
        "modules": lambda side, env: run([cruxc, "check", project / "main.cx", f"--frontend={side}",
                                          "--cache-root", work / ("cache-resolve-" + side)],
                                         project, **env),
        "plan": lambda side, env: run([crux, "check", "--offline"], work / "packages" /
                                      "vortex-packer", CRUX_FRONTEND=side, **env),
    }
    for label, start in runs.items():
        dumps = {}
        for side in ("cxx", "crux"):
            dump = work / f"resolve-{label}-{side}.dump"
            dump.unlink(missing_ok=True)
            result = start(side, {"CRUX_INTERNAL_DUMP": f"resolve:{dump}"})
            check(result.returncode == 0, f"resolve {label}: {side} check passes", result)
            dumps[side] = resolve_text(dump)
        bodies, heads = dumps["crux"]
        check(bodies != [] and set(heads) == {"crux"} and set(dumps["cxx"][1]) == {"cxx"},
              f"resolve {label}: both sides dump, headed by their resolver")
        check(bodies == dumps["cxx"][0], f"resolve {label}: crux dump == cxx dump")
        # The sample really exercises the maps (re-export, builtin, plan dependency).
        text = "".join(bodies)
        want = (['symbol "Point" 0', 'builtin "StringView"', 'import "geo"']
                if label == "modules" else ['import "vortex_common"', 'package "p_'])
        check(all(w in text for w in want), f"resolve {label}: sample covers {want}")

    hello = work / "hello.cx"
    result = run([cruxc, "check", hello, "--frontend=crux"], work,
                 CRUX_INTERNAL_FRONTEND_SELFTEST="resolve")
    check(result.returncode == 0 and "cxfront selftest resolve: ok" in result.stderr,
          "selftest resolve (cxf_resolve facts bounds)", result)

LOAD_PROJECTS = {
    "symbols": {
        "main.cx": "module main;\nimport lib;\nimport lib::g;\nimport nope;\nimport lib::f as f;\n"
                   "import lib::f;\nimport std::nothere;\nimport std::io;\n\n"
                   "fn main(): i32 {\n    return 0;\n}\n",
        "lib.cx": "module lib;\npub fn f() {}\n",
    },
    "files": {
        "main.cx": "module main;\nimport wrong;\nimport cyc_a;\nimport lib::hidden;\n"
                   "import std::local;\npub import lib;\nimport gone::deep::x;\nimport gone;\n"
                   "import broken;\n\nfn main(): i32 {\n    return 0;\n}\n",
        "wrong.cx": "module other;\n",
        "cyc_a.cx": "module cyc_a;\nimport cyc_b;\n",
        "cyc_b.cx": "module cyc_b;\nimport cyc_a;\n",
        "lib.cx": "module lib;\nfn hidden() {}\npub fn f() {}\n",
        "broken.cx": "module broken;\nfn (\n",
        "std/local.cx": "module std.local;\n",
    },
}


def crux_load_walk(cruxc, work):
    """P3.3b load walk (resolve.cx `run_load` over the C++ LoadHost): failing loads report the
    C++ loader's E01xx diagnostics, also under a low error limit; the load selftest covers the
    cxf_load facts + reply bounds."""
    for label, files in LOAD_PROJECTS.items():
        project = work / ("load-" + label)
        for name, text in files.items():
            (project / name).parent.mkdir(parents=True, exist_ok=True)
            (project / name).write_text(text, encoding="utf-8")
        for extra in ((), ("--error-limit", "2")):
            cxx, crux = both(cruxc, project / "main.cx", work, *extra)
            check(cxx.returncode != 0 and "error E01" in cxx.stderr,
                  f"load {label} {extra}: cxx reports E01xx", cxx)
            check((crux.returncode, crux.stderr) == (cxx.returncode, cxx.stderr),
                  f"load {label} {extra}: crux diagnostics == cxx", crux)
    result = run([cruxc, "check", work / "hello.cx", "--frontend=crux"], work,
                 CRUX_INTERNAL_FRONTEND_SELFTEST="load")
    check(result.returncode == 0 and "cxfront selftest load: ok" in result.stderr,
          "selftest load (cxf_load walk + bounds)", result)


CHECK_FILES = {
    "main.cx": (
        "module main;\n"
        "import util as u;\n"
        "\n"
        "struct S {\n"
        "    x: i32;\n"
        "}\n"
        "\n"
        "struct S {\n"
        "    y: i32;\n"
        "}\n"
        "\n"
        "ref struct R {\n"
        "    x: i32;\n"
        "}\n"
        "\n"
        "linear struct L {\n"
        "    x: i32;\n"
        "}\n"
        "\n"
        "enum E {\n"
        "    A,\n"
        "    B,\n"
        "}\n"
        "\n"
        "struct G<T, T> {\n"
        "    x: i32;\n"
        "}\n"
        "\n"
        "struct H<i32> {\n"
        "    x: i32;\n"
        "}\n"
        "\n"
        "@runtime::lang_item(\"StringView\")\n"
        "ref struct V {\n"
        "    x: i32;\n"
        "}\n"
        "\n"
        "const K: i32 = 1;\n"
        "\n"
        "interface I {\n"
        "    fn f(self: &Self): i32;\n"
        "    fn f(self: &Self): i32;\n"
        "}\n"
        "\n"
        "struct P<T> {\n"
        "    x: T;\n"
        "}\n"
        "\n"
        "fn P.get(self: &P<T>): i32 {\n"
        "    return 0;\n"
        "}\n"
        "\n"
        "fn same<u>(x: i32): i32 {\n"
        "    return x;\n"
        "}\n"
        "\n"
        "fn shadow<void>(x: i32): i32 {\n"
        "    return x;\n"
        "}\n"
        "\n"
        "export C fn crux_bad(): i32 {\n"
        "    return 0;\n"
        "}\n"
        "\n"
        "export C fn twice(): i32 {\n"
        "    return 0;\n"
        "}\n"
        "\n"
        "export C fn pick<T>(): i32 {\n"
        "    return 0;\n"
        "}\n"
        "\n"
        "extern C fn puts(s: u8*): i32;\n"
        "\n"
        "fn main(): i32 {\n"
        "    return u::one();\n"
        "}\n"
    ),
    "util.cx": (
        "module util;\n"
        "\n"
        "pub fn one(): i32 {\n"
        "    return 1;\n"
        "}\n"
        "\n"
        "export C fn twice(): i32 {\n"
        "    return 2;\n"
        "}\n"
    ),
}

# P3.4a carry samples: (main.cx, dump lines it must hold).
CARRY_FILES = {
    "statements": ("""module main;

struct Box<T> {
    x: T;
}

struct Local {
    x: i32;
}

struct Pair<A, B> {
    a: A;
    b: B;
}

interface Show {
    fn show(self: &Self): i32;
}

i32 impl Show;

u8 impl Show;

Local impl Show;

Box<i32> impl Show;

Box<T: Show> impl Show;

Pair<X: Show, Y> impl Show;

fn i32.show(self: &Self): i32 {
    return 1;
}

fn i32.show(self: &Self): i32 {
    return 2;
}

fn u8.show<T>(self: &Self): i32 {
    return 3;
}

fn Local.show(self: &Self): i32 {
    return 4;
}

fn main(): i32 {
    return 0;
}
""", ["a bounded statement head", "in its own module; list it on the declaration",
      "names one instance of generic type 'Box'", "is already defined for this type",
      'fn "u8.show" "crux_fn_main$u8.show" 1 0 0 "T"',
      'fn "Local.show" "crux_fn_main$Local.show" 1 0 0']),
    "owner_bounds": ("""module main;

struct Box<T> {
    x: T;
}

struct Local {
    x: i32;
}

struct Pair<A, B> {
    a: A;
    b: B;
}

interface Show {
    fn show(self: &Self): i32;
}

fn Box<T: Show>.get(self: &Self): i32 {
    return 5;
}

fn Local<T: Show>.bad(self: &Self): i32 {
    return 6;
}

fn Pair<A: Show>.short(self: &Self): i32 {
    return 7;
}

fn Pair<A: Show, B>.full(self: &Self): i32 {
    return 8;
}

fn Pair<X: Show, B>.renamed(self: &Self): i32 {
    return 9;
}

struct Owned<T: Copy> {
    x: T;
}

fn Owned<T: Copy>.dup(self: &Self): i32 {
    return 10;
}

struct List<linear T> {
    x: T;
}

fn List<T>.clear(self: &mut Self) {
}

fn List<T: Copy>.copy(self: &Self): i32 {
    return 11;
}

fn List<linear T: Show>.show(self: &Self): i32 {
    return 12;
}

fn main(): i32 {
    return 0;
}
""", ['fn "Box.get" "crux_fn_main$Box.get" 0 0 1 "T"',
      'fn "Pair.full" "crux_fn_main$Pair.full" 0 0 2 "A" "B"',
      "`Local` takes no parameters here", "re-spells every parameter of Pair<A, B>",
      'sig "Box.get" 0', 'bound "T" 0 0 0 0 0 - "main.Show"', 'sig "Owned.dup" 1',
      "duplicate bound 'Copy'", 'sig "List.clear" 0', 'bound "T" 0 0 0 0 0 -',
      'bound "T" 1 0 0 0 0 100', 'bound "T" 0 0 0 0 1 - "main.Show"']),
    "markers": ("""module main;

/// Raw handle, never shared mutably.
struct Handle impl unsafe Share {
    p: i32;
}

struct NoDoc impl unsafe Transfer {
    p: i32;
}

struct Wrap<T> {
    x: T;
}

struct Pair<A, B> {
    a: A;
    b: B;
}

enum Tag {
    One,
}

/// Wrap guards its value.
Wrap<T: Share> impl unsafe Share;

/// Twice.
Wrap<T> impl unsafe Share;

/// Wrong bound.
Pair<A: Copy, B> impl unsafe Transfer;

/// Wrong name.
Pair<X, B> impl unsafe Share;

/// Not unsafe.
Tag impl Share;

/// Foreign.
i32 impl unsafe Share;

/// Instance.
Wrap<i32> impl unsafe Transfer;

Tag impl unsafe Transfer;

fn Wrap.get(self: &Self): i32 {
    return 1;
}

fn Tag.get(self: &Self): i32 {
    return 2;
}

fn main(): i32 {
    return 0;
}
""", ["comment directly above the declaration", "'Wrap' already opts in to Share",
      "'A: Copy' is not a marker condition", "as declared: 'A', not 'X'",
      "is inferred from the type's parts", "`i32 impl unsafe Share;` belongs in the module",
      "as declared: 'T', not 'i32'", "comment directly above the statement",
      'fn "Tag.get" "crux_fn_main$Tag.get" 1 0 0', 'fn "Wrap.get" "crux_fn_main$Wrap.get" 1 0 0']),
    "qualified": ("""module main;

interface Mul<R> {
    fn mul(self: Self, rhs: R): Self;
}

interface Show {
    fn show(self: &Self): i32;
}

struct Vec3 impl Mul<f32>, Mul<Vec3> {
    x: f32;
}

struct NotI {
    x: i32;
}

i32 impl Show;

u8 impl Mul<u8>;

fn Vec3.Mul<f32>.mul(self: Vec3, rhs: f32): Vec3 {
    return self;
}

fn Vec3.Mul<Vec3>.mul(self: Vec3, rhs: Vec3): Vec3 {
    return self;
}

fn Vec3.NotI.mul(self: Vec3, rhs: Vec3): Vec3 {
    return self;
}

fn i32.Show.show(self: &Self): i32 {
    return 1;
}

fn u8.Mul<u8>.mul(self: u8, rhs: u8): u8 {
    return self;
}

fn main(): i32 {
    return 0;
}
""", ['fn "Vec3.mul" "crux_fn_main$Vec3.Mul<f32>.mul" 0 0 0',
      'fn "Vec3.mul" "crux_fn_main$Vec3.Mul<Vec3>.mul" 0 0 0',
      'fn "i32.show" "crux_fn_main$i32.Show.show" 0 0 0',
      'fn "u8.mul" "crux_fn_main$u8.Mul<u8>.mul" 0 0 0', "'NotI' is not an interface"]),
}


# P3.4b c5 slice 1: the D478 template bounds (resolve_bounds) across struct / enum / alias,
# local, imported and dotted cross-module interfaces, and each refusal the loop reports.
BOUNDS_FILES = {
    "main.cx": """module main;
import util;
import util::Ord2;

interface Show {
    fn show(self: &Self): i32;
}

interface Pair2<A, B> {
    fn pair(self: &Self): i32;
}

struct Plainly<T: Plain, U: Copy, ref R, W: Share + Transfer> {
    t: T;
}

struct Shown<T: Show + util::Eq2 + Ord2> {
    t: T;
}

enum Choice<T: Show> {
    one { value: T },
}

struct Twice<T: Copy + Copy> {
    t: T;
}

struct Defaulted<T = i32> {
    t: T;
}

struct Closure<F: Fn> {
    f: F;
}

struct Lin<T: Linear> {
    t: T;
}

struct PlainLin<linear T: Plain> {
    t: T;
}

struct Unknown<T: Missing> {
    t: T;
}

struct Bare<T: Pair2> {
    t: T;
}

fn main(): i32 {
    return 0;
}
""",
    "util.cx": """module util;

pub interface Eq2 {
    fn eq2(self: &Self): bool;
}

pub interface Ord2 {
    fn ord2(self: &Self): i32;
}
""",
}


# P3.4b carries: a dotted bound in each refusal message (display_name `util::X`), the private
# and too-many-args refusals, and a qualified member through a module path (`fn
# V.util::Mul2<f32>.mul`, written_interface over the index pass's names of a later unit).
BOUNDS_DISPLAY_FILES = {
    "main.cx": """module main;
import util;

interface Show {
    fn show(self: &Self): i32;
}

struct NoModule<T: nomod::Eq2> {
    t: T;
}

struct NoMember<T: util::Nope> {
    t: T;
}

struct Hidden<T: util::Secret> {
    t: T;
}

struct TooMany<T: Show<i32>> {
    t: T;
}

struct TooManyDotted<T: util::Eq2<i32, u8>> {
    t: T;
}

struct NeedsArgs<T: util::Pair3> {
    t: T;
}

struct Again<T: util::Eq2 + util::Eq2> {
    t: T;
}

struct Scaled<T: util::Mul2<f32>, U: util::Mul2<u8> + Show> {
    t: T;
}

struct ValueArg<T: util::Mul2<3>> {
    t: T;
}

struct V impl util::Mul2<f32> {
    x: f32;
}

fn V.util::Mul2<f32>.mul(self: V, rhs: f32): V {
    return V { x: self.x * rhs };
}

fn V.util::NotI<f32>.mul(self: V, rhs: f32): V {
    return self;
}

fn main(): i32 {
    return 0;
}
""",
    "util.cx": """module util;

pub interface Eq2 {
    fn eq2(self: &Self): bool;
}

interface Secret {
    fn secret(self: &Self): i32;
}

pub interface Pair3<A> {
    fn pair(self: &Self): i32;
}

pub interface Mul2<Rhs> {
    fn mul(self: Self, rhs: Rhs): Self;
}

pub struct NotI {
    x: i32;
}
""",
}

# P3.4b s3: field loops (resolve_type over each struct field / enum payload field).
FIELDS_FILES = {
    "main.cx": """module main;

import util;

c opaque Handle;

struct Ok {
    a: i32;
    b: i32?;
    c: i32*?;
    d: u8[4];
    e: Result<i32, util::Err>;
    f: util::Pub;
    g: const i32*;
    h: Handle*;
}

ref struct View {
    s: &i32;
    t: &mut Ok;
}

struct Dup {
    a: i32;
    a: i32;
}

struct HoldsView {
    v: View;
}

struct HoldsBorrow {
    r: &i32;
}

struct Empty {
    v: void;
}

struct Unknown {
    x: Missing;
}

struct Private {
    p: util::Hidden;
}

struct Box<T> {
    t: T;
}

struct NeedsArgs {
    b: Box;
}

struct BadPath {
    q: nomod::Thing;
}

struct Opaque {
    h: Handle;
}

struct BadLength {
    a: u8["x"];
}

enum Event {
    none,
    count { value: i32, view: View? },
}

enum NoVariants {
}

enum DupVariant {
    a,
    a,
}

enum VoidPayload {
    a { v: void },
}

ref enum RefEvent {
    seen { v: View },
}

fn main(): i32 {
    return 0;
}
""",
    "util.cx": """module util;

pub struct Pub {
    x: i32;
}

struct Hidden {
    x: i32;
}

pub enum Err {
    bad,
}
""",
}


# P3.4b s5: generic instances (make_instance), generic and plain type aliases.
INSTANCE_FILES = {
    "main.cx": """module main;

import std::collection::array_list::ArrayList;
import util;

c opaque Handle;

struct Pair<A, B> {
    a: A;
    b: B;
}

enum Maybe<T> {
    none,
    some { value: T },
}

struct List<T> {
    value: T;
    next: own List<T>?;
}

type Twin<T> = Pair<T, T>;
type Bytes = ArrayList<u8>;
type Raw = Handle;

struct Holder<T> {
    p: Pair<i32, bool>;
    q: Twin<u8>;
    v: ArrayList<i32>;
    b: Bytes;
    n: Pair<Pair<u8, u8>, T>?;
    m: Maybe<T>;
    l: List<i32>;
    u: util::Cell<T>;
    w: util::Wide;
    r: Raw*;
    t: ((i32, bool), Pair<u8, T>)?;
}

ref struct TupleView {
    r: (&i32, u8);
}

struct TupleBorrow {
    r: (&i32, u8);
}

struct TupleVoid {
    v: (i32, void);
}

struct Arity {
    p: Pair<i32>;
}

struct Constant {
    p: Pair<i32, 4>;
}

struct VoidArg {
    p: Pair<i32, void>;
}

struct NotGeneric {
    p: util::Wide<i32>;
}

struct BareAlias {
    t: Twin;
}

struct PrivateTemplate {
    s: util::Secret<i32>;
}

struct PrivateAlias {
    s: util::Hidden;
}

struct OpaqueValue {
    h: Raw;
}

fn main(): i32 {
    return 0;
}
""",
    "util.cx": """module util;

pub struct Cell<T> {
    t: T;
}

struct Secret<T> {
    t: T;
}

pub type Wide = Cell<u64>;
type Hidden = Cell<u8>;
""",
}


# P3.4b s5 carry: check_instance_bounds for parameter args (the bounds a scope parameter
# declares meet the template's; a parametric composite waits for its concrete instance).
INSTANCE_BOUND_FILES = {
    "main.cx": """module main;

import util;

interface Show {
    fn show(self: &Self): i32;
}

interface Scale<R> {
    fn scale(self: &Self, r: R): i32;
}

struct Pair<A, B> {
    a: A;
    b: B;
}

struct Need<T: Copy> {
    t: T;
}

struct Flat<T: Plain> {
    t: T;
}

struct Shared<T: Share + Transfer> {
    t: T;
}

struct Shown<T: Show> {
    t: T;
}

struct Scaled<T: Scale<f32>> {
    t: T;
}

type Twin<T: Copy> = Pair<T, T>;

struct Good<C: Copy, P: Plain, S: Share + Transfer, W: Show, F: Scale<f32>, K: util::Key> {
    a: Need<C>;
    b: Need<P>;
    c: Flat<P>;
    d: Shared<S>;
    e: Shown<W>;
    f: Scaled<F>;
    g: Twin<C>;
    h: Need<Pair<W, W>>?;
    i: util::Keyed<K>;
    j: own Need<C>?;
}

struct NoCopy<U> {
    n: Need<U>;
}

struct NoPlain<U: Copy> {
    n: Flat<U>;
}

struct NoShare<U: Transfer> {
    n: Shared<U>;
}

struct NoTransfer<U: Share> {
    n: Shared<U>;
}

struct NoShow<U> {
    n: Shown<U>;
}

struct WrongArgs<U: Scale<f64>> {
    n: Scaled<U>;
}

struct NoAlias<U> {
    n: Twin<U>;
}

struct NoRemote<U> {
    n: util::Keyed<U>;
}

enum Later<U> {
    none,
    some { n: Need<U> },
}

linear struct Token {
    x: i32;
}

ref struct Borrowing {
    p: Pair<&i32, u8>;
}

ref struct BorrowSlice {
    p: Pair<Slice<i32>, u8>?;
}

ref struct BorrowTuple {
    p: Pair<(&mut Pair<i32, u8>, u8), u8>;
}

struct Linear {
    p: Pair<Token, u8>;
}

struct LinearParam<linear U> {
    p: Pair<own U?, u8>;
}

fn main(): i32 {
    return 0;
}
""",
    "util.cx": """module util;

pub interface Key {
    fn key(self: &Self): u64;
}

pub struct Keyed<T: Key> {
    t: T;
}
""",
}


# P3.4b s5 carry: lang item types (an imported StringView, `std::string::StringView` /
# `std::ffi::CStr` by path) resolve to their std struct.
LANG_FILES = {
    "main.cx": """module main;

import std::ffi;
import std::string::StringView;

ref struct Views {
    a: StringView;
    b: std::string::StringView;
    c: std::ffi::CStr;
    d: StringView?;
}

struct Owned {
    s: StringView;
}

fn main(): i32 {
    return 0;
}
""",
}


SIGS_FILES = {
    "main.cx": """module main;

struct S {
    a: i32;
}

ref struct View {
    s: &i32;
}

struct Pair<A, B> {
    a: A;
    b: B;
}

enum Mode {
    on,
    off,
}

fn plain(x: i32, y: &mut S): i32? {
    return none;
}

fn bounded<T: Copy, ref U>(t: T, u: U): T {
    return t;
}

fn S.get(self: &Self): i32 {
    return self.a;
}

fn S.peek(self: &S): &i32 {
    return &self.a;
}

fn Pair.first(self: &Self): &A {
    return &self.a;
}

fn Mode.flip(self: Mode): Mode {
    return self;
}

fn stop(): never {
    while (true) {}
}

fn pick(a: &i32, b: &i32): &i32 from b {
    return b;
}

fn both(a: &i32, b: &i32): &i32 from a, b {
    return a;
}

fn text(): StringView {
    return "hi";
}

fn void_param(v: void) {
}

interface Shape {
    fn bad(self: &Self): Self.Missing;
}

interface Lines {
    fn all(self: &Self): Self[2];
}

const K: usize = 4;

interface Items {
    type Item;
    fn all(self: &Self): Slice<Self.Item>;
    fn grid(self: &Self): Self.Item[K];
}

interface Zero {
    type Item;
    fn none(self: &Self): Self.Item[K / 0];
}

interface Pick {
    fn pick(self: &Self, a: i32): &i32 from a;
    fn fine(self: &Self, a: &i32): (Self, i32);
}

extern C fn c_ok(a: i32, p: u8*, q: const u8*): u64;

extern C fn c_bool(b: bool);

extern C fn c_char(): char;

extern C fn c_null(p: (u8*)?, q: (const u8*)?): (u8*)?;

fn ref_ref(v: &View?) {
}

fn ret_ref(v: View): &View {
    return &v;
}

fn S.a(self: &S) {
}

fn Missing.m(self: i32) {
}

fn S.bad(self: i32) {
}

fn from_plain(a: &i32): i32 from a {
    return 0;
}

fn ambiguous(a: &i32, b: &i32): &i32 {
    return a;
}

fn no_input(): &mut i32 {
    return none;
}

fn unshared(a: &i32): &mut i32 {
    return a;
}

fn not_borrowed(a: i32): &i32 from a {
    return &a;
}

fn twice(a: &i32): &i32 from a, a {
    return a;
}

fn main(): i32 {
    return 0;
}
""",
}


DESTRUCTOR_FILES = {
    "main.cx": """module main;

struct S {
    a: i32;
}

struct Holder<T> {
    x: T;
}

enum E {
    a,
}

enum Opt<T> {
    some { v: T },
    none,
}

struct Bad {
    a: i32;
}

struct Extra {
    a: i32;
}

struct Var {
    a: i32;
}

struct Named {
    a: i32;
}

struct Pair<A, B> {
    a: A;
    b: B;
}

drop fn S(self: &mut S) {
}

drop fn Holder(self: &mut Self) {
}

drop fn E(self: &mut E) {
}

drop fn Opt(self: &mut Opt<T>) {
}

drop fn Bad(self: &Bad) {
}

drop fn Extra(self: &mut Extra, more: i32) {
}

drop fn Var(var self: &mut Var) {
}

drop fn Named(other: &mut Named) {
}

drop fn Missing(self: &mut S) {
}

drop fn Pair(self: &mut Pair<B, A>) {
}

fn main(): i32 {
    return 0;
}
""",
}


MUTABLE_FILES = {
    "main.cx": """module main;

ref struct Lend<T> {
    a: &mut T;
}

ref struct Look {
    a: &mut i32;
}

fn lend<T>(x: &mut T): Lend<T> {
    return Lend<T> { a: x };
}

fn lend_shared(x: &i32): Lend<i32> {
    return none;
}

fn made(): Lend<u8> {
    return none;
}

fn look(): Look {
    return none;
}

fn tup(a: &mut i32): (&mut i32, u8) {
    return (a, 0);
}

fn tup_shared(a: &i32): (&mut i32, u8) {
    return (a, 0);
}

fn tup_none(): (&mut i32, u8) {
    return none;
}

fn main(): i32 {
    return 0;
}
""",
}


SEALED_FILES = {
    "main.cx": """module main;

fn Slice.first_or(self: Self, d: T): T {
    return d;
}

fn Option.or_else(self: Self, d: T): T {
    return d;
}

fn u32.twice(self: u32): u32 {
    return self;
}

fn main(): i32 {
    return 0;
}
""",
}


TARGET_FILES = {
    "main.cx": """module main;

@target::os("windows")
fn pick(): i32 {
    return 1;
}

@target::family("posix")
fn pick(): i32 {
    return 2;
}

@target::os("windows")
fn gated(x: void): i32 {
    return 1;
}

@target::family("posix")
fn gated(x: void): i32 {
    return 2;
}

fn main(): i32 {
    return pick();
}
""",
}

C_SCALAR_FILES = {
    "main.cx": """module main;

struct c_thing {
    x: i32;
}

fn f(x: c_int, y: &c_char, z: c_bool): c_long {
    return 0;
}

fn g(x: c_size[2], t: c_thing): c_ulonglong {
    return 0;
}

fn bad(x: c_nope): i32 {
    return 0;
}

fn main(): i32 {
    return 0;
}
""",
}

ARENA_FILES = {
    "main.cx": """module main;

import std::memory::arena;

fn broken(x: Nope): i32 {
    return 0;
}

fn main(): i32 {
    return 0;
}
""",
}

# Statement members (`T impl I;` + `fn T.m`): scalar / alias targets share one method table,
# another module's struct clashes with its inherent methods and fields, a foreign generic
# template is E0901; `from p.field` names a borrowed ref struct field.
MEMBER_UTIL = """module util;

pub struct Cell {
    n: i32;
}

pub struct Other {
    n: i32;
}

pub struct Fld {
    show: i32;
}

pub struct G<T> {
    x: T;
}

pub fn Other.show(self: &Self): i32 {
    return 0;
}
"""

MEMBER_FILES = {
    "util.cx": MEMBER_UTIL,
    "main.cx": """module main;

import util;

interface Show {
    fn show(self: &Self): i32;
}

interface Tell {
    fn show(self: &Self): i32;
}

type U16 = u16;

u16 impl Show;

U16 impl Tell;

util::Cell impl Show;

util::Other impl Show;

util::Fld impl Show;

util::G impl Show;

fn u16.show(self: &Self): i32 {
    return 1;
}

fn U16.show(self: &Self): i32 {
    return 2;
}

fn util::Cell.show(self: &util::Cell): i32 {
    return 5;
}

fn util::Other.show(self: &Self): i32 {
    return 6;
}

fn util::Fld.show(self: &Self): i32 {
    return 7;
}

ref struct View {
    r: &i32;
    m: &mut i32;
    n: i32;
}

fn pick(p: &View): &i32 from p.r {
    return p.r;
}

fn grab(p: &mut View): &mut i32 from p.m {
    return &mut *p.m;
}

fn bad1(p: &View): &i32 from p.zz {
    return p.r;
}

fn bad2(p: &View): &i32 from p.n {
    return p.r;
}

fn bad3(p: &View): &mut i32 from p.m {
    return &mut *p.m;
}

fn main(): i32 {
    return 0;
}
""",
}

# Qualified members (`fn T.I.m`): a statement's claims its target; one no statement owns is E0413.
QUALIFIED_FILES = {
    "main.cx": """module main;

interface Show {
    fn show(self: &Self): i32;
}

u32 impl Show;

fn u32.Show.show(self: &Self): i32 {
    return 3;
}

fn i64.Show.show(self: &i64): i32 {
    return 4;
}

fn main(): i32 {
    return 0;
}
""",
}

# Closure bounds on a fn's parameters (R4d d3, D747): the signature resolves part by part, only
# Share / Transfer join it, and the bound implies `ref` unless Transfer (D766 / D861).
CLOSURE_FILES = {
    "main.cx": """module main;

fn apply<F: Fn(i32): i32>(f: F, x: i32): i32 {
    return f(x);
}

fn bump<F: FnMut(): i32 + Share>(f: &mut F): i32 {
    return f();
}

fn send<F: FnOnce(): i32 + Transfer>(f: F): i32 {
    return f();
}

fn through<T, F: Fn(T): T>(f: F, x: T): T {
    return f(x);
}

fn keep<F: Fn(): i32>(f: &F): &F {
    return f;
}

fn lost<F: Fn(Nope): i32>(f: F): i32 {
    return 0;
}

fn both<F: Fn(): i32 + Copy>(f: F): i32 {
    return 0;
}

fn bare<F: Fn>(f: F): i32 {
    return 0;
}

fn main(): i32 {
    return 0;
}
""",
}

# Statics and `extern C let / var` storage (Phases::signatures' globals loop): resolved types,
# C symbols (name / runtime / duplicate), C storage types, static borrow rules, rebinding.
GLOBALS_FILES = {
    "main.cx": """module main;

import util;

struct S {
    a: i32;
}

ref struct R {
    x: &i32;
}

static COUNT: i32 = 0;
static TABLE: u8[4] = [1, 2, 3, 4];
static HELD: R = R { x: &COUNT };
static LENT: &i32 = &COUNT;
static TWICE: i32 = 1;
static TWICE: i32 = 2;

extern C let errno_x: i32;
extern C var cursor: u8*;
extern C let lanes: c_int[4];
extern C let maybe: (const u8*)?;
extern C let flag_c: c_bool;
@link::name("real_sym")
extern C let renamed: u32;
@link::dllimport
extern C let imported: i64;
extern C let native: bool;
extern C let letter: char;
extern C let pair: (i32, u8);
extern C let view: &i32;
extern C let whole: S;
extern C let lost: Nope;
@link::name("9bad")
extern C let numbered: i32;
extern C let crux_mine: i32;
extern C let shared_sym: i32;
extern C fn twin_sym(): i32;
extern C let twin_sym: i32;

fn main(): i32 {
    return 0;
}
""",
    "util.cx": """module util;

pub extern C let shared_sym: i32;
""",
}

# Struct and field directives: literal `@layout::align` / `packed` pass; check_bitfield's E0842 /
# E0901 on native struct fields.
DIRECTIVE_FILES = {
    "main.cx": """module main;

@layout::align(8)
struct Aligned {
    bytes: u8[52];
}

@layout::packed
struct Bits {
    @layout::bits(3)
    low: u8;
    @layout::bits(1)
    on: bool;
    @layout::align(4)
    wide: u32;
}

struct Wide {
    @layout::bits(9)
    a: u8;
}

struct Real {
    @layout::bits(3)
    a: f32;
}

struct Both {
    @layout::bits(3)
    @layout::align(4)
    a: u32;
}

fn main(): i32 {
    return 0;
}
""",
}

# c struct / c union fields: c_compatible and its E0609s, the empty union, bits on a union.
C_LAYOUT_FILES = {
    "main.cx": """module main;

c struct Point {
    x: i32;
    y: f32;
}

c union Word {
    whole: u32;
    bytes: u8[4];
}

c enum Mode: i32 {
    A = 0,
}

c struct Holder {
    p: Point*;
    q: (const u8*)?;
    inner: Point;
    w: Word;
    grid: Point[2];
    m: Mode;
}

c union Empty {
}

c struct BadBool {
    flag: bool;
}

struct Native {
    a: i32;
}

c struct BadNative {
    n: Native;
}

c struct BadTuple {
    t: (i32, u8);
}

c union BadBits {
    @layout::bits(3)
    a: u8;
}

fn main(): i32 {
    return 0;
}
""",
}

# Named array lengths (s6 subset): literal const items, `-` and `+ - * /` over them, and the
# fold_length_value refusals.
LENGTH_FILES = {
    "main.cx": """module main;

const N: usize = 4;
const Z: usize = 0;
const H: u32 = 0x1_0;

struct A {
    a: u8[N];
    b: u8[N * 2 + 1];
    c: u8[N - 1];
    d: u8[N / 2];
    h: u16[H];
}

struct Div {
    a: u8[N / Z];
}

struct Neg {
    a: u8[Z - N];
}

struct Gone {
    a: u8[Missing];
}

struct Mod {
    a: u8[N % 2];
}

struct Minus {
    a: u8[-N];
}

struct Flag {
    a: u8[true];
}

fn pick(x: u8[N]): u8[N + 1] {
    return [x[0], x[1], x[2], x[3], 0];
}

fn main(): i32 {
    return 0;
}
""",
}

# Fn pointer types (R4d d2, R6a.7): native and C pointers in fields / aliases / sigs / C
# layouts / statics, their names (`extern C fn(void*):u32`, `(fn():i32)[2]`), and each refusal.
FN_POINTER_FILES = {
    "main.cx": """module main;

type Start = extern C fn(void*): u32;

struct Table {
    run: fn(i32, u8): i32;
    done: fn();
    start: Start;
    maybe: (extern C fn(i32): i32)?;
    many: (fn(): i32)[2];
    nested: fn(fn(i32): i32): bool;
    owned: own fn(): u8;
    print: extern C fn(const u8*, ...): i32;
    wide: extern C fn(i128, c_bool): u64;
}

c struct Callbacks {
    on: extern C fn(i32);
    off: (extern C fn())?;
}

c struct BadCallback {
    f: fn(i32);
}

struct VoidParam {
    f: fn(void);
}

struct NativeBool {
    f: extern C fn(bool): i32;
}

struct NativeChar {
    f: extern C fn(): char;
}

struct TupleArg {
    f: extern C fn((i32, u8));
}

struct RefArg {
    f: extern C fn(&i32);
}

struct Generic<T> {
    f: extern C fn(T*);
    g: fn(T): T;
}

struct Lends {
    f: fn(): &i32;
}

static HOOK: (extern C fn(i32))? = null;

fn call(f: fn(i32): i32, x: i32): i32 {
    return f(x);
}

fn peek(f: &fn(): u8): u8 {
    return (*f)();
}

extern C fn take(cb: extern C fn(void*): u32, maybe: (extern C fn())?): i32;

fn main(): i32 {
    return 0;
}
""",
}

# P3.4b: distinct fields (`repr`) and their C layout through the repr chain, and generic c
# structs (bare parameter fields, instances by value, the union / directive refusals).
DISTINCT_FILES = {
    "main.cx": """module main;

distinct Handle: u32;
distinct Wrapped: Handle;
distinct Flag: bool;

c struct Uses {
    h: Handle;
    w: Wrapped;
}

c struct BadFlag {
    f: Flag;
}

c struct Object<V, T> {
    lpVtbl: const V*;
    refs: u32;
    vtbl: V;
    value: T;
}

c struct Holder {
    o: Object<u32, u8>*;
}

c struct ByValue {
    o: Object<u32, u8>;
}

struct Native<T> {
    x: T;
}

c struct HoldNative {
    n: Native<u32>;
}

c union Gen<T> {
    a: T;
}

@layout::packed
c struct Packed<T> {
    a: T;
}

c struct Bits<T> {
    @layout::bits(3)
    x: u32;
    y: T;
}

fn main(): i32 {
    return 0;
}
""",
}


# P3.4b: interface references `&I` / `&mut I` (local, imported, dotted; private and generic
# refusals) and closure types `&Fn(..)` / `&mut FnMut(..)` / `own FnOnce(..)` (Interface
# referents named `module.I` / `Fn(..)`), with their displays and refusals.
DYN_FILES = {
    "main.cx": """module main;
import util;
import util::Shape;

interface Show {
    fn show(self: &Self): i32;
}

ref struct Views {
    a: &Show;
    b: &mut Show;
    c: &Shape;
    d: &util::Shape;
    e: (&Show)?;
    f: &Fn(i32): i32;
    g: &mut FnMut(u8);
    h: &Fn();
}

struct Owns {
    once: own FnOnce(): u32;
    many: own Fn(i32, bool): i64;
    each: own FnMut();
}

struct Hold {
    v: &Show;
}

ref struct Once {
    f: &FnOnce(): i32;
}

ref struct Private {
    p: &util::Hidden;
}

ref struct Generic {
    g: &util::Gen;
}

ref struct Args {
    s: &Show<i32>;
}

ref struct LendsBack {
    f: &Fn(): &i32;
}

c struct Native {
    f: own Fn(i32): i32;
}

fn call(f: &Fn(i32): i32, s: &Show): i32 {
    return 0;
}

fn main(): i32 {
    return 0;
}
""",
    "util.cx": """module util;

pub interface Shape {
    fn area(self: &Self): i32;
}

interface Hidden {
    fn hide(self: &Self): i32;
}

pub interface Gen<T> {
    fn get(self: &Self): i32;
}
""",
}

# P3.4b: C records and distincts by value in a C signature (c_signature, R6a.6 / R6a.9b).
C_RECORD_FILES = {
    "main.cx": """module main;

import util::Code;
import util::Word;
import util::Flag;

c struct Point {
    x: i32;
    y: i32;
}

c union Bits {
    i: u32;
    f: f32;
}

c struct Empty {
}

c struct Hollow {
    e: Empty;
    none: u8[0];
}

c struct Nested {
    p: Point;
    e: Empty;
}

distinct Handle: u32;
distinct Wide: i128;

c enum Mode: u8 {
    off = 0,
    on = 1,
}

struct Native {
    x: i32;
}

enum Color {
    red,
    green,
}

extern C fn take_point(p: Point): Point;
extern C fn take_bits(b: Bits, n: Nested): Bits;
export C fn take_handle(h: Handle, m: Mode): Handle {
    return h;
}
extern C fn take_code(c: Code, w: Word): Code;
extern C fn take_flag(f: Flag);
extern C fn take_empty(e: Empty);
extern C fn take_hollow(): Hollow;
extern C fn take_wide(w: Wide);
extern C fn take_native(n: Native);
extern C fn take_color(c: Color);
extern C fn take_tuple(t: (i32, u8));

fn main(): i32 {
    return 0;
}
""",
    "util.cx": """module util;

pub c enum Code: u32 {
    none = 0,
}

pub distinct Word: c_long;
pub distinct Flag: c_bool;
""",
}

# P3.4b: associated type projections `T.Name` and `Self.Name` in requirement type arguments.
PROJECTION_FILES = {
    "main.cx": """module main;

interface Op {
    type Output;
    ref type View;
    fn poll(self: &mut Self): Maybe<Self.Output>;
}

interface Lend {
    ref type View;
    fn peek(self: &Self): Maybe<Self.View>;
}

interface Bad {
    fn get(self: &Self): Maybe<Self.Nope>;
}

struct Maybe<T> {
    value: T;
}

struct Task<O: Op> {
    op: O;
    output: O.Output?;
}

fn same<O: Op>(o: O.Output, v: O.View): O.Output {
    return o;
}

fn spawned<O: Op>(t: &Task<O>): bool {
    return true;
}

fn missing<T: Op>(x: T.Missing) {
}

fn main(): i32 {
    return 0;
}
""",
}

# P3.4b: `wraps` variants (check_wrap_target E0305, check_wraps E0304).
WRAPS_FILES = {
    "main.cx": """module main;

enum ReadError {
    eof,
}

enum WriteError {
    full,
}

enum LoadError {
    missing,
    io wraps ReadError,
    out wraps WriteError,
}

enum Twice {
    a wraps ReadError,
    b wraps ReadError,
}

enum Opt {
    a wraps ReadError?,
}

enum Gen<E> {
    a wraps E,
}

enum GenTwo<E> {
    a wraps E,
    b wraps ReadError,
}

fn main(): i32 {
    return 0;
}
""",
}

# P3.4b: `async fn` signatures check as plain ones (borrow sources are not dumped).
ASYNC_FILES = {
    "main.cx": """module main;

async fn tick(n: &i32, m: &mut u8): i32 {
    return 1;
}

async fn plain_from(a: &i32): i32 from a {
    return 1;
}

fn main(): i32 {
    return 0;
}
""",
}

SIMD_FILES = {
    "main.cx": """module main;

struct Lanes {
    quad: f32x4;
    wide: Simd<i32, 8>;
}

fn mix(a: f32x4, b: Simd<f32, 4>): u8x16 {
    return u8x16(0);
}

fn bad_lane(a: Simd<bool, 4>) {
}

fn bad_count(a: Simd<f32, 65>) {
}

fn main(): i32 {
    return 0;
}
""",
}

# P3.4b s7 carry: the conformance checks this side does not port yet tail the unit after its
# signatures (frontend_diff counts them); each port drops its reason here.
S7_TAILS = ()

# P3.4b s7 (check_conformances' list loops): resolve_interface errors, unsafe marker, E0418,
# then each requirement's `fn T.m`: missing, mismatched (borrow source too), shared names, pub.
CONFORM_FILES = {
    "main.cx": """module main;

pub interface Area {
    fn area(self: &Self): i32;
}

pub interface Named {
    fn name(self: &Self): &u8 from self;
    fn area(self: &Self): i64;
}

unsafe interface Raw {
    fn raw(self: &Self): i32;
}

pub struct Good impl Area, Raw {
    n: i32;
}

pub fn Good.area(self: &Self): i32 {
    return self.n;
}

fn Good.raw(self: &Self): i32 {
    return 1;
}

pub struct Empty impl Area {
    n: i32;
}

struct Wrong impl Area {
    n: i32;
}

fn Wrong.area(self: &Wrong): u8 {
    return 0;
}

pub struct Both impl Area, Named {
    n: u8;
}

pub fn Both.area(self: &Self): i32 {
    return 0;
}

pub fn Both.name(self: &Self): &u8 {
    return &self.n;
}

pub struct Hidden impl Area {
    n: i32;
}

fn Hidden.area(self: &Self): i32 {
    return 2;
}

struct Twice impl Area, Area {
    n: i32;
}

fn Twice.area(self: &Self): i32 {
    return 3;
}

enum Mark impl Missing, Plain {
    one,
}

struct Safe impl unsafe Area {
    n: i32;
}

fn Safe.area(self: &Self): i32 {
    return 4;
}

fn main(): i32 {
    return 0;
}
""",
}


# P3.4b s7b (check_statements): `T impl I;` over primitives and foreign types: owners_of
# methods, E0418 twice, alias / module-path E0111, E0415 coherence, E0413 extra / mismatch,
# E0412 missing, E0422 unsafe marker, E0417 pub.
STATEMENT_FILES = {
    "main.cx": """module main;

import util;

pub interface Show {
    fn show(self: &Self): i32;
}

unsafe interface Raw {
    fn raw(self: &Self): i32;
}

type Num = u32;

type FarAlias = util::Far;

u32 impl Show;

fn u32.show(self: &Self): i32 {
    return 1;
}

u32 impl Show;

Num impl Show;

util::Far impl util::Tag;

FarAlias impl Show;

util::Pt impl Show;

pub fn util::Pt.show(self: &util::Pt): i32 {
    return 2;
}

pub fn util::Pt.extra(self: &util::Pt): i32 {
    return 3;
}

util::Bad impl Show;

pub fn util::Bad.show(self: &util::Bad): u8 {
    return 0;
}

util::Empty impl Show;

util::Danger impl Raw;

fn util::Danger.raw(self: &util::Danger): i32 {
    return 5;
}

util::Hid impl Show;

fn util::Hid.show(self: &util::Hid): i32 {
    return 6;
}

fn main(): i32 {
    return 0;
}
""",
    "util.cx": """module util;

pub struct Far {
    x: i32;
}

pub struct Pt {
    x: i32;
}

pub struct Bad {
    x: i32;
}

pub struct Empty {
    x: i32;
}

pub struct Danger {
    x: i32;
}

pub struct Hid {
    x: i32;
}

pub interface Tag {
    fn tag(self: &Self): i32;
}
""",
}


# P3.4b s7c (`type T.Name = X;`): list definitions (E0413 none, E0101 twice, E0416 two
# interfaces, E0204 borrowed, silent behind a failed interface), `Self.Item` in a
# requirement, E0412 missing; statement definitions (desugar owner, E0413, E0412).
ASSOC_FILES = {
    "main.cx": """module main;

import util;

pub interface Iter {
    type Item;
    fn next(self: &mut Self): Self.Item?;
}

interface Other {
    type Item;
}

interface Tag {
    type Item;
}

pub struct Count impl Iter {
    n: i32;
}

type Count.Item = i32;

type Count.Extra = u8;

pub fn Count.next(self: &mut Self): i32? {
    return null;
}

struct NoItem impl Iter {
    n: i32;
}

fn NoItem.next(self: &mut Self): i32? {
    return null;
}

struct Twice impl Iter {
    n: i32;
}

type Twice.Item = i32;

type Twice.Item = i64;

fn Twice.next(self: &mut Self): i32? {
    return null;
}

struct Two impl Other, Tag {
    n: i32;
}

type Two.Item = i32;

struct Lend impl Iter {
    n: i32;
}

type Lend.Item = &i32;

fn Lend.next(self: &mut Self): &i32? {
    return null;
}

struct Bad impl Iter {
    n: i32;
}

type Bad.Item = i32;

fn Bad.next(self: &mut Self): u8? {
    return null;
}

struct Lost impl Nope {
    n: i32;
}

type Lost.Item = i32;

util::Far impl Iter;

type util::Far.Item = u8;

pub fn util::Far.next(self: &mut util::Far): u8? {
    return null;
}

util::Pt impl Iter;

pub fn util::Pt.next(self: &mut util::Pt): u8? {
    return null;
}

util::Bad impl Iter;

type util::Bad.Zap = u8;

fn main(): i32 {
    return 0;
}
""",
    "util.cx": """module util;

pub struct Far {
    x: i32;
}

pub struct Pt {
    x: i32;
}

pub struct Bad {
    x: i32;
}
""",
}

# P3.4b s7d: list conformances of generic local owners (conformance_target's parametric
# `Holder<T>`, D479; claims keyed by the template), their `type T.Name` in the template's scope.
GENERIC_CONFORM_FILES = {
    "main.cx": """module main;

pub interface Show {
    fn show(self: &Self): i32;
}

interface Iter {
    type Item;
    fn next(self: &mut Self): Self.Item?;
}

pub struct Holder<T> impl Show, Iter {
    v: T;
}

type Holder.Item = T;

pub fn Holder.show(self: &Self): i32 {
    return 1;
}

fn Holder.next(self: &mut Self): T? {
    return null;
}

enum Opt<T> impl Show {
    some { v: T },
    none,
}

fn Opt.show(self: &Self): i32 {
    return 2;
}

struct Wrong<T> impl Show {
    v: T;
}

fn Wrong.show(self: &Self): i64 {
    return 3;
}

struct Lost<T> impl Show {
    v: T;
}

pub struct Private<T> impl Show {
    v: T;
}

fn Private.show(self: &Self): i32 {
    return 4;
}

struct Pair<A, B> impl Iter {
    a: A;
    b: B;
}

type Pair.Item = B;

fn Pair.next(self: &mut Self): A? {
    return null;
}

fn main(): i32 {
    return 0;
}
""",
}

# P3.4b s7d: `ref type` conformances (lending_fails, D124): the impl names a field of `self`
# (`from self.slots`); `from self` / no source is E0204; signature_matches skips the source.
LENDING_FILES = {
    "main.cx": """module main;

pub interface Walk {
    ref type Item;
    fn next(self: &mut Self): Self.Item?;
}

pub ref struct It<T> impl Walk {
    slots: Slice<T>;
}

type It.Item = &T;

pub fn It.next(self: &mut Self): &T? from self.slots {
    return null;
}

pub ref struct Whole impl Walk {
    slots: Slice<i32>;
}

type Whole.Item = &i32;

pub fn Whole.next(self: &mut Self): &i32? from self {
    return null;
}

pub ref struct Plain impl Walk {
    slots: Slice<i32>;
}

type Plain.Item = i32;

pub fn Plain.next(self: &mut Self): i32? {
    return null;
}

fn main(): i32 {
    return 0;
}
""",
}


# P3.4b s7d: interface type arguments (resolve_interface): count, value, `Self` and concrete
# defaults, a generic owner's own parameters, E0418 per argument list, mismatch after mapping.
INTERFACE_ARGS_FILES = {
    "main.cx": """module main;

pub interface Into<T> {
    fn into(self: &Self): T;
}

pub interface Add<Rhs = Self> {
    fn add(self: &Self, other: Rhs): Self;
}

pub interface Scale<F = f32> {
    fn scale(self: &Self, by: F): Self;
}

pub struct A impl Into<i32>, Into<i64> {
    x: i32;
}

pub fn A.into(self: &Self): i32 {
    return self.x;
}

pub struct B impl Into<i32> {
    x: i32;
}

pub fn B.into(self: &Self): i64 {
    return 0;
}

pub struct C impl Into<i32, u8> {
    x: i32;
}

pub struct D impl Into {
    x: i32;
}

pub struct G impl Into<u8>, Into<u8> {
    x: u8;
}

pub fn G.into(self: &Self): u8 {
    return self.x;
}

pub struct H<T> impl Into<T> {
    x: T;
}

pub fn H.into(self: &Self): T {
    return self.x;
}

pub struct V impl Add {
    x: i32;
}

pub fn V.add(self: &Self, other: V): V {
    return other;
}

pub struct W impl Scale {
    x: f32;
}

pub fn W.scale(self: &Self, by: f64): W {
    return W { x: self.x };
}

fn main(): i32 {
    return 0;
}
""",
}


# P3.4b s7d: qualified members `fn T.I<A>.m` of list conformances: each answers its own
# conformance first, a mismatch is its own E0413 (no E0416), an unused one E0413.
CONSTS_FILES = {
    "main.cx": """module main;

pub interface Sized {
    const N: u32;
}

pub interface Wide {
    const N: u32;
}

pub interface Typed {
    const K: u64;
}

pub struct A impl Sized {
    x: u32;
}

pub struct B impl Sized, Wide {
    x: u32;
}

const B.N: u32 = 2;

pub struct C impl Typed {
    x: u32;
}

const C.K: u32 = 3;

pub struct D impl Sized {
    x: u32;
}

const D.N: u32 = 4;

u32 impl Typed;

i64 impl Typed;

const i64.K: u64 = 5;

pub fn main(): i32 {
    return 0;
}
""",
}

ASSOC_QUALIFIED_FILES = {
    "main.cx": """module main;

pub interface Source<T> {
    type Item;
    fn get(self: &Self): Self.Item;
}

pub interface Plain2 {
    fn id(self: &Self): i32;
}

pub struct A impl Source<i32>, Source<i64> {
    x: i32;
}

type A.Source<i32>.Item = i32;
type A.Source<i64>.Item = i64;

pub fn A.Source<i32>.get(self: &Self): i32 {
    return self.x;
}

pub fn A.Source<i64>.get(self: &Self): i32 {
    return 0;
}

pub struct B impl Source<i32> {
    x: i32;
}

type B.Source<u8>.Item = u8;
type B.Item = i32;

pub fn B.get(self: &Self): i32 {
    return 0;
}

pub struct C impl Source<i32>, Source<u8> {
    x: i32;
}

type C.Item = i32;

pub fn main(): i32 {
    return 0;
}
""",
}

INDEX_PAIR_FILES = {
    "main.cx": """module main;
import std::ops;

pub struct V impl ops::Index, ops::IndexMut {
    x: i32;
}

type V.Output = i32;

pub fn V.index(self: &Self, i: usize): &i32 from self {
    return &self.x;
}

pub fn V.index_mut(self: &mut Self, i: usize): &mut i64 from self {
    return &mut self.x;
}

pub fn main(): i32 {
    return 0;
}
""",
}

CONDITIONAL_FILES = {
    "main.cx": """module main;

pub interface Same {
    fn same(self: &Self, other: &Self): bool;
}

pub interface Show {
    fn show(self: &Self): i32;
}

pub struct Box<T> {
    v: T;
}

Box<T: Same> impl Same;

pub fn Box<T: Same>.same(self: &Self, other: &Self): bool {
    return self.v.same(&other.v);
}

pub struct Pair<T> impl Show {
    a: T;
}

pub fn Pair<T: Same>.show(self: &Self): i32 {
    return 0;
}

pub struct Cell<T> {
    v: T;
}

Cell<T: Copy> impl Show;

pub fn Cell.show(self: &Self): i32 {
    return 0;
}

pub fn main(): i32 {
    return 0;
}
""",
}

INSTANCE_ARG_FILES = {
    "main.cx": """module main;

pub interface Into<T> {
    fn into(self: &Self): T;
}

pub struct G<T> {
    v: T;
}

pub struct H impl Into<G<i32>> {
    x: i32;
}

pub fn H.into(self: &Self): G<i64> {
    return G<i64>{v: 0};
}

pub fn main(): i32 {
    return 0;
}
""",
}

INSTANCE_REQUEST_FILES = {
    "main.cx": """module main;

pub interface Show {
    fn show(self: &Self): i32;
}

pub struct Need<T: Copy> {
    t: T;
}

pub struct Shown<T: Show> {
    t: T;
}

type Twin<T: Copy> = Need<T>;

pub struct Fine impl Show {
    x: i32;
}

pub fn Fine.show(self: &Self): i32 {
    return self.x;
}

pub struct Uses {
    b: Shown<i32>;
    c: Shown<Fine>;
    d: Twin<own i32>;
    e: Need<i32>;
    f: Need<own i32>;
    g: Shown<Bare>;
}

pub struct Bare {
    x: i32;
}

pub fn main(): i32 {
    return 0;
}
""",
}

# P3.4b s8 L1 (D-P3.46): the checks after the signatures unit loop: check_unclaimed_consts
# (E0413, joins the conform diags) and check_c_twins (E0611 on a twin import whose signature
# differs; raw / nullable pointers are one C word, so `free_it` twins match).
# P3.4b s8 L4: the fn registry (Phases::constants loop 1): `static_assert` is reserved (E0101,
# the fn poisoned: its sig is skipped); its diagnostic joins the declare section.
REGISTRY_FILES = {
    "main.cx": """module main;

pub fn twice(x: i32): i32 {
    return x;
}

pub fn twice(x: i64): i64 {
    return x;
}

pub fn static_assert(x: bool): bool {
    return x;
}

pub fn main(): i32 {
    return 0;
}
""",
}

# P3.4b s8 L3: a method adopting its owner's closure bound (the owner's template is E0901) gets
# the adopted copy without the signature: E0102 per method.
OWNER_FN_FILES = {
    "main.cx": """module main;

pub struct S<F: Fn(i32): i32> {
    f: F;
}

pub fn S.call(self: &S<F>, x: i32): i32 {
    return x;
}

pub struct T<H: FnOnce(): i32> {
    h: H;
}

pub fn T.twice<G: Fn(i32): i32>(self: &T<H>, g: G): i32 {
    return 0;
}

pub fn main(): i32 {
    return 0;
}
""",
}

# P3.4b s8 L3: associated consts of another unit's interface (builtin scalar types, ic_* record).
FOREIGN_CONSTS_FILES = {
    "lib.cx": """module lib;

pub interface Sized {
    const N: u32;
    const W: u64;
}
""",
    "main.cx": """module main;

import lib;

pub struct A impl lib::Sized {
    x: u32;
}

const A.N: u32 = 1;

pub struct B impl lib::Sized {
    x: u32;
}

const B.N: u64 = 2;

const B.W: u64 = 3;

pub struct D impl lib::Sized {
    x: u32;
}

const D.N: u32 = 4;

const D.W: u64 = 5;

const D.Z: u32 = 6;

pub fn main(): i32 {
    return 0;
}
""",
}

# P3.4b L3: bounded associated types: the bound resolves at the interface (E0102 / E0101), each definition meets it in the late checks (E0414; concrete, foreign, template instance).
ASSOC_BOUND_FILES = {
    "lib.cx": """module lib;

pub interface Tag {
    fn tag(self: &Self): u32;
}

pub interface Far {
    type Item: Tag;
}

pub struct T1 impl Tag {
    x: u32;
}

pub fn T1.tag(self: &T1): u32 {
    return 1;
}""",
    "main.cx": """module main;

import lib;

pub interface Device {
    fn id(self: &Self): u32;
}

pub interface Rhi {
    type Dev: Device;
    fn device(self: &Self): u32;
}

pub interface Odd {
    type Raw: Nope;
}

pub interface Dup {
    type Raw: Device + Device;
}

pub struct Gpu impl Device {
    n: u32;
}

pub fn Gpu.id(self: &Gpu): u32 {
    return self.n;
}

pub struct Vk impl Rhi {
    k: u32;
}

type Vk.Dev = Gpu;

pub fn Vk.device(self: &Vk): u32 {
    return self.k;
}

pub struct Soft impl Rhi {
    k: u32;
}

type Soft.Dev = u32;

pub fn Soft.device(self: &Soft): u32 {
    return self.k;
}

u8 impl Rhi;

type u8.Dev = bool;

pub fn u8.device(self: &u8): u32 {
    return 1;
}

pub struct Wrap<T> {
    v: T;
}

pub struct Good<T> impl Device {
    v: T;
}

pub fn Good.id(self: &Self): u32 {
    return 7;
}

pub struct Box<T> impl Rhi {
    v: T;
}

type Box.Dev = Wrap<T>;

pub fn Box.device(self: &Self): u32 {
    return 2;
}

pub struct Fine<T> impl Rhi {
    v: T;
}

type Fine.Dev = Good<T>;

pub fn Fine.device(self: &Self): u32 {
    return 3;
}

pub struct Bare<T> impl Rhi {
    v: T;
}

type Bare.Dev = T;

pub fn Bare.device(self: &Self): u32 {
    return 4;
}

pub struct F1 impl lib::Far {
    x: u32;
}

type F1.Item = lib::T1;

pub struct F2 impl lib::Far {
    x: u32;
}

type F2.Item = i64;

pub fn main(): i32 {
    return 0;
}""",
}

# P3.4b L3: a requirement's bare `Self.Name` the conformance lacks (its definition failed): requirement_matches' E0102 in signature_matches order (result, then parameters up to the first mismatch).
ASSOC_SELF_FILES = {
    "main.cx": """module main;

pub interface Src {
    type Item;
    fn get(self: &Self): Self.Item;
}

pub interface Sink {
    type Item;
    fn put(self: &Self, v: Self.Item): u32;
}

pub interface Pair {
    type Item;
    fn two(self: &Self, a: u32, b: Self.Item): u32;
}

pub interface Wrapped {
    type Item;
    fn many(self: &Self): Self.Item[2];
}

pub struct A impl Src {
    x: u32;
}

type A.Item = Nope;

pub fn A.get(self: &A): u32 {
    return self.x;
}

pub struct B impl Sink {
    x: u32;
}

type B.Item = Nope;

pub fn B.put(self: &B, v: u32): u32 {
    return v;
}

pub struct C impl Pair {
    x: u32;
}

type C.Item = Nope;

pub fn C.two(self: &C, a: i64, b: u32): u32 {
    return b;
}

pub struct D impl Pair {
    x: u32;
}

type D.Item = Nope;

pub fn D.two(self: &D, a: u32, b: u32): u32 {
    return b;
}

pub struct E {
    x: u32;
}

E impl Src;

pub fn E.get(self: &E): u32 {
    return self.x;
}

pub fn main(): i32 {
    return 0;
}
""",
}

# P3.4b L3: unused qualified members of one owner + interface sort by their arguments' display text (the C++ map key), then the method.
QUALIFIED_ORDER_FILES = {
    "lib.cx": """module lib;

pub struct Far<T> {
    x: T;
}

pub interface Show {
    fn show(self: &Self): i32;
}
""",
    "main.cx": """module main;

import lib;

pub interface Show {
    fn show(self: &Self): i32;
}

pub interface Into<T> {
    fn into(self: &Self): T;
}

pub struct A impl Show {
    x: i32;
}

pub fn A.show(self: &Self): i32 {
    return 0;
}

pub fn A.Into<u8>.into(self: &Self): u8 {
    return 0;
}

pub fn A.Into<i64>.into(self: &Self): i64 {
    return 0;
}

pub fn A.Into<bool>.into(self: &Self): bool {
    return true;
}

pub fn A.Into<i32>.into(self: &Self): i32 {
    return 0;
}

pub struct H<T> impl Show {
    x: T;
}

pub fn H.Show.show(self: &Self): i32 {
    return 0;
}

pub fn main(): i32 {
    return 0;
}
""",
}

# P3.4b (D-P3.55): a target-gated conformance; the inactive declaration's list conformances go with it (select_target renumbers owners)
TARGET_CONFORM_FILES = {
    "main.cx": """module main;

interface Named {
    fn name(self: &Self): i32;
}

interface Sized2 {
    fn size(self: &Self): i32;
}

@target::os("windows") struct P impl Named { x: i32; }
@target::os("linux") struct P impl Sized2 { y: i64; }

fn P.name(self: &P): i32 {
    return 1;
}

@target::os("windows") i32 impl Named;

fn i32.name(self: &i32): i32 {
    return 2;
}

@target::os("windows") struct R impl Sized2 { x: i32; }

fn main(): i32 {
    let p = P { x: 1 };
    return p.name();
}""",
}

# P3.4b (D-P3.56): D-B8 reads_through_shared_self: &T meets a receiver-only bound when T does
REF_BOUND_FILES = {
    "main.cx": """module main;

interface Named {
    fn name(self: &Self, extra: i32): i32;
}

interface Built {
    fn build(self: &Self): Self;
}

struct P impl Named, Built { x: i32; }

fn P.name(self: &P, extra: i32): i32 {
    return self.x + extra;
}

fn P.build(self: &P): P {
    return P { x: self.x };
}

struct Q { x: i32; }

struct Show<ref T: Named> { x: i32; }

struct Make<ref T: Built> { x: i32; }

fn ok_ref(s: &Show<&P>): i32 {
    return 1;
}

fn bad_ref(s: &Show<&Q>): i32 {
    return 2;
}

fn bad_built(s: &Make<&P>): i32 {
    return 3;
}

fn main(): i32 {
    return 0;
}""",
}

# P3.4b (D-P3.57): a foreign interface's non-scalar associated const type resolves in its home unit
FOREIGN_CONST_TYPES_FILES = {
    "geo.cx": """module geo;

pub enum Unit { Meter, Foot }

pub interface Labeled {
    const LABEL: i64;
    const UNIT: Unit;
    fn id(self: &Self): i32;
}""",
    "main.cx": """module main;

import geo;

struct A impl geo::Labeled { x: i32; }

const A.LABEL: i64 = 1;
const A.UNIT: geo::Unit = geo::Unit.Meter;

fn A.id(self: &A): i32 {
    return 1;
}

struct B impl geo::Labeled { x: i32; }

const B.LABEL: i64 = 2;
const B.UNIT: i32 = 3;

fn B.id(self: &B): i32 {
    return 2;
}

struct C impl geo::Labeled { x: i32; }

const C.LABEL: i64 = 3;

fn C.id(self: &C): i32 {
    return 3;
}

fn main(): i32 {
    return 0;
}""",
}

# P3.4b (D-P3.58): a bound's omitted concrete interface default resolves in the interface's unit
BOUND_DEFAULT_FILES = {
    "main.cx": """module main;

interface Conv<T = i64> {
    fn conv(self: &Self, t: T): i32;
}

struct A impl Conv { x: i32; }

fn A.conv(self: &A, t: i64): i32 {
    return 1;
}

struct B impl Conv<i32> { x: i32; }

fn B.conv(self: &B, t: i32): i32 {
    return 2;
}

struct Need<T: Conv> { x: i32; }

fn ok_default(n: &Need<A>): i32 {
    return 1;
}

fn bad_default(n: &Need<B>): i32 {
    return 2;
}

fn main(): i32 {
    return 0;
}""",
}

# P3.4b (D-P3.59): a conditional conformance holds for the instances whose args meet its head's bounds
CONDITIONAL_REQUEST_FILES = {
    "main.cx": """module main;

interface Show {
    fn show(self: &Self): i32;
}

struct Box<T> { x: i32; }

Box<T: Show> impl Show;

fn Box.show(self: &Self): i32 {
    return 1;
}

struct Yes impl Show { x: i32; }

fn Yes.show(self: &Self): i32 {
    return 2;
}

struct No { x: i32; }

struct Need<T: Show> { x: i32; }

fn good(n: &Need<Box<Yes>>): i32 {
    return 1;
}

fn bad(n: &Need<Box<No>>): i32 {
    return 2;
}

fn main(): i32 {
    return 0;
}""",
}

# P3.4b (D-P3.140): `ReloadSafe` is a marker bound (a parameter arg meets it by declaring it)
TUPLE_BOUND_FILES = {
    "main.cx": """module main;

interface Pick<A> {
    fn pick(self: &Self, a: A): i32;
}

struct G<T: Pick<i32>> { x: i32; }

fn f(a: &G<(i32, u8)>): i32 {
    return 0;
}

fn main(): i32 {
    return 0;
}""",
}

BUILTIN_OUTPUT_FILES = {
    "main.cx": """module main;
import std::ops;

struct N<T: ops::Neg> { x: i32; }

struct M<T: ops::Mul + ops::Add> { x: i32; }

struct B<T: ops::BitAnd> { x: i32; }

fn f(a: &N<i32>, b: &N<f64>, c: &M<u16>, d: &M<f32>): i32 {
    return 0;
}

fn g(a: &B<u8>): i32 {
    return 0;
}

fn h(a: &B<f32>): i32 {
    return 0;
}

fn main(): i32 {
    return 0;
}""",
}

# P3.4b (D-P3.146): a conformance-declared Output other than the argument is E0420 at the
# request (program.associated_types: the with-args key first, the argument's own, the template's)
CONFORM_OUTPUT_FILES = {
    "main.cx": """module main;
import std::ops;

struct W { x: f32; }

struct V impl ops::Mul<f32>, ops::Neg { x: f32; }

type V.ops::Mul<f32>.Output = W;

type V.ops::Neg.Output = W;

fn V.ops::Mul<f32>.mul(self: V, rhs: f32): W {
    return W { x: self.x * rhs };
}

fn V.neg(self: V): W {
    return W { x: -self.x };
}

struct S impl ops::Neg { x: f32; }

type S.Output = S;

fn S.neg(self: S): S {
    return S { x: -self.x };
}

struct G<T> impl ops::Neg { x: f32; }

type G.Output = W;

fn G.neg(self: G<T>): W {
    return W { x: -self.x };
}

struct Y impl ops::Mul, ops::Mul<f32> { x: f32; }

type Y.ops::Mul.Output = Y;

type Y.ops::Mul<f32>.Output = W;

fn Y.ops::Mul.mul(self: Y, rhs: Y): Y {
    return Y { x: self.x * rhs.x };
}

fn Y.ops::Mul<f32>.mul(self: Y, rhs: f32): W {
    return W { x: self.x * rhs };
}

struct P<T: ops::Mul> { x: i32; }

fn k(a: &P<Y>, b: &M<Y>): i32 {
    return 0;
}

struct N<T: ops::Neg> { x: i32; }

struct M<T: ops::Mul<f32>> { x: i32; }

fn f(a: &N<V>): i32 {
    return 0;
}

fn g(a: &M<V>, b: &N<S>): i32 {
    return 0;
}

fn h(a: &N<G<i32>>, b: &M<f32>): i32 {
    return 0;
}

fn main(): i32 {
    return 0;
}""",
}

# D-P3.149: signatures run once every unit's fields resolved (checker.cpp signatures()), so a
# later unit's poisoned struct / template poisons an earlier unit's signature that names it.
LATER_POISON_FILES = {
    "main.cx": """module main;
import util;

struct A { x: i32; }

ref struct Rf { s: &i32; }

fn f(a: &util::Bad): i32 {
    return 0;
}

fn g(a: &util::Bx<A>): i32 {
    return 0;
}

fn h(a: &util::Rx<Rf>): i32 {
    return 0;
}

fn main(): i32 {
    return 0;
}""",
    "util.cx": """module util;

pub interface Show {
    fn show(self: &Self): i32;
}

pub struct Bad { x: Nope; }

pub struct Bx<T: Show> { x: Nope; y: T; }

pub struct Rx<ref T: Show> { x: T[2]; }
""",
}

# D-P3.152: a missing Self.Name inside a compound requirement part (requirement_matches' walk).
COMPOUND_SELF_FILES = {
    "main.cx": """module main;

interface Box {
    type Item;
    fn get(self: &Self): Self.Item?;
}

interface Pair {
    type Item;
    fn two(self: &Self, a: i32, b: (i32, Self.Item)): i32;
}

interface Wrong {
    type Item;
    fn bad(self: &Self): Self.Item*;
}

struct A impl Box { x: i32; }
type A.Item = Nope;

fn A.get(self: &A): i32? {
    return null;
}

struct B impl Pair { x: i32; }
type B.Item = Nope;

fn B.two(self: &B, a: i32, b: (i32, i32)): i32 {
    return 0;
}

struct W impl Wrong { x: i32; }
type W.Item = Nope;

fn W.bad(self: &W): i32? {
    return null;
}

fn main(): i32 {
    return 0;
}""",
}

# D-P3.148: missing_bound_hint on an enum instance (the text after the instance name's last '.').
ENUM_HINT_FILES = {
    "main.cx": """module main;

interface Show {
    fn show(self: &Self): i32;
}

enum Opt<T> {
    some { v: T },
    none,
}

struct A { x: i32; }

struct N<T: Show> { x: i32; }

fn f(a: &N<Opt<i32>>): i32 {
    return 0;
}

fn g(a: &N<Opt<A>>): i32 {
    return 0;
}

fn main(): i32 {
    return 0;
}""",
}

# D-P3.147: Plain / marker bounds over named structs and enums (fields, padding, destructor, union, opt-in, borrows).
PLAIN_NOMINAL_FILES = {
    "main.cx": """module main;

struct P<T: Plain> { x: i32; }

struct S<T: Share> { x: i32; }

struct X<T: Transfer> { x: i32; }

struct R<T: ReloadSafe> { x: i32; }

struct A { x: u32; y: u32; }

struct B { a: u8; b: u32; }

struct Tr { a: u32; b: u8; }

struct Bf { a: bool; }

struct D { x: u32; }

drop fn D(self: &mut D) {
}

enum E {
    a,
    b,
}

c union U {
    a: u32;
    b: f32;
}

struct Nn { a: A; b: B; }

struct Ar { a: u16[3]; b: u16; }

struct Q { p: u8*; }

/// Owned exclusively; the pointer is never aliased.
struct Q2 impl unsafe Share { p: u8*; }

struct Qn { q: Q; }

ref struct Rf { s: &i32; }

struct Hold { n: u32; f: f64; }

fn p1(a: &P<A>, b: &P<Ar>, c: &P<Hold>): i32 {
    return 0;
}

fn p2(a: &P<B>): i32 {
    return 0;
}

fn p3(a: &P<Tr>): i32 {
    return 0;
}

fn p4(a: &P<Bf>): i32 {
    return 0;
}

fn p5(a: &P<D>): i32 {
    return 0;
}

fn p6(a: &P<E>): i32 {
    return 0;
}

fn p7(a: &P<U>): i32 {
    return 0;
}

fn p8(a: &P<Nn>): i32 {
    return 0;
}

fn s1(a: &S<A>, b: &S<Q2>, c: &X<Hold>): i32 {
    return 0;
}

fn s2(a: &S<Q>): i32 {
    return 0;
}

fn s3(a: &X<Qn>): i32 {
    return 0;
}

fn r1(a: &R<A>): i32 {
    return 0;
}

struct R2<ref T: ReloadSafe> { x: i32; }

fn r2(a: &R2<Rf>): i32 {
    return 0;
}

fn main(): i32 {
    return 0;
}""",
}

MARKER_ARG_FILES = {
    "main.cx": """module main;

interface Show {
    fn show(self: &Self): i32;
}

struct P<T: Plain> { x: i32; }

struct S<T: Share> { x: i32; }

struct X<T: Transfer> { x: i32; }

struct R<T: ReloadSafe> { x: i32; }

fn p1(a: &P<u32>, b: &P<f64>, c: &P<u8[4]>): i32 {
    return 0;
}

fn p2(a: &P<bool>): i32 {
    return 0;
}

fn p3(a: &P<char[2]>): i32 {
    return 0;
}

fn p4(a: &P<i32*>): i32 {
    return 0;
}

fn p5(a: &P<i32?>): i32 {
    return 0;
}

fn s1(a: &S<u32>, b: &S<i32[3]>, c: &S<Result<u8, i64>>): i32 {
    return 0;
}

fn s2(a: &S<u8*>): i32 {
    return 0;
}

fn s3(a: &S<&dyn Show>): i32 {
    return 0;
}

fn x1(a: &X<(u8*)?>): i32 {
    return 0;
}

fn x2(a: &X<Result<u8, i8*>>): i32 {
    return 0;
}

fn r1(a: &R<u64>, b: &R<i16[2]>): i32 {
    return 0;
}

fn r2(a: &R<u16*>): i32 {
    return 0;
}

fn main(): i32 {
    return 0;
}""",
}

RELOAD_SAFE_FILES = {
    "main.cx": """module main;

interface Show {
    fn show(self: &Self): i32;
}

struct Slot<T: ReloadSafe> { x: i32; }

struct Twice<T: ReloadSafe + ReloadSafe> { x: i32; }

struct Box<T> { x: i32; }

Box<T: ReloadSafe> impl Show;

fn Box.show(self: &Self): i32 {
    return 1;
}

fn keep<U: ReloadSafe>(s: &Slot<U>): i32 {
    return 1;
}

fn loose<U>(s: &Slot<U>): i32 {
    return 2;
}

fn main(): i32 {
    return 0;
}""",
}

# P3.4b (D-P3.141): a C fn pointer part by value: c struct / c union (c_record), a distinct /
# c enum over an integer of at most 64 bits (c_distinct_value), a native record is E0609
C_FN_RECORD_FILES = {
    "main.cx": """module main;

c struct Point {
    x: i32;
    y: f32;
}

c union Word {
    whole: u32;
    bytes: u8[4];
}

c enum Mode: i32 {
    A = 0,
}

distinct Handle: u64;

distinct Ratio: f64;

struct Native {
    a: i32;
}

enum Pick {
    One,
}

type OnPoint = extern C fn(Point): Word;

type OnMode = extern C fn(Mode, Handle): Mode;

type Later = extern C fn(Tail): i32;

struct CallA {
    a: extern C fn(Native);
}

struct CallB {
    b: extern C fn(): Pick;
}

struct CallC {
    c: extern C fn(Ratio);
}

distinct Tail: c_int;

fn main(): i32 {
    return 0;
}""",
}

# P3.4b (D-P3.142): an export C signature naming a later unit's c struct of written scalars
LATER_RECORD_FILES = {
    "main.cx": """module main;
import lib;

struct Native {
    a: i32;
}

export C fn make(): lib::Rec {
    return lib::Rec { a: 1, b: 2 };
}

export C fn take(r: lib::Rec): u32 {
    return r.a;
}

export C fn bad(n: Native): u32 {
    return 0;
}

fn main(): i32 {
    return 0;
}""",
    "lib.cx": """module lib;

pub c struct Rec {
    pub a: u32;
    pub b: u64;
}
""",
}

LATE_FILES = {
    "main.cx": """module main;
import lib;
import other;

pub interface Sized {
    const N: u32;
}

pub struct A impl Sized {
    x: u32;
}

const A.N: u32 = 1;
const A.M: u32 = 2;

pub struct B {
    x: u32;
}

const B.K: u32 = 3;

extern C fn twin(a: i32): i32;
extern C fn free_it(p: u8*);

fn main(): i32 {
    return 0;
}
""",
    "lib.cx": """module lib;

extern C fn twin(a: i64): i32;
extern C fn free_it(p: void*?);
""",
    "other.cx": """module other;

extern C fn twin(a: i32): i32;
extern C fn free_it(p: u8*, n: usize);
""",
}

QUALIFIED_LIST_FILES = {
    "main.cx": """module main;

pub interface Show {
    fn show(self: &Self): i32;
}

pub interface Into<T> {
    fn into(self: &Self): T;
}

pub struct A impl Into<i32>, Into<i64> {
    x: i32;
}

pub fn A.Into<i32>.into(self: &Self): i32 {
    return self.x;
}

pub fn A.Into<i64>.into(self: &Self): i64 {
    return 0;
}

pub struct B impl Show, Into<i32> {
    x: i32;
}

pub fn B.Show.show(self: &Self): i64 {
    return 0;
}

pub fn B.Into<i32>.into(self: &Self): i32 {
    return 0;
}

pub fn B.Into<u8>.into(self: &Self): u8 {
    return 0;
}

pub struct H<T> impl Show {
    x: T;
}

pub fn H.Show.show(self: &Self): i32 {
    return 0;
}

fn main(): i32 {
    return 0;
}
""",
}


# P3.4a carry (c) c2: scalar bodies (literals, numerics, operators, casts, let, assign, if, while,
# for, ranges): one clean body + one failing body per ported diagnostic.
BODY_FILES = {
    "main.cx": """module main;

fn clean(a: i32, b: i64, mut_flag: bool): i64 {
    let c: i32 = a + 1;
    var d = b;
    d += c as i64;
    d <<= 2;
    let e: u8 = 0xff;
    let f = 'x';
    let g = b'y';
    let h = 1.5;
    let k: f32 = 2;
    let m = -128 as i8;
    let n: u16 = e;
    let p = !mut_flag && (a < 3 || f == 'y');
    let q = ~e;
    let r = 1_000 * 3 / 7 % 5 - 2;
    let s = 3 +% 4;
    if (p) {
        d -= 1;
    } else if (g == 0) {
        d = 0;
    }
    outer: while (true) {
        inner: for (var i = 0; i < 3; i += 1) {
            if (i == 2) {
                break outer;
            }
            continue inner;
        }
    }
    for (j in 0..a) {
        d += j as i64;
    }
    for (j in 1..=4) {
        d += 1;
    }
    while (d > 100) {
        d = d >> 1;
        if (d == 7) {
            break;
        }
    }
    let t = h * 2.0 + 0.5;
    let u = k < 1.0;
    let w = r + s + (q as i32) + (m as i32) + (n as i32);
    if (u || t > 0.0) {
        return d + w as i64;
    }
    return d;
}

fn forever(): i32 {
    while (true) {
    }
}

fn sep() {
    let a = 1__0;
}

fn digit() {
    let a = 0b102;
}

fn empty_hex() {
    let a = 0x;
}

fn wide() {
    let a: u8 = 256;
}

fn fold_div() {
    let a = 1 / 0;
}

fn fold_add() {
    let a: i8 = 100 + 100;
}

fn fold_shift() {
    let a = 1 << 40;
}

fn cast_range() {
    let a = 300 as u8;
}

fn coerce(a: i64) {
    let b: i32 = a;
}

fn coerce_bool(a: bool) {
    let b: i32 = a;
}

fn as_char(a: u32) {
    let c = a as char;
}

fn char_float(c: char) {
    let f = c as f64;
}

fn as_bool(a: i32) {
    let b = a as bool;
}

fn not_int(a: i32) {
    let b = !a;
}

fn neg_bool(a: bool) {
    let b = -a;
}

fn tilde_float(a: f64) {
    let b = ~a;
}

fn wrap_float(a: f64) {
    let b = a +% 1.0;
}

fn shift_float(a: i32, b: f64) {
    let c = a << b;
}

fn logic_int(a: i32) {
    let b = a && a;
}

fn char_add(c: char) {
    let d = c + c;
}

fn bool_add(a: bool) {
    let b = a + a;
}

fn float_mod(a: f64) {
    let b = a % 2.0;
}

fn dup(a: i32) {
    let a = 1;
}

fn immutable(a: i32) {
    a = 2;
}

fn loose() {
    break;
}

fn no_return(a: i32): i32 {
    if (a > 0) {
        return 1;
    }
}

fn return_value(): i32 {
    return;
}

fn no_label() {
    while (true) {
        break missing;
    }
}

fn shadow() {
    outer: while (true) {
        outer: while (true) {
            break outer;
        }
    }
}

fn unused() {
    spare: while (true) {
        break;
    }
}

fn range_float(a: f64) {
    for (j in 0.0..a) {
    }
}

fn main(): i32 {
    return 0;
}
""",
}

# c3 (D-P3.73) sample, its own project: BODY_FILES sits one diagnostic under the error cap.
BODY_SIG_FILES = {
    "main.cx": """module main;

struct Point {
    x: i32;
    y: i32;
}

fn Point.keep(self: &Point, n: i32): i32 {
    let s = self;
    var t = s;
    t = self;
    return n + 1;
}

fn pick(a: u8*, b: u8*, first: bool): u8* {
    var r = a;
    if (first) {
        r = b;
    }
    return r;
}

fn spin(): never {
    while (true) {
    }
}

fn halt(): never {
    let a = 1;
}

fn early(): never {
    return;
}

fn place(a: i32) {
    a + 1 = 2;
}

fn twice(n: i32): i32 {
    return n * 2;
}

fn quit(): never {
    while (true) {
    }
}

fn calls(a: i32): i64 {
    let x = twice(a) + 1;
    let y: i64 = twice(x);
    return y;
}

fn ends(): never {
    quit();
}

fn arity(): i32 {
    return twice(1, 2);
}

fn wrong_arg(): i32 {
    return twice(true);
}

struct Pair {
    a: Point;
    n: i64;
}

fn fields(p: &mut Pair, q: Pair): i64 {
    p.a.x = q.a.y + 1;
    p.n += q.n;
    return p.n;
}

fn no_field(p: Point): i32 {
    return p.z;
}

fn scalar_field(n: i32): i32 {
    return n.x;
}

fn frozen(p: &Point) {
    p.x = 1;
}

fn borrows(p: Point, q: &mut Pair): i64 {
    let r = &p;
    let a = *r;
    let m = &mut q.a;
    *m = a;
    let b = &mut q.n;
    *b += 1;
    return *b;
}

fn exclusive(n: i32) {
    let r = &mut n;
}

fn not_ref(n: i32): i32 {
    return *n;
}

fn thru(p: & &mut i32) {
    **p = 1;
}

unsafe fn danger(): i32 {
    return 1;
}

fn call_danger(): i32 {
    return danger();
}

fn guarded(): i32 {
    unsafe {
        return danger();
    }
}

fn raw(p: i32*): i32 {
    return *p;
}

fn ufcs(p: Point): i32 {
    return Point.keep(&p, 1);
}

fn main(): i32 {
    return 0;
}
""",
}

BODY_WANT = [
    "numeric separators must occur between digits", "invalid digit in integer literal",
    "integer literal requires digits", "integer literal is outside the range of u8",
    "invalid constant arithmetic: '/' for i32", "invalid constant arithmetic: '+' for i8",
    "invalid constant arithmetic: '<<' for i32", "constant checked cast is out of range",
    "expected i32, found i64; use an explicit checked 'as' conversion", "expected i32, found bool",
    "'as char' is not a conversion", "a char converts only to integer types with 'as'",
    "'as' requires numeric types", "expected bool, found i32",
    "numeric unary operator requires a number", "bitwise complement requires an integer",
    "wrapping operator requires integers", "shift count must be an integer",
    "char has no arithmetic; convert with 'as u32' (D534)", "operator requires numeric operands",
    "operator requires integers", "duplicate name in the same block: 'a'",
    "cannot assign through an immutable place", "break/continue requires an enclosing loop",
    "non-void function must return on every path", "return requires a i32 value",
    "no enclosing loop is labeled 'missing'", "label 'outer' shadows the label of an enclosing loop",
    "label 'spare' is never used", "a range `for` needs integer bounds, found f64",
]

BODY_SIG_WANT = [
    "a `never` function can reach the end of its body", "a `never` function cannot return",
    # D-P3.75: plain calls of this unit's fns.
    "wrong argument count for 'twice'", "expected i32, found bool",
    # D-P3.76: field paths on locals.
    "unknown field 'z' on main.Point", "type 'i32' has no fields",
    "cannot assign through an immutable place",
    # D-P3.77: borrows, dereferences, unsafe calls.
    "an exclusive borrow requires a mutable place", "dereferencing requires a safe reference",
    "call to unsafe function 'danger' requires an `unsafe { }` block",
    "dereferencing a raw pointer requires an `unsafe { }` block",
]


# c3 rest sample (D-P3.79..), its own project (BODY_SIG_FILES nears the error cap too).
BODY_CALL_FILES = {
    "main.cx": """module main;

struct Point {
    x: i32;
    y: i32;
}

fn Point.get(self: &Point, n: i32): i32 {
    return self.x + n;
}

fn Point.set(self: &mut Point, n: i32) {
    self.x = n;
}

fn Point.val(self: Point): i32 {
    return self.y;
}

fn Point.make(n: i32): Point {
    return Point.make(n);
}

unsafe fn Point.risky(self: &Point): i32 {
    return 1;
}

struct Pair {
    a: Point;
    n: i64;
}

fn by_ref(p: Point, r: &Point): i32 {
    return p.get(1) + r.get(2);
}

fn reborrow(p: &mut Point): i32 {
    p.set(3);
    return p.get(4);
}

fn by_value(p: Point, r: &Point): i32 {
    return p.val() + r.val();
}

fn nested(q: &mut Pair): i32 {
    q.a.set(1);
    return q.a.get(2);
}

fn lengths(xs: Slice<u8>, ys: u8[4], zs: &SliceMut<i32>): bool {
    return xs.len() + ys.len() == 0 || zs.len() == 0;
}

fn shared_self(p: &Point) {
    p.set(1);
}

fn frozen_self(p: Point) {
    p.set(1);
}

fn method_arity(p: Point): i32 {
    return p.get();
}

fn static_method(p: Point): Point {
    return p.make(1);
}

fn unsafe_method(p: Point): i32 {
    return p.risky();
}

fn len_arity(xs: Slice<u8>): usize {
    return xs.len(1);
}

fn method_arg(p: Point): i32 {
    return p.get(true);
}

struct Conf {
    w: u8 = 3;
    on: bool = true;
    n: i64;
}

struct Line {
    a: Point;
    b: Point;
}

fn make_point(x: i32): Point {
    return Point { x: x, y: 2 };
}

fn defaults(): Conf {
    return Conf { n: 1 };
}

fn rest(): Conf {
    return Conf { n: 1, .. };
}

fn lines(): i32 {
    let l = Line { a: Point { x: 1, y: 2 }, b: make_point(3) };
    return l.a.x + l.b.y;
}

fn unnamed(): Point {
    return { x: 1, y: 2 };
}

fn take(p: Point): i32 {
    return p.x;
}

fn literal_arg(): i32 {
    return take(Point { y: 5, x: 4 });
}

fn unknown_field(): Point {
    return Point { x: 1, z: 2 };
}

fn duplicate_field(): Point {
    return Point { x: 1, x: 2 };
}

fn missing_field(): Point {
    return Point { x: 1 };
}

fn missing_rest(): Conf {
    return Conf { w: 1, .. };
}

fn field_type(): Point {
    return Point { x: 1, y: 2 as i64 };
}

fn no_expected(): i32 {
    let p = { x: 1, y: 2 };
    return 0;
}

fn scalar_expected(): i32 {
    return { x: 1 };
}

struct Box {
    xs: i32[4];
}

fn pass(xs: i32[4]): i32[4] {
    return xs;
}

fn read(xs: i32[4], i: usize): i32 {
    return xs[i] + xs[0];
}

fn view(xs: Slice<u8>): u8 {
    return xs[1];
}

fn view_mut(xs: SliceMut<i32>) {
    xs[0] = 5;
}

fn view_shared(xs: Slice<i32>) {
    xs[0] = 5;
}

fn frozen(xs: i32[4]) {
    xs[0] = 1;
}

fn array_refs(r: &i32[4], m: &mut i32[4]): i32 {
    m[0] = r[1];
    return r[0];
}

fn box_field(b: &Box): i32 {
    return b.xs[3];
}

fn grid(g: i32[2][3]): i32 {
    return g[1][2];
}

fn temp(xs: i32[4]): i32 {
    return pass(xs)[1];
}

fn out_of_bounds(xs: i32[4]): i32 {
    return xs[4];
}

fn bad_index(xs: i32[4]): i32 {
    return xs[true];
}

fn scalar_base(x: i32): i32 {
    return x[0];
}

fn borrow_elem(xs: i32[4]): &i32 {
    return &xs[0];
}

fn widen(xs: u8[4]): u32 {
    return xs[0] + 1;
}

fn main(): i32 {
    return 0;
}
""",
}

BODY_CALL_WANT = [
    # D-P3.79: method calls + receivers.
    "a shared receiver cannot provide exclusive access",
    "exclusive receiver borrow requires a mutable place", "wrong argument count for 'get'",
    "a factory/static method requires a type-qualified call",
    "call to unsafe function 'risky' requires an `unsafe { }` block",
    "len() takes no arguments", "expected i32, found bool",
    # D-P3.81: struct literals + field defaults.
    "unknown field 'z' on main.Point", "duplicate initializer field 'x'",
    "missing required initializer field 'y'",
    "missing required initializer field 'n' (`..` fills only fields with a default)",
    "expected i32, found i64; use an explicit checked 'as' conversion",
    "unnamed initializer requires an expected nominal struct type",
    "initializer requires a nominal struct type",
    # D-P3.82: array / view indexing.
    "cannot assign through an immutable place", "constant index is out of bounds for i32[2]",
    "constant index is out of bounds for i32[4]", "expected usize, found bool",
    "type 'i32' is not an array or slice",
]
BODY_CALL_BODIES = 47
BODY_CALL_FAILED = 20
BODY_CALL_LINES = [
    'e 4 "get" ', 'e 13 "&" ', 'e 13 "&mut" ', 'e 27 "len" ', 'e 4 "val" ',
    'e 8 "Point" ', 'e 8 "" ', 'e 3 "$default$Conf$w" ', 'e 3 "$default$Conf$on" ',
    'e 26 "" ', 'e 17 "" ',
]
# c3 rest, later slices (D-P3.83..): its own project, BODY_CALL sits near the diagnostic cap.
BODY_MORE_FILES = {
    "main.cx": """module main;

struct Point {
    x: i32;
    y: i32;
}

fn Point.get(self: &Point, n: i32): i32 {
    return self.x + n;
}

fn Point.set(self: &mut Point, n: i32) {
    self.x = n;
}

fn Point.val(self: Point): i32 {
    return self.y;
}

fn Point.moved(self: Point, d: i32): Point {
    return Point { x: self.x + d, y: self.y };
}

fn origin(): Point {
    return Point { x: 0, y: 0 };
}

fn pass(xs: i32[4]): i32[4] {
    return xs;
}

fn chain(p: Point): i32 {
    return p.moved(1).moved(2).get(3);
}

fn on_call(): i32 {
    return origin().get(1) + origin().val();
}

fn on_index(ps: Slice<Point>): i32 {
    return ps[0].get(1);
}

fn on_index_mut(ps: SliceMut<Point>) {
    ps[0].set(1);
}

fn temp_len(xs: i32[4]): usize {
    return pass(xs).len();
}

fn literal_recv(): i32 {
    return Point { x: 1, y: 2 }.get(0);
}

fn temp_mut() {
    origin().set(1);
}

fn bad_arity(): i32 {
    return origin().get();
}

struct Box {
    xs: i32[4];
}

fn arr(): i32[4] {
    return [1, 2, 3, 4];
}

fn rep(): u8[3] {
    return [7; 3];
}

fn boxed(): Box {
    return Box { xs: [0; 4] };
}

fn nested(): i32[2][2] {
    return [[1, 2], [3, 4]];
}

fn take(xs: i64[2]): i64 {
    return xs[0];
}

fn arg(): i64 {
    return take([5, 6]);
}

fn empty(): i32[0] {
    return [];
}

fn short(): i32[4] {
    return [1, 2];
}

fn short_rep(): i32[4] {
    return [0; 3];
}

fn no_expected(): i32 {
    let a = [1, 2];
    return 0;
}

fn no_expected_rep(): i32 {
    let a = [1; 2];
    return 0;
}

fn bad_elem(): bool[2] {
    return [true, 3];
}

fn scalar_expected(): i32 {
    return [1];
}

fn local_write(): i32 {
    var a: i32[4] = [0; 4];
    a[2] = 7;
    a[1] += 1;
    return a[2];
}

fn typed(): i32 {
    let p: Point = Point { x: 1, y: 2 };
    let q: Point = { x: 3, y: 4 };
    return p.x + q.y;
}

fn typed_refs(p: Point, xs: Slice<u8>): i32 {
    let r: &Point = &p;
    var m = p;
    let w: &mut Point = &mut m;
    w.x = 5;
    let s: Slice<u8> = xs;
    return r.y;
}

fn typed_grid(): i32 {
    let g: u8[2][3] = [[1, 2], [3, 4], [5, 6]];
    return g[2][1] as i32;
}

fn typed_wrong(): i32 {
    let a: i32[2] = [1, 2, 3];
    return 0;
}

fn main(): i32 {
    return 0;
}
""",
}
BODY_MORE_WANT = [
    # D-P3.83: method calls on expression receivers.
    "wrong argument count for 'get'",
    # D-P3.84: array literals + repeats; D-P3.85: typed bindings.
    "array literal has 2 elements; expected 4", "repeat literal has 3 elements; expected 4",
    "an array literal requires an expected fixed array type T[N]",
    "a repeat literal requires an expected fixed array type T[N]", "expected bool, found i32",
    "array literal has 3 elements; expected 2",
]
BODY_MORE_BODIES = 33
BODY_MORE_FAILED = 8
BODY_OPT_FILES = {
    "main.cx": """module main;

struct Point {
    x: i32;
    y: i32;
}

fn none(): i32? {
    return null;
}

fn some(x: i32): i32? {
    return x;
}

fn lit(): u8? {
    return 5;
}

fn pass(o: i32?): i32? {
    return o;
}

fn point(): Point? {
    return Point { x: 1, y: 2 };
}

fn unnamed(): Point? {
    return { x: 1, y: 2 };
}

fn local(): i32 {
    let a: i32? = null;
    let b: i32? = 3;
    var c: Point? = null;
    c = Point { x: 0, y: 0 };
    return 0;
}

fn call(): i32 {
    let a = pass(4);
    let b = pass(null);
    let c = pass(a);
    return 0;
}

fn bare(): i32 {
    let a = null;
    return 0;
}

fn wrong(): i32? {
    return true;
}

fn empty(): i32? {
    return;
}

fn widen(x: u8): i64? {
    return x;
}

fn moved(p: Point): Point {
    return move p;
}

fn moved_int(x: i32): i32 {
    let y = move x;
    return move 3;
}

fn find(n: i32): i32? {
    if (n > 0) {
        return n;
    }
    return null;
}

fn value(o: i32?): i32 {
    if let x = o {
        return x;
    }
    return 0;
}

fn both(o: i32?): i32 {
    if let x = o {
        return x;
    } else {
        return 1;
    }
}

fn chained(n: i32): i32 {
    if let x = find(n) {
        let y = x + 1;
        return y;
    } else if let z = find(n - 1) {
        return z;
    }
    return 0;
}

fn borrowed(o: &Point?): i32 {
    if let p = o {
        return p.x;
    }
    return 0;
}

fn borrowed_mut(o: &mut Point?) {
    if let p = o {
        p.x = 1;
    }
}

fn by_ref(o: Point?): i32 {
    if let p = &o {
        return p.y;
    }
    return 0;
}

fn not_optional(n: i32): i32 {
    if let x = n {
        return x;
    }
    return 0;
}

fn dup(o: i32?): i32 {
    if let x = o {
        let x = 2;
        return x;
    }
    return 0;
}

fn frozen(o: i32?) {
    if let x = o {
        x = 3;
    }
}

fn main(): i32 {
    return 0;
}
""",
}
BODY_OPT_WANT = [
    # D-P3.86: null, presence, optional returns, move.
    "null requires an expected optional type", "expected i32, found bool",
    "return requires a i32? value",
    # D-P3.87: if let.
    "if let requires an optional scrutinee", "duplicate name in the same block: 'x'",
    "cannot assign through an immutable place",
]
BODY_OPT_BODIES = 25
BODY_OPT_FAILED = 6
BODY_OPT_LINES = ['e 10 "null" ', 'e 11 "" ', 'e 15 "move" ', 's 5 "x" "i32"',
                  's 5 "p" "&(main.Point)"', 's 5 "p" "&mut (main.Point)"']
BODY_RESULT_FILES = {
    "main.cx": """module main;

import std::string::StringView;

fn take_text(s: StringView): i32 {
    return 0;
}

fn text(): i32 {
    let s = "abc";
    let e = "a\\nb\\"c\\\\";
    let n = take_text("hello");
    return n;
}

enum E {
    bad,
    worse,
}

enum Shape {
    dot,
    circle { r: i32 },
}

struct Point {
    x: i32;
    y: i32;
}

fn good(n: i32): i32 fails E {
    return ok(n);
}

fn fail_it(n: i32): i32 fails E {
    return err(E.bad);
}

fn unit_ok(): void fails E {
    return ok();
}

fn point(): Point fails E {
    return ok(Point { x: 1, y: 2 });
}

fn passthrough(n: i32): i32 fails E {
    return good(n);
}

fn tried(n: i32): i32 fails E {
    let a = try good(n);
    let b = try good(a + 1);
    return ok(a + b);
}

fn tried_stmt(): void fails E {
    try unit_ok();
    return ok();
}

fn tried_ok(n: i32): i32 fails E {
    let a = try ok(n);
    return ok(a);
}

fn plain(): i32 {
    let a = try good(1);
    return a;
}

fn no_context(): i32 {
    let a = ok(3);
    return 0;
}

fn count(): i32 fails E {
    return ok();
}

fn local_result(n: i32): i32 fails E {
    let r = good(n);
    return r;
}

fn ctx(): E {
    return .worse;
}

fn named(): E {
    let e = E.bad;
    let f: E = .bad;
    let g: E = E.worse;
    return e;
}

fn optional(): E? {
    return .bad;
}

fn optional_named(): E? {
    return E.worse;
}

fn missing(): Shape {
    return Shape.circle;
}

fn unknown(): E {
    return E.nope;
}

fn no_ctx(): i32 {
    let a = .bad;
    return 0;
}

fn lits(): i32 fails E {
    let a = try ok(5);
    let b: u8 = try ok(3);
    return ok(7);
}

fn opt_result(): i32? fails E {
    return ok(null);
}

fn pt(): Point fails E {
    return ok({ x: 1, y: 2 });
}

fn main(): i32 {
    return 0;
}
""",
}
BODY_RESULT_WANT = [
    # D-P3.88: result constructors + try.
    "try requires an enclosing fallible function with the same error type",
    "ok/err constructors require an expected Result<T, E> type",
    "incorrect result constructor payload count",
    # D-P3.89: payloadless enum variants.
    "missing required enum payload field", "unknown enum variant 'nope'",
    "a contextual enum variant requires an expected enum type",
]
BODY_RESULT_BODIES = 25
BODY_RESULT_FAILED = 6
BODY_RESULT_LINES = ['e 20 ".ok" ', 'e 20 ".err" ', 'e 22 "" ', 'e 20 "E.bad" ',
                     'e 20 ".worse" ', '"Result<void,main.E>"',
                     # D-P3.120: string literals are StringView.
                     'e 0 "a\\x0ab\\x22c\\x5c" ', 'e 0 "hello" ']
# c3 part 3 (D-P3.121): module-qualified calls `m::f(..)` into another unit's fn records.
BODY_MODULE_FILES = {
    "main.cx": """module main;
import util;

fn sum(): i32 {
    return util::add(1, 2);
}

fn self_path(): i32 {
    return main::sum() + 1;
}

fn by_struct(p: util::Point): i32 {
    return util::norm(p) + util::norm(util::origin());
}

fn guarded(): i32 {
    unsafe {
        return util::danger();
    }
}

fn stops(): i32 {
    util::quit();
}

fn arity(): i32 {
    return util::add(1);
}

fn missing(): i32 {
    return util::nope();
}

fn private(): i32 {
    return util::hidden();
}

fn unguarded(): i32 {
    return util::danger();
}

fn local_root(): i32 {
    let util = 1;
    return util::add(util, 2);
}

fn no_module(): i32 {
    return nomod::add(1, 2);
}

fn bad_arg(): i32 {
    return util::add(true, 2);
}

fn main(): i32 {
    return 0;
}
""",
    "util.cx": """module util;

pub struct Point {
    pub x: i32;
    pub y: i32;
}

pub fn add(a: i32, b: i32): i32 {
    return a + b;
}

pub fn norm(p: Point): i32 {
    return p.x + p.y;
}

pub fn origin(): Point {
    return Point { x: 0, y: 0 };
}

pub unsafe fn danger(): i32 {
    return 1;
}

pub fn quit(): never {
    while (true) {
    }
}

fn hidden(): i32 {
    return 2;
}
""",
}
BODY_MODULE_WANT = [
    "wrong argument count for 'util.add'", "unknown function 'util.nope'",
    "function 'util.hidden' is private to module util",
    "call to unsafe function 'util.danger' requires an `unsafe { }` block",
    "use '.' for value members; '::' qualifies modules",
    "unknown or unimported module path 'nomod'",
]
BODY_MODULE_BODIES = 13
BODY_MODULE_FAILED = 7
BODY_MODULE_LINES = ['e 4 "util.add" ', 'e 4 "main.sum" ', 'e 4 "util.norm" ',
                     'e 4 "util.origin" ', 'e 4 "util.quit" ']
# c3 part 3 (D-P3.122): members + methods of other units' structs and generic instances.
BODY_MEMBER_FILES = {
    "main.cx": """module main;
import util;

struct Local<T> {
    v: T;
}

fn read(p: util::Point): i32 {
    return p.x + p.y;
}

fn through(p: &util::Point): i32 {
    return p.x;
}

fn inner(l: Local<bool>): bool {
    return l.v;
}

fn pair(p: util::Pair<i64>): i64 {
    return p.a + p.b;
}

fn call(p: util::Point): i32 {
    return p.sum();
}

fn secret(p: util::Point): i32 {
    return p.hidden;
}

fn closed(): i32 {
    let i = util::make();
    return i.x;
}

fn unknown(p: util::Point): i32 {
    return p.z;
}

fn quiet(p: util::Point): i32 {
    return p.inner();
}

fn mismatch(p: util::Point): bool {
    return p.x;
}

fn main(): i32 {
    return 0;
}
""",
    "util.cx": """module util;

pub struct Point {
    pub x: i32;
    pub y: i32;
    hidden: i32;
}

pub struct Pair<T> {
    pub a: T;
    pub b: T;
}

struct Inner {
    x: i32;
}

pub fn Point.sum(self: &Point): i32 {
    return self.x + self.y;
}

fn Point.inner(self: &Point): i32 {
    return self.hidden;
}

pub fn make(): Inner {
    return Inner { x: 1 };
}
""",
}
BODY_MEMBER_WANT = [
    "field 'hidden' is private to module util", "unknown field 'z' on util.Point",
    "containing type is private to module util",
    "method 'Point.inner' is private",
]
BODY_MEMBER_BODIES = 11
BODY_MEMBER_FAILED = 5
BODY_MEMBER_LINES = ['e 9 "x" 108..111 "i32"', 'e 9 "a" 286..289 "i64"', 'e 9 "v" 228..231 "bool"',
                     'e 9 "x" 172..175 "i32"']
# c3 part 3 (D-P3.123): enum matches (statement + value arms, payload bindings, borrowed).
BODY_MATCH_FILES = {
    "main.cx": """module main;

enum Shape {
    dot,
    circle { r: i32 },
    rect { w: i32, h: i32 },
}

fn area(s: Shape): i32 {
    match (s) {
        .dot => {
            return 0;
        },
        .circle { r } => {
            return r * r;
        },
        .rect { w, h: tall } => {
            return w * tall;
        },
    }
}

fn width(s: &Shape): i32 {
    match (s) {
        .rect { w, h: _ } => {
            return *w;
        },
        _ => {},
    }
    return 0;
}

fn code(s: Shape): i32 {
    let c = match (s) {
        .dot => 1,
        .circle { r: _ } => 2,
        _ => 3,
    };
    return c;
}

fn missing(s: Shape): i32 {
    match (s) {
        .dot => {},
        .circle { r: _ } => {},
    }
    return 0;
}

fn twice(s: Shape): i32 {
    match (s) {
        .dot => {},
        .dot => {},
        _ => {},
    }
    return 0;
}

fn after(s: Shape): i32 {
    match (s) {
        _ => {},
        .dot => {},
    }
    return 0;
}

fn nope(s: Shape): i32 {
    match (s) {
        .square => {},
        _ => {},
    }
    return 0;
}

fn field(s: Shape): i32 {
    match (s) {
        .circle { q } => {},
        _ => {},
    }
    return 0;
}

fn dup(s: Shape): i32 {
    match (s) {
        .rect { w, w: x } => {},
        _ => {},
    }
    return 0;
}

fn mixed(s: Shape): i32 {
    match (s) {
        .dot => 1,
        _ => {},
    }
    return 0;
}

fn scalar(b: bool): i32 {
    match (b) {
        _ => {},
    }
    return 0;
}

fn nested(a: Shape, b: Shape): i32 {
    return match (a) {
        .dot => match (b) {
            .dot => 1,
            .circle { r: _ } => 2,
            _ => 3,
        },
        .circle { r: _ } => match (b) {
            .dot => 4,
            .circle { r: _ } => 5,
            .rect { w: _, h: _ } => 6,
        },
        .rect { w: _, h: _ } => 7,
    };
}

fn main(): i32 {
    return 0;
}
""",
}
BODY_MATCH_WANT = [
    "enum match must cover every variant or include a catch-all (missing `.rect`)",
    "duplicate enum match arm", "a match arm after the catch-all is unreachable",
    "unknown enum variant 'square'", "unknown enum payload field 'q'",
    "duplicate payload field in match pattern", "match arms must have a common result type",
    "match requires a tagged enum, tuple, or struct scrutinee",
]
BODY_MATCH_BODIES = 13
BODY_MATCH_FAILED = 8
BODY_MATCH_LINES = ['s 12 "" "void"', 's 1 "c" "i32"', 'e 21 "" ']
# c3 part 3 (D-P3.124): range indexes `xs[a..b]` / `&xs[a..b]` / `&mut xs[..b]` as views.
BODY_RANGE_FILES = {
    "main.cx": """module main;

fn mid(xs: i32[4]): usize {
    let s = xs[1..3];
    return s.len();
}

fn tail(xs: &i32[4]): usize {
    let s = &xs[2..];
    return s.len();
}

fn edit(xs: &mut i32[4]): usize {
    let s = &mut xs[..2];
    return s.len();
}

fn upto(xs: i32[4]): usize {
    let s = xs[0..=1];
    return s.len();
}

fn wide(xs: i32[4]): usize {
    let s = xs[1..9];
    return s.len();
}

fn frozen(xs: i32[4]): usize {
    let s = &mut xs[0..1];
    return s.len();
}

fn flat(x: i32): usize {
    let s = x[0..1];
    return s.len();
}

fn main(): i32 {
    return 0;
}
""",
}
BODY_RANGE_WANT = [
    "constant slice range is out of bounds for i32[4]",
    "an exclusive view requires a mutable place", "type 'i32' is not an array or slice",
]
BODY_RANGE_BODIES = 8
BODY_RANGE_FAILED = 3
BODY_RANGE_LINES = ['e 28 "" 221..233 "SliceMut<i32>"', 's 1 "s" "Slice<i32>"']
# c3 part 3 (D-P3.125): methods on generic instances bind the owner parameters to the args.
BODY_GENERIC_FILES = {
    "main.cx": """module main;

struct Pair<T> {
    a: T;
    b: T;
}

fn Pair.first(self: &Pair<T>): T {
    return self.a;
}

fn Pair.put(self: &mut Pair<T>, x: T) {
    self.a = x;
}

fn Pair.maybe(self: &Pair<T>): T? {
    return self.a;
}

fn Pair.same(self: &Pair<T>): &Pair<T> {
    return self;
}

fn store(p: Pair<i32>): i32 {
    var q = p;
    q.put(3);
    return q.first();
}

fn chain(p: Pair<i64>): i64 {
    return p.same().first();
}

fn wrong(p: Pair<i32>): i32 {
    var q = p;
    q.put(true);
    return 0;
}

fn kept(p: Pair<bool>): bool {
    let m = p.maybe();
    return p.first();
}

struct Cell<T: Copy> {
    v: T;
}

fn Cell.get(self: &Cell<T>): T {
    return self.v;
}

fn Cell.twice(self: &Cell<T>): T {
    return self.get();
}

fn peek(c: Cell<u8>): u8 {
    return c.get();
}

fn main(): i32 {
    return 0;
}
""",
}
BODY_GENERIC_WANT = ["expected i32, found bool"]
BODY_GENERIC_BODIES = 12
BODY_GENERIC_FAILED = 1
BODY_GENERIC_LINES = ['e 4 "put" 363..371 "void"', 'e 4 "first" 444..460 "i64"',
                      's 1 "m" "bool?"', 'e 4 "get" 783..793 "T"', 'e 4 "get" 840..847 "u8"']
# c3 part 4 (D-P3.161): members of non-path bases (`f().x`, `xs[i].y`, `get(q).n`), the
# base dereferenced; a place when the base is.
BODY_MEMBER_EXPR_FILES = {
    "main.cx": """module main;

struct P {
    x: i32;
    y: i64;
}

struct Q {
    p: P;
    n: u8;
}

fn mk(): P {
    return P { x: 1, y: 2 };
}

fn mq(): Q {
    return Q { p: mk(), n: 3 };
}

fn get(q: &Q): &Q {
    return q;
}

fn a1(): i32 {
    return mk().x;
}

fn a2(): i32 {
    return mq().p.x;
}

fn a3(ps: P[3]): i64 {
    return ps[1].y;
}

fn a4(q: &Q): u8 {
    return get(q).n;
}

fn a5(qs: &mut Q[2]): i32 {
    qs[0].p.x = 4;
    let r = &qs[1].p;
    let m = &mut qs[0].n;
    return qs[1].p.x;
}

fn a6(qs: Q[2]): i32 {
    let p = qs[0].p;
    return p.x;
}

fn a7(q: &Q): &P {
    return &get(q).p;
}

fn bad1(): i32 {
    let r = &mut mk().x;
    return 0;
}

fn bad2(): i32 {
    return mk().z;
}

fn bad3(ps: P[2]): i32 {
    ps[0].x = 1;
    return 0;
}

fn main(): i32 {
    return 0;
}
""",
}
BODY_MEMBER_EXPR_WANT = ["a borrow requires an addressable place", "unknown field 'z' on main.P",
                         "cannot assign through an immutable place"]
BODY_MEMBER_EXPR_BODIES = 14
BODY_MEMBER_EXPR_FAILED = 3
BODY_MEMBER_EXPR_LINES = ['e 9 "x" 268..274 "i32"', 'e 9 "p" 309..315 "main.P"',
                          'e 9 "y" 360..367 "i64"', 'e 14 "" 406..412 "main.Q"',
                          'e 9 "n" 511..518 "u8"', 'e 9 "p" 585..592 "main.P"']
# c3 part 4 (D-P3.162): bare names of this unit's literal scalar constants (type + value).
BODY_CONSTANT_FILES = {
    "main.cx": """module main;

const K: i32 = 5;
const BIG: u64 = 255;
const ON: bool = true;
const W: i32 = 300;

fn a1(): i32 {
    return K;
}

fn a2(): u64 {
    let x = BIG;
    return x + 1;
}

fn a3(): bool {
    return ON;
}

fn a4(): i64 {
    return K;
}

fn a5(): i32 {
    let K = 2;
    return K;
}

fn a6(): i32 {
    return K * 2;
}

fn bad1(): u8 {
    return W;
}

fn bad2(): i32 {
    return W + 2147483647;
}

fn main(): i32 {
    return 0;
}
""",
}
BODY_CONSTANT_WANT = ["expected u8, found i32", "invalid constant arithmetic: '+' for i32"]
BODY_CONSTANT_BODIES = 9
BODY_CONSTANT_FAILED = 2
BODY_CONSTANT_LINES = ['e 3 "K" 132..133 "i32"', 'e 3 "BIG" 169..172 "u64"',
                       'e 3 "ON" 227..229 "bool"', 'e 7 "" 264..265 "i64"']
# c3 part 4 (D-P3.160): calls of free generic fns bind each parameter from `f<..>`, the expected
# result or the args (a bare generic call arg waits), then check the args substituted.
BODY_GENERIC_FN_FILES = {
    "main.cx": """module main;

struct Box<T> {
    v: T;
}

fn id<T>(x: T): T {
    return x;
}

fn pick<T>(a: T, b: T): T {
    return a;
}

fn wrap<T>(x: T): T? {
    return x;
}

fn make<T>(): T? {
    return null;
}

fn two<T>(a: T?, b: T): T {
    return b;
}

fn dup<T: Copy>(x: T): T {
    return x;
}

fn unbox<T>(b: Box<T>): T {
    return b.v;
}

fn first<T>(b: &Box<T>): &T {
    return &b.v;
}

fn plain(x: i32): i32 {
    return x;
}

fn outer<T>(x: T): T {
    return id(x);
}

fn use1(): i32 {
    return id(3);
}

fn use2(a: i64): i64 {
    return pick(a, 4);
}

fn use3(x: bool): bool? {
    return wrap(x);
}

fn use4(): i32? {
    return make();
}

fn use5(): u8 {
    let x = id<u8>(7);
    return x;
}

fn use6(b: Box<u8>): u8 {
    let r = first(&b);
    return unbox(b);
}

fn use7(x: u16): u16 {
    return dup(x);
}

fn nest(): i32 {
    return id(id(3));
}

fn later(): i32 {
    return two(make(), 5);
}

fn opt(): i32? {
    return id(4);
}

fn bad1(): i32 {
    let x = make();
    return 0;
}

fn bad2(a: i32, b: bool): i32 {
    return pick(a, b);
}

fn bad3(): i32 {
    return id<i32, u8>(1);
}

fn bad4(): i32 {
    return plain<i32>(1);
}

fn main(): i32 {
    return 0;
}
""",
}
BODY_GENERIC_FN_WANT = ["cannot infer type parameter 'T' of 'make'", "expected i32, found bool",
                        "'id' takes 1 type argument, got 2",
                        "'plain' is not generic; drop the type arguments"]
BODY_GENERIC_FN_BODIES = 25
BODY_GENERIC_FN_FAILED = 4
BODY_GENERIC_FN_LINES = ['e 4 "id" 508..513 "T"', 'e 4 "pick" 598..608 "i64"',
                         'e 4 "wrap" 654..661 "bool?"', 'e 4 "make" 699..705 "i32?"',
                         'e 4 "id" 742..751 "u8"', 's 1 "r" "&(u8)"', 'e 4 "unbox" 836..844 "u8"',
                         'e 4 "dup" 887..893 "u16"', 'e 4 "make" 981..987 "i32?"']
# c3 part 5 (D-P3.163): bounded instance methods in generic bodies (satisfies_bound over the
# caller's scope parameters).
BODY_SCOPE_BOUND_FILES = {
    "main.cx": """module main;

interface Show {
    fn show(self: &Self): i32;
}

struct Cell<T: Copy> {
    v: T;
}

fn Cell.get(self: &Cell<T>): T {
    return self.v;
}

struct Named<T: Show> {
    v: T;
}

fn Named.peek(self: &Named<T>): i32 {
    return 1;
}

fn take<T: Copy>(c: &Cell<T>): T {
    return c.get();
}

fn plain_take<T: Plain>(c: &Cell<T>): T {
    return c.get();
}

fn look<T: Show>(n: &Named<T>): i32 {
    return n.peek();
}

fn Cell.again(self: &Cell<T>): T {
    return self.get();
}

fn bad(): i32 {
    return true;
}

fn main(): i32 {
    return 0;
}
""",
}
BODY_SCOPE_BOUND_WANT = ["expected i32, found bool"]
BODY_SCOPE_BOUND_BODIES = 8
BODY_SCOPE_BOUND_FAILED = 1
BODY_SCOPE_BOUND_LINES = ['e 4 "get" 317..324 "T"', 'e 4 "get" 386..393 "T"',
                          'e 4 "peek" 451..459 "i32"', 'e 4 "get" 514..524 "T"']
# D-P3.164: static calls on imported struct / enum symbols (`Point.make(3)`, `AllocRef.heap()`).
BODY_STATIC_FILES = {
    "util.cx": """module util;

pub struct Point {
    x: i32;
}

pub fn Point.make(x: i32): Point {
    return Point { x: x };
}

fn Point.secret(): i32 {
    return 1;
}

pub enum Mode {
    a,
    b,
}

pub fn Mode.count(): i32 {
    return 2;
}
""",
    "main.cx": """module main;
import util::{Point, Mode};
import std::memory::AllocRef;

fn make(): Point {
    return Point.make(3);
}

fn modes(): i32 {
    return Mode.count() + 1;
}

fn hidden(): i32 {
    return Point.secret();
}

fn heap(): AllocRef {
    return AllocRef.heap();
}

fn arity(): Point {
    return Point.make();
}

fn main(): i32 {
    return 0;
}
""",
}
BODY_STATIC_WANT = ["function 'Point.secret' is private to module util",
                    "wrong argument count for 'Point.make'"]
BODY_STATIC_BODIES = 6
BODY_STATIC_FAILED = 2
BODY_STATIC_LINES = ['e 4 "Point.make" 107..120 "util.Point"', 'e 4 "Mode.count" 158..170 "i32"',
                     'e 4 "AllocRef.heap" 269..284 "std.memory.alloc_ref.AllocRef"']
# D-P3.165: static calls of owner-generic methods, args written on the type (`Pair<u8>.make(3)`)
# or bound from the expected result / the args (`Pair.make(5)`, `Pair.first(p)`).
BODY_ON_TYPE_FILES = {
    "main.cx": """module main;

struct Pair<T> {
    a: T;
    b: T;
}

fn Pair.make(x: T): T {
    return x;
}

fn Pair.wrap(p: Pair<T>): Pair<T> {
    return p;
}

fn Pair.first(self: &Pair<T>): T {
    return self.a;
}

fn typed(): u8 {
    return Pair<u8>.make(3);
}

fn expect(): u16 {
    return Pair.make(5);
}

fn ufcs(p: &Pair<u8>): u8 {
    return Pair.first(p);
}

fn wrapped(p: Pair<u8>): u8 {
    let q = Pair.wrap(p);
    return q.a;
}

fn count(): u8 {
    return Pair<u8, u8>.make(3);
}

fn mismatch(): u8 {
    return Pair<u8>.make(true);
}

fn method_args(): u8 {
    return Pair.make<u8>(3);
}

fn main(): i32 {
    return 0;
}
""",
}
BODY_ON_TYPE_WANT = ["'Pair.make' takes 1 type argument on its type, got 2",
                     "expected u8, found bool", "'Pair.make' takes 0 type arguments, got 1"]
BODY_ON_TYPE_BODIES = 11
BODY_ON_TYPE_FAILED = 3
BODY_ON_TYPE_LINES = ['e 4 "Pair.make" 253..269 "u8"', 'e 4 "Pair.make" 308..320 "u16"',
                      'e 4 "Pair.first" 368..381 "u8"',
                      'e 4 "Pair.wrap" 432..444 "main.Pair<u8>"']
# D-P3.166: if expressions (D1107) - a bool condition, else-if chains, statements before an
# arm's value, a leaving arm joining any type, and the if-arm E0102 / E0901 rules.
BODY_IF_EXPR_FILES = {
    "main.cx": """module main;

fn pick(c: bool): i32 {
    return if c { 1 } else { 2 };
}

fn chain(n: i32): u8 {
    let x: u8 = if n < 0 { 0 } else if n == 0 { 1 } else { 2 };
    return x;
}

fn stmts(c: bool): i32 {
    let y = if c {
        let a = 3;
        a + 1
    } else {
        5
    };
    return y;
}

fn leaves(c: bool): i32 {
    let z = if c { return 7; } else { 8 };
    return z;
}

fn mixed(c: bool): i32 {
    let w = if c { 1 } else { true };
    return w;
}

fn noval(c: bool): i32 {
    let q = if c { let r = 1; } else { 2 };
    return q;
}

fn loopy(): i32 {
    while (true) {
        let k = if true { break; } else { 1 };
    }
    return 0;
}

fn nested(c: bool): i32 {
    let m = if c {
        if (c) {
            discard 0;
        }
        1
    } else {
        2
    };
    return m;
}

fn chained(c: bool, d: bool): i32 {
    let f = if c { 1 } else if d { return 2; } else { return 3; };
    return f;
}

fn early(c: bool): i32 {
    let g = if c { return 1; 2 } else { 3 };
    return g;
}

fn gone(c: bool): i32 {
    discard if c { return 1; } else { return 2; };
    return 0;
}

fn main(): i32 {
    return 0;
}
""",
}
BODY_TRY_WRAP_FILES = {
    "main.cx": """module main;

enum ParseError { bad, empty, }

enum IoError { closed, }

enum AppError { parse wraps ParseError, io wraps IoError, other, }

enum Lone { only, }

fn parse(n: i32): i32 fails ParseError {
    if (n < 0) {
        return err(.bad);
    }
    return ok(n);
}

fn run(n: i32): i32 fails AppError {
    let x = try parse(n);
    return ok(x + 1);
}

fn bad(n: i32): i32 fails Lone {
    let x = try parse(n);
    return ok(x);
}

fn maybe(c: bool): i32? {
    return if c { 1 } else { null };
}

fn main(): i32 {
    return 0;
}
""",
}
BODY_TRY_WRAP_WANT = ["try requires the enclosing function's error type or an error enum variant "
                      "that wraps it"]
BODY_TRY_WRAP_BODIES = 5
BODY_TRY_WRAP_FAILED = 1
BODY_TRY_WRAP_LINES = ['e 22 "" 340..352 "i32"', 'e 21 "if" 506..530 "i32?"']
# D-P3.168: a user `a[i]` is `*a.index(i)`, a mutable use `*a.index_mut(i)` (receiver `&mut`).
BODY_INDEX_OP_FILES = {
    "main.cx": """module main;
import std::ops;
import std::collection::array_list::ArrayList;

struct P {
    x: i32;
}

fn P.bump(self: &mut P) {
    self.x += 1;
}

struct Row impl ops::Index, ops::IndexMut {
    cells: P[2];
}

type Row.Output = P;

fn Row.index(self: &Row, idx: usize): &P {
    return &self.cells[idx];
}

fn Row.index_mut(self: &mut Row, idx: usize): &mut P {
    return &mut self.cells[idx];
}

struct Ro impl ops::Index {
    v: i32[2];
}

type Ro.Output = i32;

fn Ro.index(self: &Ro, idx: usize): &i32 {
    return &self.v[idx];
}

fn fields(r: &mut Row): i32 {
    r[0].x = 4;
    r[1].x += 2;
    r[0].bump();
    let p = &mut r[1];
    p.x = 1;
    return r[0].x;
}

fn list(xs: &mut ArrayList<i32>): i32 {
    xs[0] = 3;
    xs[1] += 1;
    return xs[0] + xs[1] * 2;
}

fn shared(xs: &ArrayList<u8>): u8 {
    return xs[0] + 1;
}

fn ro(r: &mut Ro): i32 {
    r[0] = 1;
    return 0;
}

fn main(): i32 {
    return 0;
}
""",
}
BODY_INDEX_OP_WANT = ["this `a[i]` needs mutable access: main::Ro implements ops::Index but not "
                      "ops::IndexMut"]
BODY_INDEX_OP_BODIES = 9
BODY_INDEX_OP_FAILED = 1
BODY_INDEX_OP_LINES = ['e 4 "index_mut" 613..617 "&mut (main.P)"',
                       'e 13 "&mut" 613..614 "&mut (main.Row)"',
                       'e 4 "index" 711..715 "&(main.P)"', 'e 4 "index" 883..888 "&(u8)"']
# D-P3.169: `+` on text and `$"..."` fold to one text literal; a runtime hole is E0901.
BODY_INTERP_FILES = {
    "main.cx": """module main;
import std::string::StringView;

const NAME: StringView = "crux";

fn folded(): StringView {
    return $"a{"b"}c";
}

fn plus(): StringView {
    return "x" + "y" + "z";
}

fn nested(): StringView {
    return ("p" + "q") + ("r" + $"{"s"}t");
}

fn runtime(n: i32): StringView {
    return $"n={n}";
}

fn main(): i32 {
    return 0;
}
""",
}
BODY_INTERP_WANT = ["runtime interpolation needs a handler target"]
BODY_INTERP_BODIES = 5
BODY_INTERP_FAILED = 1
BODY_INTERP_LINES = ['e 0 "abc" 123..133 "std.string.view.StringView"',
                     'e 0 "xyz" 177..192 "std.string.view.StringView"',
                     'e 0 "pqrst" 238..269 "std.string.view.StringView"']
# D-P3.170: `&raw p` / `&raw mut p` of a place; a projected `*ptr` is no access (no E0830).
BODY_RAW_FILES = {
    "main.cx": """module main;

struct P {
    x: i32;
    y: u64;
}

fn addr(): const (i32)* {
    let a: i32 = 4;
    return &raw a;
}

fn addr_mut(): u64 {
    var p = P { x: 1, y: 2 };
    let q: u64* = &raw mut p.y;
    let r = &raw p;
    var xs: i32[3] = [1, 2, 3];
    let s = &raw mut xs[1];
    return 0;
}

fn through(p: P*): i32* {
    return &raw mut (*p).x;
}

fn bad(): i32 {
    let a: i32 = 1;
    let q = &raw mut a;
    return 0;
}

fn main(): i32 {
    return 0;
}
""",
}
BODY_RAW_WANT = ["`&raw mut` requires a mutable place"]
BODY_RAW_BODIES = 5
BODY_RAW_FAILED = 1
BODY_RAW_LINES = ['e 29 "&raw" 118..124 "const i32*"', 'e 29 "&raw mut" 203..215 "u64*"',
                  'e 29 "&raw" 230..236 "const main.P*"',
                  'e 29 "&raw mut" 359..374 "i32*"', 'e 14 "*" 368..372 "main.P"']
BODY_MEMORY_FILES = {
    "main.cx": """module main;

import std::memory;
import std::memory::core;

struct P {
    x: i32;
    y: u64;
}

fn sizes(): usize {
    let a = memory::size_of<i32>();
    let b = memory::align_of<u64>();
    let c = memory::size_of<u8*>() - 9;
    return a + b;
}

fn narrow(): u8 {
    let c: u8 = memory::size_of<i32>();
    return c;
}

fn arr(): usize {
    return memory::size_of<u16[3]>() + memory::align_of<u16[3]>();
}

fn raw(): i32 {
    let p = memory::alloc(16, 8);
    unsafe {
        let q = memory::with_exposed_provenance<i32>(64);
        let r = memory::without_provenance<u8>(0);
        memory::free(r, 16, 8);
        memory::copy_nonoverlapping(q, q, 1);
        memory::set_bytes(r, 0, 4);
    }
    return 0;
}

fn bad_align(): i32 {
    let p = memory::alloc(16, 3);
    return 0;
}

fn no_unsafe(): i32 {
    let r = memory::without_provenance<u8>(0);
    return 0;
}

fn casts(x: f32): u32 {
    memory::forget(x);
    let z = memory::c_zeroed<u64>();
    return memory::bitcast<u32>(x);
}

fn generic<T>(v: T): u64 {
    let n = memory::size_of<T>();
    unsafe {
        let w = memory::transmute<u64>(v);
        let u = core::uninit_value<T>();
        return w;
    }
}

fn tr(x: i64): u64 {
    unsafe {
        return memory::transmute<u64>(x);
    }
}

fn main(): i32 {
    return 0;
}
""",
}
BODY_MEMORY_WANT = ["invalid constant arithmetic: '-' for usize", 'memory::alloc alignment must be a power of two', 'requires an `unsafe { }` block (the address']
BODY_MEMORY_BODIES = 10
BODY_MEMORY_FAILED = 4
BODY_MEMORY_LINES = [
    'e 30 "align_of" 408..434 "usize"',
    'e 30 "alloc" 471..491 "u8*?"',
    'e 30 "with_exposed_provenance" 524..564 "i32*"',
    'e 30 "free" 627..649 "void"',
    'e 30 "copy_nonoverlapping" 660..696 "void"',
    'e 0 "0" 728..729 "u8"',
    'e 30 "forget" 961..978 "void"',
    'e 30 "c_zeroed" 993..1016 "u64"',
    'e 30 "bitcast" 1030..1053 "u32"',
    'e 30 "transmute" 1154..1179 "u64"',
    'e 30 "core.uninit_value" 1198..1221 "T"',
]
BODY_INSTANCE_FILES = {
    "main.cx": """module main;

struct Cell<T> {
    inner: T;
    count: u32;
}

struct Pair<A, B> {
    a: A;
    b: B;
}

fn make<T>(value: T): Cell<T> {
    return Cell<T> { inner: move value, count: 1 };
}

fn pair(x: i32): Pair<i32, u8> {
    return Pair<i32, u8> { a: x, b: 2 };
}

fn bad(x: i32): Cell<i32> {
    return Cell<i32> { inner: x, count: true };
}

fn missing(x: i32): Cell<i32> {
    return Cell<i32> { inner: x };
}

fn unknown(x: i32): Cell<i32> {
    return Cell<i32> { inner: x, count: 1, extra: 2 };
}

fn main(): i32 {
    let c = pair(3);
    return c.a;
}
""",
}
BODY_INSTANCE_WANT = ["missing required initializer field 'count'", "unknown field 'extra' on main.Cell<i32>", 'expected u32, found bool']
BODY_INSTANCE_BODIES = 6
BODY_INSTANCE_FAILED = 3
BODY_INSTANCE_LINES = [
    'e 8 "Cell" 163..202 "main.Cell<T>"',
    'e 8 "Pair" 255..283 "main.Pair<i32, u8>"',
]
BODY_C_SCALAR_FILES = {
    "main.cx": """module main;

fn sizes(n: usize): usize {
    let a: c_size = n;
    let b: c_int = 3;
    let c: c_uint[2] = [1, 2];
    return a;
}

fn wide(x: c_int): i64 {
    let y: c_longlong = 5;
    return y;
}

fn bad(): i32 {
    let z: i32 = 1;
    return true;
}

fn main(): i32 {
    return 0;
}
""",
}
BODY_C_SCALAR_WANT = ["expected i32, found bool"]
BODY_C_SCALAR_BODIES = 4
BODY_C_SCALAR_FAILED = 1
BODY_C_SCALAR_LINES = [
    's 1 "c" "u32[2]"',
    's 1 "y" "i64"',
    's 1 "a" "usize"',
]
BODY_RESULT_MATCH_FILES = {
    "main.cx": """module main;

import std::string::String;

enum Fault {
    bad,
    worse,
}

fn get(x: i32): Result<i32, Fault> {
    if (x > 0) {
        return ok(x);
    }
    return err(.bad);
}

fn none(x: i32): Result<void, Fault> {
    if (x > 0) {
        return ok();
    }
    return err(.worse);
}

fn value(x: i32): i32 {
    let r = get(x);
    return match (r) {
        ok(v) => v,
        err(f) => 0,
    };
}

fn stmt(x: i32): i32 {
    match (get(x)) {
        ok(v) => {
            return v;
        }
        _ => {
            return 1;
        }
    }
}

fn borrowed(r: &Result<i32, Fault>): i32 {
    match (r) {
        ok(v) => {
            return *v;
        }
        err(_) => {
            return 2;
        }
    }
}

fn empty(x: i32): i32 {
    match (none(x)) {
        ok() => {
            return 0;
        }
        err(e) => {
            return 3;
        }
    }
}

fn missing(x: i32): i32 {
    match (get(x)) {
        ok(v) => {
            return v;
        }
    }
    return 0;
}

fn missing_ok(x: i32): i32 {
    match (none(x)) {
        err(e) => {
            return 1;
        }
    }
    return 0;
}

fn dup(x: i32): i32 {
    match (get(x)) {
        ok(v) => {
            return v;
        }
        ok(w) => {
            return w;
        }
        err(e) => {
            return 0;
        }
    }
}

fn count(x: i32): i32 {
    match (none(x)) {
        ok(v) => {
            return 1;
        }
        err(e) => {
            return 0;
        }
    }
}

fn dotted(x: i32): i32 {
    match (get(x)) {
        .ok => {
            return 1;
        }
        _ => {
            return 0;
        }
    }
}

fn mixed(x: i32): i32 {
    let r = get(x);
    return match (r) {
        ok(v) => v,
        err(f) => true,
    };
}

fn text(r: Result<String, Fault>): i32 {
    match (r) {
        ok(s) => {
            let t = s;
            return 1;
        }
        err(e) => {
            return 0;
        }
    }
}

fn main(): i32 {
    return value(1) + stmt(2);
}
""",
}
BODY_RESULT_MATCH_WANT = ['missing `err(_)`', 'missing `ok()`', 'duplicate enum match arm', 'result pattern payload count does not match its variant', 'result patterns use ok(...) / err(...)', 'expected i32, found bool']
BODY_RESULT_MATCH_BODIES = 14
BODY_RESULT_MATCH_FAILED = 6
BODY_RESULT_MATCH_LINES = [
    'e 21 "" 376..437 "i32"',
    'e 21 "" 655..783 "void"',
    'e 21 "" 819..951 "void"',
    'e 3 "r" 1955..1958 "Result<std.string.String,main.Fault>"',
]
BODY_ALIAS_INSTANCE_FILES = {
    "main.cx": """module main;

type Count = u32;
type BytePtr = u8*;

struct KeyValue<K, V> {
    key: K;
    value: V;
}

enum Slot<T> {
    empty,
    full { item: T },
}

fn uses(p: BytePtr, c: Count, kv: KeyValue<u32, u64>, s: Slot<u8>): Count {
    return c;
}

fn local(x: u32): u32 {
    let c: Count = x;
    let kv: KeyValue<u32, u64> = KeyValue<u32, u64> { key: x, value: 2 };
    return c + kv.key;
}

fn slot(s: Slot<u8>): i32 {
    let t: Slot<u8> = s;
    return 0;
}

fn bad(x: u32): i32 {
    let kv: KeyValue<u32, u64> = KeyValue<u32, u64> { key: x, value: 3 };
    let c: u32 = kv.key;
    return true;
}

fn main(): i32 {
    return 0;
}
""",
}
BODY_ALIAS_INSTANCE_WANT = ['expected i32, found bool']
BODY_ALIAS_INSTANCE_BODIES = 5
BODY_ALIAS_INSTANCE_FAILED = 1
BODY_ALIAS_INSTANCE_LINES = [
    's 1 "c" "u32"',
    's 1 "kv" "main.KeyValue<u32, u64>"',
    's 1 "t" "main.Slot<u8>"',
]
BODY_WRITTEN_TYPE_FILES = {
    "main.cx": """module main;

import std::memory::core as memory;
import std::cell::Cell;

type BytePtr = u8*;
type Words = u32[4];
type SlotPtr<ref T> = T*;

struct Pair<A, B> {
    a: A;
    b: B;
}

fn cast(p: u32*): u8* {
    unsafe {
        return memory::transmute<BytePtr>(p);
    }
}

fn generic_alias(p: u32*): u32* {
    let q: SlotPtr<u32> = p;
    return q;
}

fn imported(x: u32): u32 {
    let c: Cell<u32> = Cell<u32>.new(x);
    return x;
}

fn body_only(x: u32): u32 {
    let p: Pair<u8, u16> = Pair<u8, u16> { a: 1, b: 2 };
    return x;
}

fn words(): u32 {
    let w: Words = [1, 2, 3, 4];
    return w[0];
}

fn bad(x: u32): i32 {
    let p: Pair<u8, u16> = Pair<u8, u16> { a: 1, b: 2 };
    return true;
}

fn main(): i32 {
    return 0;
}
""",
}
BODY_WRITTEN_TYPE_WANT = ['expected i32, found bool']
BODY_WRITTEN_TYPE_BODIES = 7
BODY_WRITTEN_TYPE_FAILED = 1
BODY_WRITTEN_TYPE_LINES = [
    'e 30 "transmute" 254..283 "u8*"',
    's 1 "q" "u32*"',
    's 1 "c" "std.cell.Cell<u32>"',
    's 1 "p" "main.Pair<u8, u16>"',
    's 1 "w" "u32[4]"',
]
BODY_LAYOUT_FILES = {
    "main.cx": """module main;

import std::memory::core as memory;

struct Point {
    x: u8;
    y: u64;
    z: u16;
}

enum Shape {
    empty,
    dot { at: Point },
    line { a: u8, b: u32 },
}

enum Slot<T> {
    empty,
    full { item: T },
}

fn point(a: u8[24]): u8 {
    return a[memory::size_of<Point>()];
}

fn point_fits(a: u8[25]): u8 {
    return a[memory::size_of<Point>()];
}

fn shape(a: u8[40]): u8 {
    return a[memory::size_of<Shape>()];
}

fn shape_fits(a: u8[41]): u8 {
    return a[memory::size_of<Shape>()];
}

fn slot(a: u8[16]): u8 {
    return a[memory::size_of<Slot<u64>>()];
}

fn slot_fits(a: u8[17]): u8 {
    return a[memory::size_of<Slot<u64>>()];
}

fn result(a: u8[32]): u8 {
    return a[memory::size_of<Result<u16, Point>>()];
}

fn result_fits(a: u8[33]): u8 {
    return a[memory::size_of<Result<u16, Point>>()];
}

fn optional(a: u8[8]): u8 {
    return a[memory::size_of<u32?>()];
}

fn optional_fits(a: u8[9]): u8 {
    return a[memory::size_of<u32?>()];
}

fn view(a: u8[16], b: u8[8]): u8 {
    return a[memory::size_of<Slice<u8>>()] + b[memory::align_of<Point>()];
}

fn view_fits(a: u8[17], b: u8[9]): u8 {
    return a[memory::size_of<Slice<u8>>()] + b[memory::align_of<Point>()];
}

fn main(): i32 {
    return 0;
}
""",
}
# Each `x` body indexes one past its laid-out size (E0501), each `x_fits` body exactly at it.
BODY_LAYOUT_WANT = ["constant index is out of bounds for u8[24]",
                    "constant index is out of bounds for u8[40]",
                    "constant index is out of bounds for u8[32]",
                    "constant index is out of bounds for u8[8]"]
BODY_LAYOUT_BODIES = 13
BODY_LAYOUT_FAILED = 6
BODY_LAYOUT_LINES = ['e 30 "size_of" 676..704 "usize"']
BODY_POINTER_METHOD_FILES = {
    "main.cx": """module main;

struct Pair {
    a: u8;
    b: u32;
}

struct Holder {
    data: u8*;
}

c opaque Handle;

fn cast_it(p: u8*): u32* {
    return p.cast<u32>();
}

fn cast_mut_it(p: const u8*): u8* {
    return p.cast_mut().cast_const().cast_mut();
}

fn step(p: u32*, d: isize): u32* {
    unsafe {
        return p.add(2).sub(1).offset(d);
    }
}

fn wrap(p: u8*): u8*? {
    return p.wrapping_add(3);
}

fn address(p: u8*): usize {
    return p.addr() + p.expose_provenance();
}

fn moved(p: u8*): u8*? {
    return p.with_addr(16);
}

fn readit(p: const Pair*): u32 {
    unsafe {
        let x = p.read();
        return x.b + p.read_unaligned().b + p.read_volatile().b;
    }
}

fn writeit(p: Pair*, v: Pair) {
    unsafe {
        p.write(v);
        p.write_unaligned(Pair { a: 1, b: 2 });
        p.write_volatile(v);
        p.drop_in_place();
    }
}

fn to_handle(p: u8*): Handle* {
    return p.cast<Handle>();
}

fn voidy(p: u8*): void* {
    return p.cast<void>();
}

fn through(h: &Holder): u8 {
    unsafe {
        return h.data.add(1).read();
    }
}

fn get(p: u8*): u8* {
    return p;
}

fn instance(p: u8*): u16* {
    return get(p).cast<u16>();
}

fn chain(p: u8*): u16 {
    unsafe {
        return p.cast<u16>().add(1).read();
    }
}

fn no_unsafe(p: u8*): u8* {
    return p.add(1);
}

fn generic_add(p: u8*): u8* {
    unsafe {
        return p.add<u8>(1);
    }
}

fn arity(p: u8*): u8*? {
    return p.wrapping_add();
}

fn void_math(p: void*): void*? {
    return p.wrapping_add(1);
}

fn wrong_mut(p: u8*): u8* {
    return p.cast_mut();
}

fn no_arg(p: u8*): u8* {
    return p.cast();
}

fn bad_operand(p: u8*, n: i32): u8*? {
    return p.wrapping_add(n);
}

fn bad_write(p: const u8*) {
    unsafe {
        p.write(1);
    }
}

fn main(): i32 {
    return 0;
}
""",
}
# D-P3.202: checker.cpp pointer_method over `T*` / `const T*` receivers (locals, paths,
# call results), each rule's diagnostic once.
BODY_POINTER_METHOD_WANT = [
    "'p.add' requires an `unsafe { }` block (the result must stay inside one allocation; "
    "wrapping_add is the safe form)",
    "'add' is not generic; drop the type arguments",
    "wrapping_add() takes one argument",
    "pointer arithmetic needs a sized pointee; cast `void*` with cast<u8>() first",
    "cast_mut() turns a `const T*` into `T*`; this pointer is already `T*`",
    "cast takes one type argument: p.cast<U>()",
    "expected usize, found i32; use an explicit checked 'as' conversion",
    "'write' writes through the pointer; it needs a `T*`, not `const T*`",
]
BODY_POINTER_METHOD_BODIES = 23
BODY_POINTER_METHOD_FAILED = 8
BODY_POINTER_METHOD_LINES = [
    'e 30 "cast" 961..977 "main.Handle*"',
    'e 30 "cast" 1222..1240 "u16*"',
    'e 30 "read" 1302..1329 "u16"',
    'e 30 "add" 1302..1322 "u16*"',
]
BODY_FORGET_ZEROED_FILES = {
    "main.cx": """module main;

import std::memory::core as memory;

struct Pair {
    a: u8;
    b: u32;
}

struct Wrap<T> {
    item: T;
    count: u32;
}

enum Tag {
    one,
    two { x: u16 },
}

c struct Raw {
    a: u32;
    b: u8[4];
    p: u8*?;
}

c union Either {
    a: u32;
    b: u64;
}

c enum Mode: u32 {
    off = 0,
    on = 1,
}

struct Plain {
    r: Raw;
    m: Mode;
    flag: bool;
}

fn forget_pair(p: Pair) {
    memory::forget(move p);
}

fn forget_tag(t: Tag) {
    memory::forget(move t);
}

fn forget_opt(p: Pair?) {
    memory::forget(move p);
}

fn Wrap.leak(self: Self) {
    memory::forget(move self);
}

fn forget_wrap(w: Wrap<Pair>) {
    memory::forget(move w);
}

fn zero_raw(): Raw {
    return memory::c_zeroed<Raw>();
}

fn zero_union(): Either {
    return memory::c_zeroed<Either>();
}

fn zero_mode(): Mode {
    return memory::c_zeroed<Mode>();
}

fn zero_plain(): Plain {
    return memory::c_zeroed<Plain>();
}

fn zero_pair(): Pair {
    return memory::c_zeroed<Pair>();
}

fn zero_array(): Pair[3] {
    return memory::c_zeroed<Pair[3]>();
}

fn forget_none() {
    memory::forget();
}

fn main(): i32 {
    return 0;
}
""",
}
# D-P3.203 / D-P3.204: memory::forget of records / enums / instances holding no linear
# value, memory::c_zeroed of zero-valid c structs / unions / enums / records / arrays.
BODY_FORGET_ZEROED_WANT = ["memory::forget takes one argument"]
BODY_FORGET_ZEROED_BODIES = 13
BODY_FORGET_ZEROED_FAILED = 1
BODY_FORGET_ZEROED_LINES = [
    'e 15 "move" 659..668 "main.Wrap<T>"',
    'e 15 "move" 729..735 "main.Wrap<main.Pair>"',
    'e 30 "c_zeroed" 984..1009 "main.Plain"',
]
BODY_SPELLED_FILES = {
    "main.cx": """module main;

struct P {
    a: i32;
}

fn one(a: i32): i32 {
    return a;
}

fn spelled_dup(): i32 {
    let x: c_int = 1;
    let p = P { a: 1, a: 2 };
    return 0;
}

fn spelled_arity(): i32 {
    let x: c_int = 1;
    return one(1, 2);
}

fn spelled_ok(): c_int {
    let x: c_int = 2;
    return x;
}

fn main(): i32 {
    return 0;
}
""",
}
# D-P3.205: a body with a C scalar alias binding (`c_int`) checks when its diagnostic
# prints no type; one that prints a type still punts spelled-type.
BODY_SPELLED_WANT = ["duplicate initializer field 'a'", "wrong argument count for 'one'"]
BODY_SPELLED_BODIES = 5
BODY_SPELLED_FAILED = 2
BODY_SPELLED_LINES = []
BODY_DEREF_FILES = {
    "main.cx": """module main;

struct Pair {
    a: u8;
    b: u32;
}

ref struct View {
    r: &u32;
}

fn take(p: const u8*): usize {
    return p.addr();
}

fn read(p: u32*): u32 {
    unsafe {
        return *p;
    }
}

fn write(p: u32*) {
    unsafe {
        *p = 1;
        *p += 2;
    }
}

fn fields(p: Pair*): u32 {
    unsafe {
        (*p).b = 2;
        return (*p).b + (*p).a as u32;
    }
}

fn elements(p: u8[4]*, i: usize): u8 {
    unsafe {
        (*p)[i] = 3;
        return (*p)[1];
    }
}

fn twice(pp: u32**): u32 {
    unsafe {
        return **pp;
    }
}

fn reborrow(p: Pair*): u8 {
    unsafe {
        let r = &*p;
        let m = &mut (*p).a;
        *m = 4;
        return r.a;
    }
}

fn widen(q: u8*): usize {
    let c: const u8* = q;
    return take(q) + take(c);
}

fn const_write(p: const u32*) {
    unsafe {
        *p = 1;
    }
}

fn const_field(p: const Pair*) {
    unsafe {
        (*p).a = 1;
    }
}

fn outside(p: u32*): u32 {
    return *p;
}

fn narrow(p: u32*): u8 {
    unsafe {
        let x: u8 = *p;
        return x;
    }
}

fn mismatch(q: u8*) {
    let r: const u32* = q;
}

fn not_ref(p: u32*) {
    let r: &u32 = p;
}

fn optional(x: u32*?): u32* {
    let y: u32* = x;
    return y;
}

fn const_to_mut(c: const u8*) {
    let m: u8* = c;
}

fn view_copy(p: View*): u32 {
    unsafe {
        let r = &(*p).r;
        return **r;
    }
}

fn main(): i32 {
    return 0;
}
""",
}
# D-P3.206 / D-P3.207: `*p` over raw pointers (reads, writes, fields, elements, `&*p`,
# `**pp`, const writes E0104, outside unsafe E0830), `T*` -> `const T*` widening and the E0102
# mismatch message with its numeric / optional advice.
BODY_DEREF_WANT = ["cannot write through a `const T*`; use a `T*`",
                   "dereferencing a raw pointer requires an `unsafe { }` block",
                   "expected u8, found u32; use an explicit checked 'as' conversion",
                   "expected const u32*, found u8*", "expected &u32, found u32*",
                   "found u32*?; access the optional payload with if let",
                   "expected u8*, found const u8*"]
BODY_DEREF_BODIES = 18
BODY_DEREF_FAILED = 8
BODY_DEREF_LINES = ['e 14 "*" 361..365 "main.Pair"', 'e 14 "*" 488..492 "u8[4]"',
                    'e 14 "*" 597..600 "u32*"', 's 1 "c" "const u8*"',
                    'e 14 "*" 1477..1479 "&(u32)"']
BODY_BYTE_VIEW_FILES = {
    "main.cx": """module main;

import std::memory;

struct Pair {
    a: u32;
    b: u32;
}

fn zero(): u32 {
    return memory::zeroed<u32>();
}

fn view(p: &u32[2]): usize {
    let s: Slice<u8> = memory::bytes_of(p);
    return s.len();
}

fn view_mut(p: &mut u32[2]): usize {
    let s: SliceMut<u8> = memory::bytes_of_mut(p);
    return s.len();
}

fn read(bytes: Slice<u8>): u32 {
    unsafe {
        return memory::read_from<u32>(bytes, 0);
    }
}

fn zero_args(): u32 {
    return memory::zeroed<u32>(1);
}

fn view_value(p: Pair): usize {
    let s: Slice<u8> = memory::bytes_of(p);
    return s.len();
}

fn view_shared(p: &u32[2]): usize {
    let s: SliceMut<u8> = memory::bytes_of_mut(p);
    return s.len();
}

fn read_args(bytes: Slice<u8>): u32 {
    unsafe {
        return memory::read_from<u32>(bytes);
    }
}

struct V {
    wake: fn(usize);
}

fn w(x: usize) {
}

fn same(a: &V, b: &V): bool {
    unsafe {
        return memory::transmute<usize>(a.wake) == memory::transmute<usize>(b.wake);
    }
}

fn main(): i32 {
    return 0;
}
""",
}
# D-P3.208: memory::zeroed / read_from / bytes_of / bytes_of_mut over plain scalars and
# arrays, their argument messages, and a builtin call's hint (`transmute<usize>(..) == ..`).
BODY_BYTE_VIEW_WANT = ["memory::zeroed takes no arguments",
                       "memory::bytes_of takes a reference: memory::bytes_of(&v)",
                       "memory::bytes_of_mut takes a `&mut` reference",
                       "memory::read_from takes two arguments: (bytes, offset)"]
BODY_BYTE_VIEW_BODIES = 11
BODY_BYTE_VIEW_FAILED = 4
BODY_BYTE_VIEW_LINES = []
BODY_REFLECT_FILES = {
    "main.cx": """module main;

import std::reflect;

struct Pair {
    a: u32;
    b: u64;
}

fn id_of<T>(): reflect::LayoutId {
    return reflect::layout_id<T>();
}

fn pair_id(): reflect::LayoutId {
    return reflect::layout_id<Pair>();
}

fn same(): bool {
    let a = reflect::layout_id<Pair>();
    let b = id_of<Pair>();
    return a.hi == b.hi;
}

fn extra(): reflect::LayoutId {
    return reflect::layout_id<Pair>(1);
}

fn main(): i32 {
    return 0;
}
""",
}
# D-P3.209: std::reflect layout_id<T> / reflect_kind<T> / reflect_descriptor<T> (a type
# parameter) check as pointer methods; a wrong shape is E0102.
BODY_REFLECT_WANT = ['layout_id<T>() takes one type argument']
BODY_REFLECT_BODIES = 5
BODY_REFLECT_FAILED = 1
BODY_REFLECT_STD = [("std.reflect", "accepts")]
BODY_ASSERT_FILES = {
    "main.cx": """module main;

fn positive(x: i32): i32 {
    assert(x > 0);
    assert(x < 100, "x stays small");
    return x;
}

fn none() {
    assert();
}

fn three(x: i32) {
    assert(x > 0, "a", "b");
}

fn not_text(x: i32) {
    assert(x > 0, x);
}

fn not_bool(x: i32) {
    assert(x);
}

fn main(): i32 {
    return positive(1) - 1;
}
""",
}
# D-P3.210: `assert(cond)` / `assert(cond, "message")` checks as PointerMethod "assert" over
# the bool condition (the message drops); a wrong shape is E0102.
BODY_ASSERT_WANT = ['assert takes a condition and an optional string literal message',
                    'expected bool, found i32']
BODY_ASSERT_BODIES = 6
BODY_ASSERT_FAILED = 4
BODY_ASSERT_LINES = ['e 30 "assert" 68..100 "void"', 'e 6 "<" 75..82 "bool"']
BODY_CONST_FILES = {
    "main.cx": """module main;

const MASK: u32 = 0xff_00;
const SHIFT: u32 = 4;
const BIG: u32 = MASK >> SHIFT | 1;
const NEG: i32 = -12;
const FLIP: i32 = ~NEG + 1;
const ON: bool = !false && true;
const BIN: u8 = 0b1010;
const WRAP: u8 = BIN *% 100;

fn masks(): u32 {
    return BIG + SHIFT;
}

fn negs(): i32 {
    return FLIP - NEG;
}

fn flags(): bool {
    return ON && BIN == 10 && WRAP != 0;
}

fn over(): u32 {
    return MASK * 0x1000000;
}

fn main(): i32 {
    return 0;
}
""",
}
# D-P3.211: a module constant whose initializer folds (hex / binary literals, unary and binary
# ops, other constants) checks with its value; `MASK * 0x1000000` folds past u32 (E0501).
BODY_CONST_WANT = ["invalid constant arithmetic: '*' for u32"]
BODY_CONST_BODIES = 5
BODY_CONST_FAILED = 1
BODY_CONST_LINES = ['e 3 "BIG" ', 'e 3 "FLIP" ', 'e 3 "WRAP" ']
BODY_SEALED_FILES = {
    "main.cx": """module main;

import std::string::StringView;

fn count(s: StringView): usize {
    return s.byte_len() + s.bytes().len();
}

fn first(s: StringView): u8 {
    return s.byte(0);
}

fn narrow(s: StringView): u32 {
    let n: u32 = s.byte_len();
    return n;
}

fn missing(s: StringView): usize {
    return s.nope();
}

fn main(): i32 {
    return count("ab") as i32 - 2;
}
""",
}
# D-P3.212: StringView methods are std's sealed `fn StringView.m` (any loaded std unit); a
# missing one keeps punting (sealed_missing_method's import hint).
BODY_SEALED_WANT = ["expected u32, found usize"]
BODY_SEALED_BODIES = 5
BODY_SEALED_FAILED = 1
BODY_SEALED_PUNTS = [("missing", "method-sealed")]
BODY_SEALED_LINES = ['e 4 "byte_len" ', 'e 4 "bytes" ', 'e 4 "byte" ']
BODY_MEMBER_HINT_FILES = {
    "main.cx": """module main;

struct Scan {
    error: u32;
    end: usize;
}

fn raw(a: usize, b: usize): Scan {
    return Scan { error: 0, end: a + b };
}

fn ok(): bool {
    return raw(0, 1).error == 0;
}

fn wide(): u64 {
    let x: u64 = raw(0, 1).end + 1;
    return x;
}

fn unknown(): bool {
    return raw(0, 1).nope == 0;
}

fn main(): i32 {
    return 0;
}
""",
}
# D-P3.213: hint of `call(..).field` = the field's type (C++ hint Member), so an untyped
# literal beside it takes that type; an unknown field fails in the hint.
BODY_MEMBER_HINT_WANT = ["unknown field 'nope' on main.Scan", "expected u64, found usize"]
BODY_MEMBER_HINT_BODIES = 5
BODY_MEMBER_HINT_FAILED = 2
BODY_MEMBER_HINT_LINES = ['e 9 "error" ', 'e 0 "0" ']
BODY_COMPARE_FILES = {
    "main.cx": """module main;

fn present(x: u32?): bool {
    return x != null;
}

fn absent(x: u32?): bool {
    return null == x;
}

fn same(p: u8*, q: u8*): bool {
    return p == q;
}

fn other(p: u8*, q: u16*): bool {
    return p != q;
}

fn missing(x: i32): bool {
    return null == x;
}

fn main(): i32 {
    if (present(null)) {
        return 1;
    }
    return 0;
}
""",
}
# D-P3.216 / D-P3.217: `x == null` / `null != x` is OptionalTest over x (an optional, else
# E0102); a pointer compare checks both sides against the one pointer type, typed bool.
BODY_COMPARE_WANT = ["null comparison requires an optional value", "expected u8*, found u16*"]
BODY_COMPARE_BODIES = 6
BODY_COMPARE_FAILED = 2
BODY_COMPARE_LINES = ['e 12 "!=" 56..65 "bool"', 'e 12 "==" 112..121 "bool"',
                      'e 6 "==" 173..179 "bool"']
BODY_BUILTIN_FILES = {
    "main.cx": """module main;

import std::string::StringView;

fn letter(x: u32): bool {
    let c = char.from_u32(x);
    return c != null;
}

fn bad_scalar(): bool {
    return char.from_u32(0xd800) != null;
}

fn text(b: Slice<u8>): usize {
    unsafe {
        let s = StringView.from_utf8_unchecked(b);
        return s.byte_len();
    }
}

fn view(p: u8*, n: usize): usize {
    unsafe {
        let s = Slice.from_raw_parts(p, n);
        return s.len();
    }
}

fn view_mut(p: u32*, n: usize): usize {
    unsafe {
        let s = SliceMut.from_raw_parts_mut(p, n);
        return s.len();
    }
}

fn not_unsafe(p: u8*, n: usize): usize {
    let s = Slice.from_raw_parts(p, n);
    return s.len();
}

fn const_view(p: const u32*, n: usize): usize {
    unsafe {
        let s = SliceMut.from_raw_parts_mut(p, n);
        return s.len();
    }
}

fn main(): i32 {
    if (letter(65)) {
        return 0;
    }
    return 1;
}
""",
}
# D-P3.214: `char.from_u32` (Cast to char?, E0501 on a surrogate constant),
# `StringView.from_utf8_unchecked` (unsafe Cast) and `Slice.from_raw_parts` /
# `SliceMut.from_raw_parts_mut` (unsafe PointerMethod, `T*` for the mutable view).
BODY_BUILTIN_WANT = ["constant is not a Unicode scalar value",
                    "'Slice.from_raw_parts' requires an `unsafe { }` block",
                    "SliceMut.from_raw_parts_mut needs a `T*`, not `const T*`"]
BODY_BUILTIN_BODIES = 8
BODY_BUILTIN_FAILED = 3
BODY_BUILTIN_LINES = ['e 7 "" 90..106 "char?"', 'e 7 "" 272..305 "std.string.view.StringView"',
                     'e 30 "from_raw_parts" 416..442 "Slice<u8>"',
                     'e 30 "from_raw_parts_mut" 553..586 "SliceMut<u32>"']
BODY_WIDE_FILES = {
    "main.cx": """module main;

const MAX: u64 = 18446744073709551615;
const HI: u64 = 0x8080808080808080;

fn top(x: u64): bool {
    return x == MAX || x == HI;
}

fn keep(): u64 {
    let m: u64 = MAX;
    return m;
}

fn narrow(): u32 {
    return MAX;
}

fn less(): u64 {
    return MAX - 1;
}

fn main(): i32 {
    if (top(5)) {
        return 1;
    }
    return 0;
}
""",
}
# D-P3.215: a u64 module constant above i64::MAX (decimal or hex literal) names its value; a
# fold over it punts const-wide.
BODY_WIDE_WANT = ["expected u32, found u64"]
BODY_WIDE_BODIES = 5
BODY_WIDE_FAILED = 1
BODY_WIDE_PUNTS = []
BODY_WIDE_LINES = ['e 3 "MAX" 135..138 "u64"', 'e 3 "HI" 147..149 "u64"']
BODY_VIEW_PTR_FILES = {
    "main.cx": """module main;

fn first(xs: Slice<u8>): const u8* {
    return xs.as_ptr();
}

fn data(xs: SliceMut<u32>): u32* {
    return xs.as_mut_ptr();
}

fn shared_mut(xs: Slice<u8>): u8* {
    return xs.as_mut_ptr();
}

fn args(xs: Slice<u8>): const u8* {
    return xs.as_ptr(1);
}

fn pick(xs: Slice<u16>): Slice<u16> {
    return xs;
}

fn picked(xs: Slice<u16>): const u16* {
    let p = pick(xs).as_ptr();
    return p;
}

fn main(): i32 {
    return 0;
}
""",
}
# D-P3.218: `xs.as_ptr()` / `xs.as_mut_ptr()` on a view (a local, a path or a call
# result) is a PointerMethod over the dereferenced view, `const T*` / `T*`; as_mut_ptr
# needs a SliceMut, neither takes arguments.
BODY_VIEW_PTR_WANT = ['as_mut_ptr() needs a SliceMut<T>; use as_ptr()', 'as_ptr() takes no arguments']
BODY_VIEW_PTR_BODIES = 7
BODY_VIEW_PTR_FAILED = 2
BODY_VIEW_PTR_LINES = ['e 30 "as_ptr" 65..76 "const u8*"', 'e 30 "as_mut_ptr" 131..146 "u32*"',
                       'e 30 "as_ptr" 406..423 "const u16*"']
BODY_OWNER_DEREF_FILES = {
    "main.cx": """module main;

fn read(o: own i32): i32 {
    let x = *o;
    return x;
}

fn make(): own i32 {
    return new i32(5);
}

fn fresh(): i32 {
    return *make();
}

fn write(o: own i32): i32 {
    var p = move o;
    *p = 3;
    return *p;
}

fn fixed(o: own i32) {
    *o = 4;
}

fn main(): i32 {
    return fresh();
}
""",
}
# D-P3.219: `*o` of an `own T` is checker.cpp's dereference_one over o: the node takes
# o's span and no text, a call result is held in a Temporary first, and the place is
# mutable only when o's is (E0104 through an immutable owner parameter).
BODY_OWNER_DEREF_WANT = ['cannot assign through an immutable place']
BODY_OWNER_DEREF_BODIES = 6
BODY_OWNER_DEREF_FAILED = 1
BODY_OWNER_DEREF_LINES = ['e 14 "" 57..58 "i32"', 'e 17 "" 163..169 "own (i32)"', 'e 14 "" 232..233 "i32"']
BODY_IF_EXPR_WANT = ["expected i32, found bool", "an `if` expression arm must end in its value",
                     "or leave with `return`, `break` or a panic",
                     "this `if` expression arm always leaves",
                     "every arm of this `if` expression leaves"]
BODY_IF_EXPR_BODIES = 12
BODY_IF_EXPR_FAILED = 4
# D1121: arms the C++ checker gives the `if` statement form (break / nested control flow /
# a leaving `else if`) punt on the Crux side until the port carries the form.
BODY_IF_EXPR_PUNTS = []
BODY_IF_EXPR_LINES = ['e 21 "if" 52..73 "i32"', 'e 21 "if" 121..167 "u8"',
                      'e 21 "if" 228..301 "i32"', 'e 21 "if" 363..392 "i32"']
BODY_MORE_LINES = ['e 17 "" ','e 4 "moved" ', 'e 27 "len" ', 'e 24 "" ', 'e 25 "" ',
                   's 1 "g" "u8[2][3]"', 's 1 "r" "&(main.Point)"']


def types_parity(cruxc, work, name, files, want, tails=(), std_want=()):
    """`check` of project `name` under both frontends: same diagnostics (exit 1), the Crux
    `crux-types-3` dump equals the C++ one, no project unit (or unit tail) unsupported but the
    named signature `tails` still carried (P3.4b), and it holds every `want` (std units: every
    `std_want`)."""
    project = work / name
    project.mkdir()
    for file, text in files.items():
        (project / file).write_text(text, encoding="utf-8", newline="\r\n")
    dumps, results, bodies_of = {}, {}, {}
    for side in ("cxx", "crux"):
        dump = work / f"types-{name}-{side}.dump"
        dump.unlink(missing_ok=True)
        results[side] = run([cruxc, "check", project / "main.cx", f"--frontend={side}",
                             "--cache-root", work / (f"cache-{name}-" + side)], project,
                            CRUX_INTERNAL_DUMP=f"types:{dump}")
        dumps[side], bodies_of[side] = types_text(dump)
    check(results["cxx"].returncode == 1 and results["crux"].returncode == 1 and
          results["cxx"].stderr == results["crux"].stderr,
          f"types {name}: same diagnostics both sides", results["crux"])
    bodies, heads = dumps["crux"]
    check(bodies != [] and set(heads) == {"crux"} and set(dumps["cxx"][1]) == {"cxx"},
          f"types {name}: both sides dump, headed by their checker")
    crux_text, cxx_text = "".join(bodies), "".join(dumps["cxx"][0])
    check(units_agree(crux_text, cxx_text, tails), f"types {name}: crux dump == cxx dump")
    text = "".join(b for u, b in dump_units(crux_text) if not u.startswith("std"))
    text = re.sub(r"(?m)^  unsupported-tail (%s)\n" % "|".join(tails), "", text) if tails else text
    missing = [w for w in want if w not in text]
    check(not missing and " unsupported " not in text and "unsupported-tail" not in text,
          f"types {name}: sample covers {missing or want}")
    std_text = "".join(b for u, b in dump_units(crux_text) if u.startswith("std"))
    std_missing = [w for w in std_want if w not in std_text]
    check(not std_missing, f"types {name}: std units cover {std_missing or std_want}")
    return bodies_of


PACKAGE_LIB = """module lib;

pub struct Thing {
    x: i32;
}

pub interface Named {
    fn name(self: &Self): i32;
}
"""

PACKAGE_MAIN = """module main;

import common;

pub interface Show {
    fn show(self: &Self): i32;
}

common::Thing impl Show;

pub struct Local impl common::Named {
    x: i32;
}

fn main(): i32 {
    return 0;
}
"""


def package_display(crux, work):
    """P3.4b s8 L2 (D-P3.47): a two-package project checks the same under both frontends; the
    facts carry the package spellings, so a dependency's `p_<id>.lib.Thing` reads
    `common::lib::Thing` and the entry package's `p_<id>.main.Local` reads `main::Local`."""
    root = work / "package-display"
    for name, entry, text in (("common", "src/lib.cx", PACKAGE_LIB),
                              ("app", "src/main.cx", PACKAGE_MAIN)):
        (root / name / "src").mkdir(parents=True)
        (root / name / entry).write_text(text, encoding="utf-8")
        deps = '\n[dependencies]\ncommon = { path = "../common" }\n' if name == "app" else ""
        (root / name / "crux.toml").write_text(
            f'[package]\nname = "{name}"\nversion = "0.1.0"\nentry = "{entry}"\n{deps}',
            encoding="utf-8")
    manifest = root / "app" / "crux.toml"
    fetched = run([crux, "fetch", "--manifest-path", manifest, "--offline"], root)
    check(fetched.returncode == 0, "package-display: fetch", fetched)
    texts, results = {}, {}
    for side in ("cxx", "crux"):
        dump = work / f"types-package-display-{side}.dump"
        dump.unlink(missing_ok=True)
        results[side] = run([crux, "check", "--manifest-path", manifest], root,
                            CRUX_FRONTEND=side, CRUX_INTERNAL_DUMP=f"types:{dump}")
        (bodies, heads), _ = types_text(dump)
        texts[side] = "".join(bodies)
    check(results["cxx"].returncode == 1 and
          results["cxx"].stdout + results["cxx"].stderr ==
          results["crux"].stdout + results["crux"].stderr,
          "package-display: same diagnostics both sides", results["crux"])
    crux_text = texts["crux"]
    want = ["\"common::lib::Thing impl Show is missing method 'show'\"",
            "\"main::Local impl common.Named is missing method 'name'"]
    missing = [w for w in want if w not in crux_text]
    check(crux_text != "" and crux_text == texts["cxx"] and not missing and
          "unsupported" not in crux_text,
          f"package-display: crux dump == cxx dump, covers {missing or want}")


def types_text(dump):
    """A types dump as resolve_text reads it, its `bodies` blocks (P3.4a carry (c)) split off:
    (([block], [frontend]), bodies text)."""
    if not dump.exists():
        return ([], []), ""
    blocks = re.split(r"(?m)^file ", dump.read_text(encoding="utf-8"))[1:]
    plain = [b for b in blocks if b.split("\n", 1)[0].split(" ")[-2:-1] != ["bodies"]]
    bodies = "".join(b.split("\n", 1)[1] for b in blocks if b not in plain)
    return ([b.split("\n", 1)[1] for b in plain],
            [b.split("\n", 1)[0].rpartition(" ")[2] for b in plain]), bodies


def body_parity(cruxc, work):
    """P3.4a carry (c) c2 (compiler/src/check/body.cx): every body of the sample checks under
    the Crux port (none unsupported), its `crux-bodies-1` unit equals the C++ one (typed trees,
    widening casts, compound assigns; each failing body's first diagnostic) and it holds every
    ported diagnostic."""
    bodies = types_parity(cruxc, work, "bodies", BODY_FILES, [])
    crux_units = dict(dump_units(bodies["crux"]))
    cxx_units = dict(dump_units(bodies["cxx"]))
    main = crux_units.get("main", "")
    check(main != "" and main == cxx_units.get("main"), "bodies: crux unit == cxx unit")
    check(" unsupported" not in main and " skipped" not in main and
          main.count("\n  body ") == 34 and main.count(" failed\n") == 31,
          "bodies: 34 bodies, 31 failed, none unsupported / skipped")
    missing = [w for w in BODY_WANT if w not in main]
    check(not missing, f"bodies: sample covers {missing or BODY_WANT}")
    for line in ('e 7 "" ', 'e 18 "" ', 's 3 "" "i64"', 'e 6 "<<" ', 'e 5 "-" '):
        check(line in main, f"bodies: tree holds {line!r}")
    # c3: recorded non-scalar signatures (refs, pointers), methods, `never` fns.
    sig = types_parity(cruxc, work, "bodies-sig", BODY_SIG_FILES, [])
    main = dict(dump_units(sig["crux"])).get("main", "")
    check(main != "" and main == dict(dump_units(sig["cxx"])).get("main"),
          "bodies-sig: crux unit == cxx unit")
    # `place` (E0106 `a + 1 = 2`) is a parse error, so both sides skip its body.
    check(" unsupported" not in main and main.count("\n  body ") == 26 and
          main.count(" failed\n") == 12 and 'body "place" skipped' in main and
          'body "ends"\n' in main and 'body "fields"\n' in main and
          'body "borrows"\n' in main and 'body "guarded"\n' in main and
          'body "ufcs"\n' in main,
          "bodies-sig: 26 bodies, 12 failed, place skipped, none unsupported")
    missing = [w for w in BODY_SIG_WANT if w not in main]
    check(not missing, f"bodies-sig: sample covers {missing or BODY_SIG_WANT}")
    for line in ('s 1 "t" "&(main.Point)"', 's 1 "r" "u8*"', 'body "Point.keep"',
                 'e 4 "twice" ', 'e 4 "quit" ', 'e 9 "x" ', 'e 14 "" ', 'e 3 "q" ',
                 'e 13 "&mut" ', 'e 14 "*" ', 's 1 "r" "&(main.Point)"',
                 'e 4 "Point.keep" '):
        check(line in main, f"bodies-sig: tree holds {line!r}")
    # c3 rest (D-P3.79..): method calls + receivers, array len, its own project.
    calls = types_parity(cruxc, work, "bodies-call", BODY_CALL_FILES, [])
    main = dict(dump_units(calls["crux"])).get("main", "")
    check(main != "" and main == dict(dump_units(calls["cxx"])).get("main"),
          "bodies-call: crux unit == cxx unit")
    check(" unsupported" not in main and main.count("\n  body ") == BODY_CALL_BODIES and
          main.count(" failed\n") == BODY_CALL_FAILED,
          f"bodies-call: {BODY_CALL_BODIES} bodies, {BODY_CALL_FAILED} failed, none unsupported")
    missing = [w for w in BODY_CALL_WANT if w not in main]
    check(not missing, f"bodies-call: sample covers {missing or BODY_CALL_WANT}")
    for line in BODY_CALL_LINES:
        check(line in main, f"bodies-call: tree holds {line!r}")
    body_project(cruxc, work, "bodies-more", BODY_MORE_FILES, BODY_MORE_BODIES, BODY_MORE_FAILED,
                 BODY_MORE_WANT, BODY_MORE_LINES)
    body_project(cruxc, work, "bodies-opt", BODY_OPT_FILES, BODY_OPT_BODIES, BODY_OPT_FAILED,
                 BODY_OPT_WANT, BODY_OPT_LINES)
    body_project(cruxc, work, "bodies-result", BODY_RESULT_FILES, BODY_RESULT_BODIES,
                 BODY_RESULT_FAILED, BODY_RESULT_WANT, BODY_RESULT_LINES)
    body_project(cruxc, work, "bodies-module", BODY_MODULE_FILES, BODY_MODULE_BODIES,
                 BODY_MODULE_FAILED, BODY_MODULE_WANT, BODY_MODULE_LINES)
    body_project(cruxc, work, "bodies-member", BODY_MEMBER_FILES, BODY_MEMBER_BODIES,
                 BODY_MEMBER_FAILED, BODY_MEMBER_WANT, BODY_MEMBER_LINES)
    body_project(cruxc, work, "bodies-match", BODY_MATCH_FILES, BODY_MATCH_BODIES,
                 BODY_MATCH_FAILED, BODY_MATCH_WANT, BODY_MATCH_LINES)
    body_project(cruxc, work, "bodies-range", BODY_RANGE_FILES, BODY_RANGE_BODIES,
                 BODY_RANGE_FAILED, BODY_RANGE_WANT, BODY_RANGE_LINES)
    body_project(cruxc, work, "bodies-generic", BODY_GENERIC_FILES, BODY_GENERIC_BODIES,
                 BODY_GENERIC_FAILED, BODY_GENERIC_WANT, BODY_GENERIC_LINES)
    body_project(cruxc, work, "bodies-generic-fn", BODY_GENERIC_FN_FILES, BODY_GENERIC_FN_BODIES,
                 BODY_GENERIC_FN_FAILED, BODY_GENERIC_FN_WANT, BODY_GENERIC_FN_LINES)
    body_project(cruxc, work, "bodies-member-expr", BODY_MEMBER_EXPR_FILES,
                 BODY_MEMBER_EXPR_BODIES, BODY_MEMBER_EXPR_FAILED, BODY_MEMBER_EXPR_WANT,
                 BODY_MEMBER_EXPR_LINES)
    body_project(cruxc, work, "bodies-constant", BODY_CONSTANT_FILES, BODY_CONSTANT_BODIES,
                 BODY_CONSTANT_FAILED, BODY_CONSTANT_WANT, BODY_CONSTANT_LINES)
    body_project(cruxc, work, "bodies-scope-bound", BODY_SCOPE_BOUND_FILES,
                 BODY_SCOPE_BOUND_BODIES, BODY_SCOPE_BOUND_FAILED, BODY_SCOPE_BOUND_WANT,
                 BODY_SCOPE_BOUND_LINES)
    body_project(cruxc, work, "bodies-static", BODY_STATIC_FILES, BODY_STATIC_BODIES,
                 BODY_STATIC_FAILED, BODY_STATIC_WANT, BODY_STATIC_LINES)
    body_project(cruxc, work, "bodies-on-type", BODY_ON_TYPE_FILES, BODY_ON_TYPE_BODIES,
                 BODY_ON_TYPE_FAILED, BODY_ON_TYPE_WANT, BODY_ON_TYPE_LINES)
    body_project(cruxc, work, "bodies-if-expr", BODY_IF_EXPR_FILES, BODY_IF_EXPR_BODIES,
                 BODY_IF_EXPR_FAILED, BODY_IF_EXPR_WANT, BODY_IF_EXPR_LINES, BODY_IF_EXPR_PUNTS)
    body_project(cruxc, work, "bodies-try-wrap", BODY_TRY_WRAP_FILES, BODY_TRY_WRAP_BODIES,
                 BODY_TRY_WRAP_FAILED, BODY_TRY_WRAP_WANT, BODY_TRY_WRAP_LINES)
    body_project(cruxc, work, "bodies-index-op", BODY_INDEX_OP_FILES, BODY_INDEX_OP_BODIES,
                 BODY_INDEX_OP_FAILED, BODY_INDEX_OP_WANT, BODY_INDEX_OP_LINES)
    body_project(cruxc, work, "bodies-interp", BODY_INTERP_FILES, BODY_INTERP_BODIES,
                 BODY_INTERP_FAILED, BODY_INTERP_WANT, BODY_INTERP_LINES)
    body_project(cruxc, work, "bodies-raw", BODY_RAW_FILES, BODY_RAW_BODIES, BODY_RAW_FAILED,
                 BODY_RAW_WANT, BODY_RAW_LINES)
    body_project(cruxc, work, "bodies-memory", BODY_MEMORY_FILES, BODY_MEMORY_BODIES,
                 BODY_MEMORY_FAILED, BODY_MEMORY_WANT, BODY_MEMORY_LINES)
    body_project(cruxc, work, "bodies-instance", BODY_INSTANCE_FILES, BODY_INSTANCE_BODIES,
                 BODY_INSTANCE_FAILED, BODY_INSTANCE_WANT, BODY_INSTANCE_LINES)
    body_project(cruxc, work, "bodies-c-scalar", BODY_C_SCALAR_FILES, BODY_C_SCALAR_BODIES,
                 BODY_C_SCALAR_FAILED, BODY_C_SCALAR_WANT, BODY_C_SCALAR_LINES)
    body_project(cruxc, work, "bodies-result-match", BODY_RESULT_MATCH_FILES, BODY_RESULT_MATCH_BODIES,
                 BODY_RESULT_MATCH_FAILED, BODY_RESULT_MATCH_WANT, BODY_RESULT_MATCH_LINES)
    body_project(cruxc, work, "bodies-alias-instance", BODY_ALIAS_INSTANCE_FILES, BODY_ALIAS_INSTANCE_BODIES,
                 BODY_ALIAS_INSTANCE_FAILED, BODY_ALIAS_INSTANCE_WANT, BODY_ALIAS_INSTANCE_LINES)
    body_project(cruxc, work, "bodies-written-type", BODY_WRITTEN_TYPE_FILES, BODY_WRITTEN_TYPE_BODIES,
                 BODY_WRITTEN_TYPE_FAILED, BODY_WRITTEN_TYPE_WANT, BODY_WRITTEN_TYPE_LINES)
    body_project(cruxc, work, "bodies-layout", BODY_LAYOUT_FILES, BODY_LAYOUT_BODIES,
                 BODY_LAYOUT_FAILED, BODY_LAYOUT_WANT, BODY_LAYOUT_LINES)
    body_project(cruxc, work, "bodies-pointer-method", BODY_POINTER_METHOD_FILES,
                 BODY_POINTER_METHOD_BODIES, BODY_POINTER_METHOD_FAILED,
                 BODY_POINTER_METHOD_WANT, BODY_POINTER_METHOD_LINES)
    body_project(cruxc, work, "bodies-forget-zeroed", BODY_FORGET_ZEROED_FILES,
                 BODY_FORGET_ZEROED_BODIES, BODY_FORGET_ZEROED_FAILED,
                 BODY_FORGET_ZEROED_WANT, BODY_FORGET_ZEROED_LINES)
    body_project(cruxc, work, "bodies-spelled", BODY_SPELLED_FILES,
                 BODY_SPELLED_BODIES, BODY_SPELLED_FAILED,
                 BODY_SPELLED_WANT, BODY_SPELLED_LINES)
    body_project(cruxc, work, "bodies-deref", BODY_DEREF_FILES, BODY_DEREF_BODIES,
                 BODY_DEREF_FAILED, BODY_DEREF_WANT, BODY_DEREF_LINES)
    body_project(cruxc, work, "bodies-byte-view", BODY_BYTE_VIEW_FILES,
                 BODY_BYTE_VIEW_BODIES, BODY_BYTE_VIEW_FAILED,
                 BODY_BYTE_VIEW_WANT, BODY_BYTE_VIEW_LINES)
    std_body_project(cruxc, work, "bodies-reflect", BODY_REFLECT_FILES, BODY_REFLECT_BODIES,
                     BODY_REFLECT_FAILED, BODY_REFLECT_WANT, BODY_REFLECT_STD)
    body_project(cruxc, work, "bodies-assert", BODY_ASSERT_FILES, BODY_ASSERT_BODIES,
                 BODY_ASSERT_FAILED, BODY_ASSERT_WANT, BODY_ASSERT_LINES)
    body_project(cruxc, work, "bodies-const", BODY_CONST_FILES, BODY_CONST_BODIES,
                 BODY_CONST_FAILED, BODY_CONST_WANT, BODY_CONST_LINES)
    body_project(cruxc, work, "bodies-sealed", BODY_SEALED_FILES, BODY_SEALED_BODIES,
                 BODY_SEALED_FAILED, BODY_SEALED_WANT, BODY_SEALED_LINES, BODY_SEALED_PUNTS)
    body_project(cruxc, work, "bodies-member-hint", BODY_MEMBER_HINT_FILES,
                 BODY_MEMBER_HINT_BODIES, BODY_MEMBER_HINT_FAILED, BODY_MEMBER_HINT_WANT,
                 BODY_MEMBER_HINT_LINES)
    body_project(cruxc, work, "bodies-compare", BODY_COMPARE_FILES, BODY_COMPARE_BODIES,
                 BODY_COMPARE_FAILED, BODY_COMPARE_WANT, BODY_COMPARE_LINES)
    body_project(cruxc, work, "bodies-builtin", BODY_BUILTIN_FILES, BODY_BUILTIN_BODIES,
                 BODY_BUILTIN_FAILED, BODY_BUILTIN_WANT, BODY_BUILTIN_LINES)
    body_project(cruxc, work, "bodies-wide", BODY_WIDE_FILES, BODY_WIDE_BODIES,
                 BODY_WIDE_FAILED, BODY_WIDE_WANT, BODY_WIDE_LINES, BODY_WIDE_PUNTS)
    body_project(cruxc, work, "bodies-view-ptr", BODY_VIEW_PTR_FILES, BODY_VIEW_PTR_BODIES,
                 BODY_VIEW_PTR_FAILED, BODY_VIEW_PTR_WANT, BODY_VIEW_PTR_LINES)
    body_project(cruxc, work, "bodies-owner-deref", BODY_OWNER_DEREF_FILES, BODY_OWNER_DEREF_BODIES,
                 BODY_OWNER_DEREF_FAILED, BODY_OWNER_DEREF_WANT, BODY_OWNER_DEREF_LINES)


def std_body_project(cruxc, work, name, files, bodies, failed, want, std_bodies):
    """body_project for a project whose std imports' signature dumps still differ (std.reflect):
    only the bodies blocks compare. The main unit checks as body_project's does, and each
    `(unit, fn)` of `std_bodies` checks (not unsupported) with the C++ body's lines."""
    project = work / name
    project.mkdir()
    for file, text in files.items():
        (project / file).write_text(text, encoding="utf-8", newline="\r\n")
    texts, results = {}, {}
    for side in ("cxx", "crux"):
        dump = work / f"types-{name}-{side}.dump"
        dump.unlink(missing_ok=True)
        results[side] = run([cruxc, "check", project / "main.cx", f"--frontend={side}",
                             "--cache-root", work / (f"cache-{name}-" + side)], project,
                            CRUX_INTERNAL_DUMP=f"types:{dump}")
        texts[side] = dict(dump_units(types_text(dump)[1]))
    check(results["cxx"].returncode == 1 and results["crux"].stderr == results["cxx"].stderr,
          f"{name}: same diagnostics both sides", results["crux"])
    main = texts["crux"].get("main", "")
    check(main != "" and main == texts["cxx"].get("main"), f"{name}: crux unit == cxx unit")
    check(" unsupported" not in main and main.count("\n  body ") == bodies and
          main.count(" failed\n") == failed,
          f"{name}: {bodies} bodies, {failed} failed, none unsupported")
    missing = [w for w in want if w not in main]
    check(not missing, f"{name}: sample covers {missing or want}")
    for unit, fn in std_bodies:
        blocks = []
        for side in ("crux", "cxx"):
            text = texts[side].get(unit, "")
            at = text.find(f'\n  body "{fn}"')
            end = text.find("\n  body ", at + 1) if at >= 0 else -1
            blocks.append(text[at:end if end >= 0 else len(text)] if at >= 0 else "")
        check(blocks[0] != "" and blocks[0] == blocks[1] and "unsupported" not in blocks[0],
              f"{name}: {unit} body {fn} checks as the C++ one")


def body_project(cruxc, work, name, files, bodies, failed, want, lines, punts=()):
    """Project `name` checks the same under both frontends, every body in reach (none
    unsupported but the `punts` (body, reason) pairs, frontend_diff's counted skips),
    `bodies` bodies of which `failed` fail, and the main unit holds every `want` message and
    every dump line in `lines`."""
    result = types_parity(cruxc, work, name, files, [])
    main = dict(dump_units(result["crux"])).get("main", "")
    cxx_main = splice_punts(main, dict(dump_units(result["cxx"])).get("main", ""), punts)
    check(main != "" and main == cxx_main, f"{name}: crux unit == cxx unit")
    check(main.count(" unsupported") == len(punts) and main.count("\n  body ") == bodies and
          main.count(" failed\n") == failed,
          f"{name}: {bodies} bodies, {failed} failed, unsupported only {list(punts)}")
    missing = [w for w in want if w not in main]
    check(not missing, f"{name}: sample covers {missing or want}")
    for line in lines:
        check(line in main, f"{name}: tree holds {line!r}")


def splice_punts(crux_main, cxx_main, punts):
    """`cxx_main` with the section of each `punts` (body, reason) the Crux unit punts as
    `body "<name>" unsupported <reason>` replaced by that Crux section."""
    pattern = r"(?m)^(?=  body \")"
    crux = {part.split('"', 2)[1]: part for part in re.split(pattern, crux_main)
            if part.startswith("  body ")}
    out = []
    for part in re.split(pattern, cxx_main):
        body = part.split('"', 2)[1] if part.startswith("  body ") else None
        mine = crux.get(body, "")
        if any(body == b and mine.startswith(f'  body "{b}" unsupported {r}\n')
               for b, r in punts):
            part = mine
        out.append(part)
    return "".join(out)


def dump_units(text):
    """A types dump split at its `unit` lines: [(name, block)], the header first as ("", ...)."""
    parts = re.split(r"(?m)^(?=unit \d+ )", text)
    return [(part.split('"', 2)[1] if part.startswith("unit ") else "", part) for part in parts]


def units_agree(crux_text, cxx_text, tails):
    """Unit by unit, as frontend_diff reads them: equal, or the Crux unit stops at an
    `unsupported-tail` line and the C++ unit starts with everything before it. A std unit may
    tail on any reason (frontend_diff's tail counts track std coverage); a project unit only
    on one of `tails`."""
    crux_units, cxx_units = dump_units(crux_text), dump_units(cxx_text)
    if [u for u, _ in crux_units] != [u for u, _ in cxx_units]:
        return False
    for (unit, crux_block), (_, cxx_block) in zip(crux_units, cxx_units):
        head, tail, reason = crux_block.partition("  unsupported-tail ")
        allowed = unit.startswith("std") or reason.strip() in tails
        if not (crux_block == cxx_block or (tail and allowed and cxx_block.startswith(head))):
            return False
    return True


def crux_checker(cruxc, work):
    """P3.4a checker part 1 (compiler/src/check/declare.cx): the declare pass over duplicates,
    placeholders' namespace, struct / enum traits, lang items, type / fn generics (module alias,
    builtin shadow), owner generics adopted by `fn P.get`, interface members, C symbols (runtime
    prefix, cross-module duplicate, generic) sets what the C++ one does (`crux-types-2` dump)."""
    want = ['struct "S" "void" - - 1 0', 'struct "R" "main.R" 1 0 0 0', 'struct "L" "main.L" 0 1',
            'struct "V" "main.V" 1 0 1 0', 'fn "P.get" "crux_fn_main$P.get" 0 0 1 "T"',
            "named like the module alias", "shadows a builtin type", "duplicate interface member",
            "conflicts with the Crux runtime", "also declared in module main",
            "cannot be generic", 'const "K" "crux_const_main$K" 0 0']
    types_parity(cruxc, work, "check", CHECK_FILES, want)
    # P3.4a carry: conformance statements (desugar_statements), bounded members (owner bounds)
    # and marker overrides (register_marker_overrides over the unit's source text).
    for name, (text, want) in CARRY_FILES.items():
        types_parity(cruxc, work, name, {"main.cx": text}, want, S7_TAILS)
    types_parity(cruxc, work, "bounds", BOUNDS_FILES, [
        'generics struct "Plainly" 0', 'bound "T" 0 1 0 0 0 100', 'bound "U" 1 0 0 0 0 100',
        'bound "W" 0 0 1 1 0 -', '"main.Show" "util.Eq2" "util.Ord2"',
        'generics enum "Choice" 0', 'generics struct "Twice" 1', "duplicate bound 'Copy'",
        "cannot have a default", "needs its signature", "'Linear' is not a bound",
        "both Plain and Linear", "unknown interface 'Missing'", "needs its type argument(s)"])
    types_parity(cruxc, work, "bounds-display", BOUNDS_DISPLAY_FILES, [
        "unknown interface 'nomod::Eq2'", "unknown interface 'util::Nope' in the bounds of 'T'",
        "interface 'util::Secret' is private to module util",
        "interface Show takes 0 type argument(s), 1 given",
        "interface util::Eq2 takes 0 type argument(s), 2 given",
        "bound util::Pair3 needs its type argument(s): write `T: util::Pair3<..>`",
        "duplicate bound 'util::Eq2'", '"crux_fn_main$V.util::Mul2<f32>.mul"',
        "'util::NotI' is not an interface", 'generics struct "Scaled" 0',
        'bound "U" 0 0 0 0 0 - "util.Mul2" "main.Show"', "interface type arguments are types"],
        S7_TAILS)
    # P3.4b s3: the field loops' resolved field types and diagnostics.
    types_parity(cruxc, work, "fields", FIELDS_FILES, [
        'fields struct "Ok" 0', 'field "c" "i32*?"', 'field "t" "&mut (main.Ok)"', 'field "e" "Result<i32,util.Err>"',
        'field "g" "const i32*"', 'fields enum "RefEvent" 0', 'variant "seen"',
        "declare `ref enum`", "duplicate field 'a'",
        "a ref struct can only be a field of another ref struct",
        "borrowed references can only be stored in ref struct fields",
        "struct fields cannot have type void", "c opaque type 'Handle'",
        "an enum requires at least one variant", "duplicate enum variant 'a'",
        "enum payload fields cannot have type void", 'fields struct "Dup" 1'])
    # P3.4b s5: instances and aliases in field types.
    types_parity(cruxc, work, "instances", INSTANCE_FILES, [
        'field "p" "main.Pair<i32, bool>"', 'field "q" "main.Pair<u8, u8>"',
        'field "b" "std.collection.array_list.ArrayList<u8>"', 'field "n" "main.Pair<main.Pair<u8, u8>, T>?"',
        'field "m" "main.Maybe<T>"', 'field "l" "main.List<i32>"', 'field "u" "util.Cell<T>"',
        'field "w" "util.Cell<u64>"', 'field "r" "main.Handle*"', "takes 2 type argument(s), got 1",
        "takes a type, not a constant", "a type argument must be a value type",
        "generic type arguments are parsed but not checked yet",
        "generic type alias 'Twin' needs type arguments", "type 'util.Secret' is private",
        "type alias 'util.Hidden' is private", "c opaque type 'Handle'",
        'field "t" "((i32, bool), main.Pair<u8, T>)?"', 'field "r" "(&(i32), u8)"',
        "a ref struct can only be a field of another ref struct", "tuple elements must be value types"])
    types_parity(cruxc, work, "instance-bounds", INSTANCE_BOUND_FILES, [
        'fields struct "Good" 0', 'field "f" "main.Scaled<F>"', 'field "h" "main.Need<main.Pair<W, W>>?"',
        "type U does not implement Copy, required by the bound of 'T' in Need: `U` has no `U: Copy` bound",
        "does not implement Plain, required by the bound of 'T' in Flat: `U` has no `U: Plain` bound",
        "`U` has no `U: Share` bound", "`U` has no `U: Transfer` bound",
        "type U does not implement Show, required by the bound of 'T' in Shown",
        "type U does not implement Scale<f32>, required by the bound of 'T' in Scaled",
        "required by the bound of 'T' in Twin", "type U does not implement Key, required by the bound of 'T' in Keyed",
        'fields enum "Later" 1',
        "generic type arguments cannot be borrowed references: type &i32 borrows, but 'A' in 'Pair' does not admit borrowed types (declare `<ref A>`)",
        "type Slice<i32> borrows", "type (&mut main::Pair<i32, u8>, u8) borrows",
        "type main::Token is linear, but 'A' in 'Pair' does not admit linear types (declare `<linear A>`)",
        "type own U? is linear"])
    types_parity(cruxc, work, "lang", LANG_FILES, [
        'field "a" "std.string.view.StringView"', 'field "b" "std.string.view.StringView"',
        'field "c" "std.ffi.cstr.CStr"', 'fields struct "Owned" 1',
        "a ref struct can only be a field of another ref struct"])
    # P3.4b s4: fn signatures (bounds, parameter / result types, method and borrow rules).
    types_parity(cruxc, work, "sigs", SIGS_FILES, [
        'sig "plain" 0', 'param "y" "&mut (main.S)"', 'result "i32?" 0', 'bound "T" 1 0 0 0 0 100',
        'param "self" "&(main.S)"', 'param "self" "&(main.Pair<A, B>)"', 'result "void" 1',
        'param "self" "main.Mode"', 'sig "both" 0', "parameters cannot have type void",
        "a reference to a ref struct is supported only as a whole parameter type",
        "returning a reference to a ref struct is not supported yet",
        "field and method names cannot collide",
        "methods must be defined on a type in its defining module",
        "self must be the defining type or a reference to it",
        "'from' requires a borrowed result", "ambiguous returned borrow; specify 'from NAME'",
        "a returned borrow requires a borrowed input",
        "a mutable returned borrow requires an exclusive input",
        "'from' must name a borrowed input", "'from' names an input more than once",
        'sig "c_ok" 0', 'param "q" "const u8*"', 'sig "c_null" 0', 'param "q" "(const u8*)?"',
        "native type 'bool' cannot be exposed in a C signature; use `c_bool`",
        "native type 'char' cannot be exposed in a C signature; use C scalars",
        "interface has no associated type 'Missing'", "arrays of Self in interfaces are not implemented",
        'interface "Items" 0 0', "invalid array length arithmetic: division by zero"])
    types_parity(cruxc, work, "destructors", DESTRUCTOR_FILES, [
        'sig "$drop.S" 0', 'param "self" "&mut (main.S)"', 'sig "$drop.Holder" 0',
        'param "self" "&mut (main.Holder<T>)"', 'param "self" "&mut (main.E)"',
        'param "self" "&mut (main.Opt<T>)"', 'sig "$drop.Bad" 1',
        "a destructor requires exactly self: &mut Extra", "a destructor requires exactly self: &mut Var",
        "a destructor requires exactly self: &mut Named", "a destructor requires exactly self: &mut Pair",
        "destructors must name a struct or enum in their defining module"])
    # Instances' mutable_borrows before Phases::traits: struct / enum unsettled, tuples settled.
    types_parity(cruxc, work, "mutable-borrow", MUTABLE_FILES, [
        'sig "lend" 0', 'result "main.Lend<T>" 0', 'sig "lend_shared" 0', 'sig "made" 0',
        'sig "tup" 0', 'sig "tup_shared" 1', 'sig "tup_none" 1',
        "a mutable returned borrow requires an exclusive input",
        "a returned borrow requires a borrowed input"])
    # Sealed built-in owners adopt `T` (view / optional) and refuse outside shipped std.
    types_parity(cruxc, work, "sealed", SEALED_FILES, [
        'sig "Slice.first_or" 1', 'sig "Option.or_else" 1', 'sig "u32.twice" 1', 'sig "main" 0',
        "methods on the built-in type Slice are sealed (only std defines them); write a free function `fn first_or(..)` instead",
        "methods on the built-in type Option are sealed", "methods on the built-in type u32 are sealed"])
    # The sealed arena carriers' results: a ref struct's referent, fresh under a shared loan.
    types_parity(cruxc, work, "arena-carriers", ARENA_FILES, [
        'sig "main" 0', 'sig "broken" 1', "unknown type 'Nope'"], std_want=[
        'sig "Arena.create" 0', 'result "&mut (T)" 0', 'sig "Arena.try_create" 0',
        'sig "ArenaList.get" 0'])
    # A target-gated fn's signature checks as any other (inactive ones never reach the checker).
    types_parity(cruxc, work, "target-gated", TARGET_FILES, [
        'sig "pick" 0', 'result "i32" 0', 'sig "gated" 1', "parameters cannot have type void"])
    # Target C scalars resolve to their fixed-width type (format 4 target word); other c_ names
    # resolve as written.
    types_parity(cruxc, work, "c-scalars", C_SCALAR_FILES, [
        'sig "f" 0', 'param "x" "i32"', 'param "z" "bool"', 'param "x" "usize[2]"',
        'param "t" "main.c_thing"', 'result "u64" 0', 'sig "bad" 1', "unknown type 'c_nope'"])
    # Statement members and `from p.field` returned borrows (frontend-crux.md P3.4b s4 sig-member).
    types_parity(cruxc, work, "members", MEMBER_FILES, [
        'sig "u16.show" 0', 'param "self" "&(u16)"', 'sig "U16.show" 1', 'sig "util.Cell.show" 0',
        'param "self" "&(util.Cell)"', 'sig "util.Other.show" 1', 'sig "util.Fld.show" 1',
        'sig "pick" 0', 'result "&(i32)" 0', 'sig "grab" 0', 'sig "bad1" 1', 'sig "bad3" 1',
        "impls for a generic type of another module are not implemented",
        "method 'show' is already defined for u16 (another conformance)",
        "already defined for util::Other (inherent, field or another conformance)",
        "already defined for util::Fld (inherent, field or another conformance)",
        "'from' field 'zz' is not a ref struct field", "'from' must name a borrowed field",
        "a mutable returned borrow requires an exclusive input"], S7_TAILS)
    types_parity(cruxc, work, "closure-bounds", CLOSURE_FILES, [
        'sig "apply" 0', 'bound "F" 0 0 0 0 0 011', 'bound "F" 0 0 1 0 0 011', 'bound "F" 0 0 0 1 0 -',
        'sig "through" 0', 'sig "keep" 1', "returning a reference to a ref struct is not supported yet",
        "unknown type 'Nope'", "a closure bound 'Fn' combined with other bounds is not implemented",
        "bound 'Fn' needs its signature: write `F: Fn(A): R`"])
    types_parity(cruxc, work, "globals", GLOBALS_FILES, [
        'storage "COUNT" 0 "crux_static_main$COUNT" "i32" 0', 'storage "HELD" 1', 'storage "TWICE" 1',
        'storage "lanes" 0 "lanes" "i32[4]" 0', 'storage "maybe" 0 "maybe" "(const u8*)?" 0',
        'storage "flag_c" 0 "flag_c" "bool" 0', 'storage "renamed" 0 "real_sym" "u32" 0',
        'storage "imported" 0 "imported" "i64" 1', 'storage "twin_sym" 0 "twin_sym" "i32" 0',
        "a ref struct cannot be stored in a static", "borrowed references cannot be stored in a static",
        "duplicate module item 'TWICE'", "type 'bool' cannot be the type of C storage",
        "type 'char' cannot be", "tuple type '(i32, u8)' cannot be C storage; use a `c struct`",
        "type '&i32' cannot be", "type 'main::S' cannot be", "unknown type 'Nope'",
        "a C global needs a plain ASCII C identifier as its name; '9bad'",
        "C symbol 'crux_mine' conflicts with the Crux runtime",
        "duplicate C symbol 'shared_sym' (also declared in module main)"])
    types_parity(cruxc, work, "lengths", LENGTH_FILES, [
        'field "a" "u8[4]"', 'field "b" "u8[9]"', 'field "c" "u8[3]"', 'field "d" "u8[2]"',
        'field "h" "u16[16]"', 'param "x" "u8[4]"', 'result "u8[5]" 0', 'fields struct "Div" 1',
        "invalid array length arithmetic: division by zero",
        "invalid array length arithmetic: negative result", "unknown constant 'Missing' in array length",
        "array length must be a constant expression of integer literals, const names and + - * /"])
    types_parity(cruxc, work, "directives", DIRECTIVE_FILES, [
        'fields struct "Aligned" 0', 'field "bytes" "u8[52]"', 'field "low" "u8"', 'field "on" "bool"',
        'field "wide" "u32"', "@layout::bits(9) on field 'a' of type u8 needs a width from 1 to 8",
        "@layout::bits needs an integer field type; field 'a' has type f32",
        "'@layout::align' on a bitfield field is not modelled yet (H3.3b)"])
    types_parity(cruxc, work, "c-layout", C_LAYOUT_FILES, [
        'fields struct "Point" 0', 'field "y" "f32"', 'field "bytes" "u8[4]"', 'fields struct "Holder" 0',
        'field "grid"', "a c union needs at least one member (C)",
        "c struct field 'flag' has type bool, which has no C layout", "c struct field 'n' has type ",
        "c struct field 't' has tuple type (i32, u8); use a `c struct`",
        "@layout::bits attaches to fields of struct, c struct"])
    types_parity(cruxc, work, "fn-pointers", FN_POINTER_FILES, [
        'field "run" "fn(i32,u8):i32"', 'field "done" "fn()"', 'field "start" "extern C fn(void*):u32"',
        'field "maybe" "(extern C fn(i32):i32)?"', 'field "many" "(fn():i32)[2]"',
        'field "nested" "fn(fn(i32):i32):bool"', 'field "owned" "own (fn():u8)"',
        'field "print" "extern C fn(const u8*,...):i32"', 'field "on" "extern C fn(i32)"',
        'param "f" "&(fn():u8)"', 'param "cb" "extern C fn(void*):u32"',
        'storage "HOOK" 0 "crux_static_main$HOOK" "(extern C fn(i32))?" 0',
        "c struct field 'f' has type fn(i32), which has no C layout",
        "a function pointer parameter must be a value type",
        "native type 'bool' cannot be exposed in a C function pointer type",
        "native type 'char' cannot be exposed", "native type '&(i32)' cannot be exposed",
        "tuple type '(i32, u8)' cannot be exposed in a C function pointer type; use a `c struct`",
        "C function pointer types over generic parameters are not implemented",
        "a function pointer returning a borrow is not implemented (R4d d3 closures)"])
    types_parity(cruxc, work, "distinct-generic-c", DISTINCT_FILES, [
        'fields struct "Handle" 0\n    field "repr" "u32"', 'field "repr" "main.Handle"',
        'field "h" "main.Handle"', 'field "w" "main.Wrapped"', 'field "vtbl" "V"',
        'field "value" "T"', 'field "o" "main.Object<u32, u8>*"',
        "c struct field 'f' has type main::Flag, which has no C layout",
        "c struct field 'o' has type main::Object<u32, u8>, which has no C layout",
        "c struct field 'n' has type main::Native<u32>, which has no C layout",
        "a c union cannot be generic", "a generic c struct takes no layout annotations or bit-fields"])
    types_parity(cruxc, work, "dyn-references", DYN_FILES, [
        'field "a" "&(main.Show)"', 'field "b" "&mut (main.Show)"', 'field "c" "&(util.Shape)"',
        'field "d" "&(util.Shape)"', 'field "e" "&(main.Show)?"', 'field "f" "&(Fn(i32):i32)"',
        'field "g" "&mut (FnMut(u8))"', 'field "h" "&(Fn())"', 'field "once" "own (FnOnce():u32)"',
        'field "many" "own (Fn(i32,bool):i64)"', 'param "s" "&(main.Show)"',
        "borrowed references can only be stored in ref struct fields",
        "`&FnOnce(..)` is not implemented", "interface 'util.Hidden' is private to module util",
        "a reference to generic interface 'util.Gen' (dynamic dispatch) is not implemented",
        "a reference to generic interface 'Show' (dynamic dispatch) is not implemented",
        "a function pointer returning a borrow is not implemented",
        "c struct field 'f' has type own Fn(i32): i32, which has no C layout"])
    types_parity(cruxc, work, "c-records-by-value", C_RECORD_FILES, [
        'sig "take_point" 0\n    param "p" "main.Point"\n    result "main.Point" 0',
        'param "n" "main.Nested"', 'param "m" "main.Mode"', 'param "w" "util.Word"',
        "native type 'util::Flag' cannot be exposed in a C signature",
        "c struct 'main::Empty' has size zero and cannot pass by value in a C signature",
        "c struct 'main::Hollow' has size zero", "native type 'main::Wide' cannot be exposed",
        "native type 'main::Native' cannot be exposed", "native type 'main::Color' cannot be exposed",
        "tuple type '(i32, u8)' cannot be exposed in a C signature; use a `c struct`"])
    types_parity(cruxc, work, "projections", PROJECTION_FILES, [
        'field "output" "O.Output?"', 'param "o" "O.Output"', 'param "v" "O.View"',
        'result "O.Output" 0', 'param "t" "&(main.Task<O>)"',
        "type Self.View borrows, but 'T' in 'Maybe' does not admit borrowed types",
        "type parameter 'Self' has no associated type 'Nope'",
        "type parameter 'T' has no associated type 'Missing': no interface in its bounds declares `type Missing;`"])
    types_parity(cruxc, work, "wraps-variants", WRAPS_FILES, [
        'variant "io"\n      field "cause" "main.ReadError"', 'field "cause" "main.WriteError"',
        'variant "a"\n      field "cause" "E"',
        "variants 'a' and 'b' both wrap main::ReadError",
        "`wraps` needs a nominal error type; main::ReadError? (tuple, optional",
        "a variant wrapping type parameter E must be the enum's only `wraps` variant"])
    types_parity(cruxc, work, "async-signatures", ASYNC_FILES, [
        'sig "tick" 0\n    param "n" "&(i32)"\n    param "m" "&mut (u8)"\n    result "i32" 0',
        'sig "plain_from" 1', "'from' requires a borrowed result"])
    types_parity(cruxc, work, "simd-types", SIMD_FILES, [
        'field "quad" "Simd<f32, 4>"', 'field "wide" "Simd<i32, 8>"',
        'param "b" "Simd<f32, 4>"', 'result "Simd<u8, 16>" 0',
        "Simd lane type must be an integer, float, f16 or bf16 type, found bool",
        "Simd lane count must be 1 to 64 (D-H7.1), found 65"])
    types_parity(cruxc, work, "qualified-members", QUALIFIED_FILES, [
        'sig "u32.show" 0', 'param "self" "&(u32)"', 'sig "i64.show" 1',
        "'i64.Show.show' is not a requirement of a conformance of i64 (qualifier names no conformance statement here)"], S7_TAILS)
    types_parity(cruxc, work, "list-conformances", CONFORM_FILES, [
        "conform list 0", "conform list 1",
        "is missing method 'area'; define `fn Empty.area`",
        "'area' does not match the signature Area requires (after Self = main::Wrong)",
        "'area' is required by Named and Area with incompatible signatures",
        "'area' implements public interface Area for a public type, so it must be 'pub'",
        "interface Area is already declared for",
        "unknown interface 'Missing'",
        "interface Raw is an unsafe interface",
        "'unsafe' marks only a conformance to an unsafe interface"])
    types_parity(cruxc, work, "statement-conformances", STATEMENT_FILES, [
        "conform statement 0", "conform statement 1",
        "interface Show is already implemented for u32",
        "name the primitive 'u32'", "name the type by its module path",
        "conformance util::Far impl util.Tag must be in the module defining one of its parts",
        "'extra' is not a requirement of Show",
        "'show' does not match the signature Show requires (after Self = util::Bad)",
        "util::Empty impl Show is missing method 'show'",
        "interface Raw is an unsafe interface",
        "'show' implements public interface Show for a public type, so it must be 'pub'"])
    types_parity(cruxc, work, "assoc-definitions", ASSOC_FILES, [
        "assoc 0", "assoc 1", "conform statement 0",
        "util::Pt impl Iter is missing associated type 'Item'",
        "'Zap' is not an associated type of Iter",
        "'Extra' is not an associated type of any interface Count declares",
        "duplicate associated type 'Item'",
        "associated type 'Item' is declared by several conformances of Two",
        "associated type 'Item' is owned (`type Item;`), so it cannot be borrowed",
        "main::NoItem impl Iter is missing associated type 'Item'; add `type NoItem.Item = ..;`",
        "'next' does not match the signature Iter requires (after Self = main::Bad)"])
    types_parity(cruxc, work, "generic-conformances", GENERIC_CONFORM_FILES, [
        "conform list 0", "conform list 1", "assoc 0",
        "'show' does not match the signature Show requires (after Self = main::Wrong<T>)",
        "main::Lost<T> impl Show is missing method 'show'",
        "'show' implements public interface Show for a public type, so it must be 'pub'",
        "'next' does not match the signature Iter requires (after Self = main::Pair<A, B>)"])
    types_parity(cruxc, work, "lending-conformances", LENDING_FILES, [
        "conform list 0", "conform list 1",
        "a `ref type` result borrows only the loans `self` holds, not `self` itself"])
    types_parity(cruxc, work, "interface-arguments", INTERFACE_ARGS_FILES, [
        "conform list 0", "conform list 1",
        "interface Into takes 1 type argument(s), 2 given",
        "interface Into takes 1 type argument(s), 0 given",
        "interface Into is already declared for main::G",
        "'into' is required by Into and Into with incompatible signatures for main::A",
        "'into' does not match the signature Into requires (after Self = main::B)",
        "'scale' does not match the signature Scale requires (after Self = main::W)"])
    types_parity(cruxc, work, "qualified-list-members", QUALIFIED_LIST_FILES, [
        "conform list 0", "conform list 1",
        "'show' does not match the signature Show requires (after Self = main::B)",
        "'B.Into<u8>.into' is not a requirement of a conformance of B (qualifier names no listed conformance)"])
    types_parity(cruxc, work, "associated-consts", CONSTS_FILES, [
        "conform statement 0", "conform list 0",
        "u32 impl Typed is missing associated constant 'K'; add `const u32.K: u64 = ..;`",
        "main::A impl Sized is missing associated constant 'N'; add `const A.N: u32 = ..;`",
        "associated constant 'N' is declared by both Sized and Wide, which B implements",
        "associated constant 'C.K' has type u32, but main::C impl Typed requires u64"])
    types_parity(cruxc, work, "qualified-associated-types", ASSOC_QUALIFIED_FILES, [
        "conform list 0", "assoc 0",
        "'Item' is not an associated type of interface Source as declared for B",
        "associated type 'Item' is declared by several conformances of C; qualify: type C.I<A>.Item",
        "'get' does not match the signature Source requires (after Self = main::A)",
        "main::C impl Source is missing method 'get'; define `fn C.get`"])
    types_parity(cruxc, work, "conditional-conformances", CONDITIONAL_FILES, [
        "conform list 0", "conform list 1",
        "a conditional conformance bound is an interface; marker and closure bounds are not implemented here",
        "a bounded member cannot implement Show.show for every instance; make the conformance conditional: `Pair<T: Same> impl Show;`"])
    types_parity(cruxc, work, "instance-interface-argument", INSTANCE_ARG_FILES, [
        "conform list 1", "'into' does not match the signature Into requires (after Self = main::H)"])
    types_parity(cruxc, work, "instance-requests", INSTANCE_REQUEST_FILES, [
        "requests 7",
        "type i32 does not implement Show, required by the bound of 'T' in Shown\"",
        "required by the bound of 'T' in Twin: `own i32` is an owner (it moves)",
        "add `struct Bare impl main::Show` and `fn Bare.show(..)`"])
    types_parity(cruxc, work, "late-checks", LATE_FILES, [
        "conform list 0",
        "'M' is not an associated constant of an interface this module's conformances of 'A' declare",
        "'K' is not an associated constant of an interface this module's conformances of 'B' declare",
        "diag E0611 ", "C symbol 'free_it' is declared with a different signature in module main"])
    types_parity(cruxc, work, "fn-registry", REGISTRY_FILES, [
        "\"'static_assert' is reserved for static assertions\"\n  sig \"twice\" 0\n",
        "  sig \"static_assert\" 1\n"])
    types_parity(cruxc, work, "owner-fn-bound", OWNER_FN_FILES, [
        "sig \"S.call\" 1\n", "sig \"T.twice\" 1\n",
        "\"bound 'Fn' needs its signature: write `F: Fn(A): R`\"",
        "\"bound 'FnOnce' needs its signature: write `H: FnOnce(A): R`\""])
    types_parity(cruxc, work, "foreign-consts", FOREIGN_CONSTS_FILES, [
        "conform list 0",
        "main::A impl lib.Sized is missing associated constant 'W'; add `const A.W: u64 = ..;`",
        "associated constant 'B.N' has type u64, but main::B impl lib.Sized requires u32",
        "'Z' is not an associated constant of an interface this module's conformances of 'D' declare"])
    types_parity(cruxc, work, "assoc-bounds", ASSOC_BOUND_FILES, [
        "unknown interface 'Nope' in the bounds of 'Raw'",
        "duplicate bound 'Device'",
        "associated type 'Dev' of Rhi is `bool`, which does not implement Device (its bound in the interface)",
        "is `main::Wrap<T>`, which does not implement Device",
        "associated type 'Item' of Far is `i64`, which does not implement Tag"])
    types_parity(cruxc, work, "assoc-self", ASSOC_SELF_FILES, [
        "diag E0102 57..88 \"interface has no associated type 'Item'\"",
        "diag E0102 157..158 \"interface has no associated type 'Item'\"",
        "'two' does not match the signature Pair requires (after Self = main::C)",
        "diag E0102 253..254"])
    types_parity(cruxc, work, "qualified-order", QUALIFIED_ORDER_FILES, [
        "diag E0413 377..443 \"'A.Into<bool>.into' is not a requirement",
        "diag E0413 447..508 \"'A.Into<i32>.into' is not a requirement",
        "'A.Into<u8>.into' is not a requirement of a conformance of A (qualifier names no listed conformance)"])
    types_parity(cruxc, work, "target-conformances", TARGET_CONFORM_FILES, [
        "conform list 1",
        "E0412"])
    types_parity(cruxc, work, "ref-bounds", REF_BOUND_FILES, [
        "type &main::Q does not implement Named",
        "type &main::P does not implement Built"])
    types_parity(cruxc, work, "foreign-const-types", FOREIGN_CONST_TYPES_FILES, [
        "requires geo::Unit",
        "add `const C.UNIT: Unit = ..;`"])
    types_parity(cruxc, work, "bound-defaults", BOUND_DEFAULT_FILES, [
        "type main::B does not implement Conv"])
    types_parity(cruxc, work, "conditional-requests", CONDITIONAL_REQUEST_FILES, [
        "type main::Box<main::No> does not implement Show"])
    types_parity(cruxc, work, "tuple-bound", TUPLE_BOUND_FILES, [
        "type (i32, u8) does not implement Pick<i32>, required by the bound of 'T' in G; add "
        "`struct (i32, u8) impl main::Pick` and `fn (i32, u8).pick(..)`",
    ])
    types_parity(cruxc, work, "builtin-output", BUILTIN_OUTPUT_FILES, [
        "type f32 does not implement BitAnd, required by the bound of 'T' in B",
    ])
    types_parity(cruxc, work, "conform-output", CONFORM_OUTPUT_FILES, [
        "type main::Y cannot stand for 'T' in M: its Mul<f32>.Output is main::W",
        "type main::V cannot stand for 'T' in N: its Neg.Output is main::W",
        "type main::G<i32> cannot stand for 'T' in N: its Neg.Output is main::W",
    ])
    types_parity(cruxc, work, "marker-args", MARKER_ARG_FILES, [
        "type bool does not implement Plain, required by the bound of 'T' in P: `bool` has only 2",
        "in P: its element `char` bit patterns",
        "type u8* does not implement Share, required by the bound of 'T' in S: `u8*` is a raw",
        "in X: its error `i8*` is a raw pointer",
        "type u16* does not implement ReloadSafe, required by the bound of 'T' in R: `u16*` is a raw",
    ])
    types_parity(cruxc, work, "compound-self", COMPOUND_SELF_FILES, [
        "diag E0102 53..85 \"interface has no associated type 'Item'\"",
        "diag E0102 158..159 \"interface has no associated type 'Item'\"",
        "'bad' does not match the signature Wrong requires (after Self = main::W)",
    ])
    types_parity(cruxc, work, "later-poison", LATER_POISON_FILES, [
        'sig "f" 1', 'sig "g" 1', 'sig "h" 1',
        "a ref struct can only be a field of another ref struct",
    ])
    types_parity(cruxc, work, "enum-hint", ENUM_HINT_FILES, [
        "in N; add `enum Opt<i32> impl main::Show` and `fn Opt<i32>.show(..)`",
        "in N; add `enum A> impl main::Show` and `fn A>.show(..)`",
    ])
    types_parity(cruxc, work, "plain-nominal", PLAIN_NOMINAL_FILES, [
        "in P: padding at offset 4 (4 bytes before field `f`)",
        "type main::Tr does not implement Plain, required by the bound of 'T' in P: padding at offset 5 (3 trailing bytes)",
        "in P: field `a: bool`: `bool` has only 2 valid bit patterns",
        "in P: `main::D` has a destructor",
        "in P: `main::E` is not a struct of Plain fields",
        "in P: `main::U` is a c union (members overlap)",
        "in P: field `b: main::B`: padding at offset 1 (3 bytes before field `b`)",
        "in S: `main::Q.p: u8*` -> `u8*` is a raw pointer",
        "in X: `main::Qn.q: main::Q` -> `main::Q.p: u8*` -> `u8*` is a raw pointer",
        "in R2: `main::Rf` carries borrows or closure state",
    ])
    types_parity(cruxc, work, "reload-safe", RELOAD_SAFE_FILES, [
        "duplicate bound 'ReloadSafe'",
        "a conditional conformance bound is an interface; marker and closure bounds are not implemented here",
        "type U does not implement ReloadSafe, required by the bound of 'T' in Slot: `U` has no `U: ReloadSafe` bound"])
    types_parity(cruxc, work, "c-fn-records", C_FN_RECORD_FILES, [
        "native type 'main::Native' cannot be exposed in a C function pointer type",
        "native type 'main::Pick' cannot be exposed in a C function pointer type",
        "native type 'main::Ratio' cannot be exposed in a C function pointer type"])
    types_parity(cruxc, work, "later-records", LATER_RECORD_FILES, [
        "native type 'main::Native' cannot be exposed in a C signature"])
    types_parity(cruxc, work, "index-pair-output", INDEX_PAIR_FILES, [
        "conform list 0",
        "'index_mut' does not match the signature ops.IndexMut requires (after Self = main::V)"])
    body_parity(cruxc, work)
    hello = work / "hello.cx"
    result = run([cruxc, "check", hello, "--frontend=crux"], work,
                 CRUX_INTERNAL_FRONTEND_SELFTEST="check")
    check(result.returncode == 0 and "cxfront selftest check: ok" in result.stderr,
          "selftest check (cxf_check facts + arena bounds)", result)
    borrow_parity(cruxc, work)
    borrow_move_parity(cruxc, work)
    borrow_loan_parity(cruxc, work)
    borrow_slice3_parity(cruxc, work)
    borrow_slice4_parity(cruxc, work)
    borrow_calls_parity(cruxc, work)
    borrow_views_parity(cruxc, work)
    borrow_raw_views_parity(cruxc, work)
    borrow_casts_parity(cruxc, work)
    borrow_ref_structs_parity(cruxc, work)
    borrow_fixture_parity(cruxc, work, "carried", BORROW_CARRIED_FILES, BORROW_CARRIED_FNS)


# P3.5 B0-B1: one fn per construct for the borrow dump (both sides' CFGs; C++ side work + diags,
# Crux side unsupported): match statement + guard, value match, if let / else, labeled break,
# continue, `try`, `never` call, `defer`, while / for.
BORROW_FILES = {
    "main.cx": """module main;

struct P {
    x: i32;
}

fn read(p: &P): i32 {
    return p.x;
}

fn bump(p: &mut P) {
    p.x += 1;
}

fn conflict(p: &mut P): i32 {
    let a = &p.x;
    bump(p);
    return *a;
}

fn looped(p: &mut P, n: i32): i32 {
    var total: i32 = 0;
    for (var i: i32 = 0; i < n; i += 1) {
        bump(p);
        total += p.x;
    }
    return total;
}

fn branch(p: &mut P, c: bool): i32 {
    if (c) {
        return p.x + 1;
    }
    bump(p);
    return p.x;
}

enum E {
    none,
    count { value: i32 },
}

fn matched(e: &E): i32 {
    var total: i32 = 0;
    match e {
        .none => { total = 1; }
        .count { value } if *value > 3 => { total = *value; }
        .count { value } => { total = *value + 1; }
    }
    return total;
}

fn valued(e: &E): i32 {
    return match e {
        .none => 0,
        .count { value } => *value,
    };
}

fn half(n: i32): i32? {
    if (n > 0) {
        return n / 2;
    }
    return null;
}

fn bound(n: i32): i32 {
    if let h = half(n) {
        return h;
    } else {
        return 0;
    }
}

fn jumps(n: i32): i32 {
    var total: i32 = 0;
    outer: while (true) {
        var i: i32 = 0;
        while (i < n) {
            i += 1;
            if (i == 2) {
                continue;
            }
            if (i > 5) {
                break outer;
            }
            total += i;
        }
        break;
    }
    return total;
}

enum Fail {
    bad,
}

fn may(v: bool): i32 fails Fail {
    if (v) {
        return ok(1);
    }
    return err(.bad);
}

fn tried(v: bool): i32 fails Fail {
    let a = try may(v);
    return ok(a + 1);
}

fn stop(): never {
    while (true) {}
}

fn deferred(p: &mut P): i32 {
    var q = P { x: 0 };
    defer bump(&mut q);
    if (p.x < 0) {
        stop();
    }
    for (var i: i32 = 0; i < 3; i += 1) {
        q.x += i;
    }
    return p.x;
}

// P3.5 B2 / B3: referents (D769, through copies), a ref struct with a drop that reads its loan
// (K20 drop uses), `=` kills vs compound assignment, a borrowed `if let` / `match` scrutinee, a
// projected assignment target (A), a wide live set (the hashed `in` form).
ref struct G {
    b: &i32;
}

drop fn G(self: &mut G) { }

fn chained(p: &mut P): i32 {
    var n: i32 = 1;
    let r = &n;
    let rr = &r;
    let r2 = rr;
    var q: &i32 = &p.x;
    q = &n;
    p.x = **r2 + *q;
    n += 1;
    return p.x;
}

fn guarded(x: &i32, o: &i32?): i32 {
    let g = G { b: x };
    if let v = o {
        return *v + *g.b;
    }
    return *g.b;
}

fn wide(a: i32): i32 {
    var s0 = a; var s1 = a; var s2 = a; var s3 = a; var s4 = a; var s5 = a;
    var s6 = a; var s7 = a; var s8 = a; var s9 = a; var t0 = a; var t1 = a;
    var t2 = a; var t3 = a; var t4 = a; var t5 = a; var t6 = a; var t7 = a;
    let r0 = &s0; let r1 = &s1; let r2 = &s2; let r3 = &s3; let r4 = &s4; let r5 = &s5;
    let r6 = &s6; let r7 = &s7; let r8 = &s8; let r9 = &s9; let u0 = &t0; let u1 = &t1;
    let u2 = &t2; let u3 = &t3; let u4 = &t4; let u5 = &t5; let u6 = &t6; let u7 = &t7;
    var total: i32 = 0;
    while (total < 100) {
        total += *r0 + *r1 + *r2 + *r3 + *r4 + *r5 + *r6 + *r7 + *r8 + *r9;
        total += *u0 + *u1 + *u2 + *u3 + *u4 + *u5 + *u6 + *u7;
    }
    return total;
}

fn main(): i32 {
    var p = P { x: 1 };
    bump(&mut p);
    let e = E.count { value: 4 };
    // A text literal loads std.string.view, whose fns are checked before this unit's.
    let s = "hi";
    return read(&p) + looped(&mut p, 2) + branch(&mut p, true) + matched(&e) + valued(&e) +
           bound(4) + jumps(3) + deferred(&mut p);
}
""",
}
BORROW_FNS = ("read", "bump", "conflict", "looped", "branch", "matched", "valued", "half", "bound",
              "jumps", "may", "tried", "stop", "deferred", "$drop.G", "chained", "guarded", "wide", "main")


def borrow_sections(text):
    """The `  fn` sections of a borrow dump: {name line: [its lines]}."""
    out, at = {}, None
    for line in text.splitlines():
        if line.startswith("  fn "):
            at = out.setdefault(line, [])
        elif at is not None and line.startswith("    "):
            at.append(line)
        else:
            at = None
    return out


def borrow_verdicts(names, mine, theirs):
    """P3.5 B1-B4: per fn its CFG lines match C++; then either a `    unsupported <reason>` punt
    for the work / diag lines, or (B4, a checked body) `    work -` plus the C++ diag / related
    lines. {name: "checked" | "unsupported"}."""
    tail = ("    work ", "    diag ", "      related ", "    unsupported ")
    out = {}
    for name in names:
        want = [line for line in theirs.get(name, []) if not line.startswith(tail)]
        cfg = [line for line in mine.get(name, []) if not line.startswith(tail)]
        check(cfg == want and len(cfg) > 3 and cfg[0].startswith("    forward "),
              f"borrow {name}: the CFG lines match C++ (crux {cfg!r} cxx {want!r})")
        rest = [line for line in mine.get(name, []) if line.startswith(tail)]
        if len(rest) == 1 and rest[0].startswith("    unsupported ") and \
                rest[0] != "    unsupported not-ported":
            out[name] = "unsupported"
            continue
        cxx = ["    work -" if line.startswith("    work ") else line
               for line in theirs.get(name, []) if line.startswith(tail)]
        check(rest == cxx and rest[:1] == ["    work -"],
              f"borrow {name}: checked, the work / diag lines match C++ (crux {rest!r} cxx {cxx!r})")
        out[name] = "checked"
    return out


# P3.5 B4: one loan-free fn per move verdict (E0201 + "moved here", E0203 on an incoming path,
# a loop back edge, a member place, a short-circuit right operand), and accepted reinit / copy.
BORROW_MOVE_FILES = {
    "main.cx": """module main;

struct D {
    value: i32;
}

drop fn D(self: &mut D) {}

fn take(d: D) {}

fn keep(d: D): bool {
    return true;
}

fn twice() {
    let d: D = {value: 1};
    take(move d);
    take(move d);
}

fn maybe(c: bool) {
    let d: D = {value: 1};
    if (c) {
        take(move d);
    }
    take(move d);
}

fn looped(n: i32) {
    let d: D = {value: 1};
    var i = 0;
    while (i < n) {
        take(move d);
        i += 1;
    }
}

fn field() {
    let d: D = {value: 1};
    take(move d);
    let v = d.value;
}

fn short(c: bool) {
    let d: D = {value: 1};
    if (c && keep(move d)) {
        return;
    }
    take(move d);
}

fn reset(c: bool): i32 {
    var d: D = {value: 1};
    take(move d);
    d = {value: 2};
    var n = d.value;
    if (c || n > 1) {
        n += 1;
    }
    take(move d);
    return n;
}

fn main(): i32 {
    twice();
    maybe(true);
    looped(2);
    field();
    short(false);
    return reset(true);
}
""",
}
BORROW_MOVE_FNS = {"twice": "E0201", "maybe": "E0203", "looped": "E0203", "field": "E0201",
                   "short": "E0203", "reset": None, "main": None}


def borrow_move_parity(cruxc, work):
    """P3.5 B4: the Crux forward pass on loan-free bodies: each fn is checked (not a punt) and its
    first diagnostic, related note included, is the C++ one."""
    project = work / "borrow-moves"
    project.mkdir()
    for file, text in BORROW_MOVE_FILES.items():
        (project / file).write_text(text, encoding="utf-8")
    texts = {}
    for side in ("cxx", "crux"):
        dump = work / f"borrow-moves-{side}.dump"
        dump.unlink(missing_ok=True)
        result = run([cruxc, "check", project / "main.cx", f"--frontend={side}",
                      "--cache-root", work / f"cache-borrow-moves-{side}"], project,
                     CRUX_INTERNAL_DUMP=f"borrow:{dump}")
        check(result.returncode == 1 and "E0201" in result.stderr,
              f"borrow moves {side}: the use after move is E0201", result)
        texts[side] = dump.read_text(encoding="utf-8") if dump.exists() else ""
    mine, theirs = borrow_sections(texts["crux"]), borrow_sections(texts["cxx"])
    names = [f'  fn "crux_fn_main${n}"' for n in BORROW_MOVE_FNS]
    verdicts = borrow_verdicts(names, mine, theirs)
    for fn, code in BORROW_MOVE_FNS.items():
        name = f'  fn "crux_fn_main${fn}"'
        diags = [line for line in mine.get(name, []) if line.startswith("    diag ")]
        related = [line for line in mine.get(name, []) if line.startswith("      related ")]
        want = [] if code is None else [f"    diag {code} "]
        check(verdicts.get(name) == "checked" and
              [line[:len("    diag E0000 ")] for line in diags] == want and
              (code is None or related[-1:] and related[-1].endswith(' "moved here"')),
              f"borrow moves {fn}: checked, {code or 'accepted'} ({mine.get(name)!r})")


# P3.5 B4 slice 2: plain-reference loans: a reference param's member read / write, a `&mut`
# argument reborrowed twice, a local loan dead before the write, a live loan's conflict (punted:
# its E0202 names the loan's line:col), a reference stored past its source's scope (E0204).
BORROW_LOAN_FILES = {
    "main.cx": """module main;

struct P {
    x: i32;
    y: i32;
}

fn get(p: &P): i32 {
    return p.x;
}

fn bump(p: &mut P) {
    p.x += 1;
}

fn twice(p: &mut P) {
    bump(p);
    bump(p);
}

fn local(): i32 {
    var q: P = {x: 1, y: 2};
    let r = &q;
    let n = get(r);
    q.x = 3;
    return n + q.x;
}

fn conflict(): i32 {
    var q: P = {x: 1, y: 2};
    let r = &q;
    q.x = 2;
    return get(r);
}

fn escape(c: bool): i32 {
    let a = 1;
    var r = &a;
    if (c) {
        let b = 2;
        r = &b;
    }
    return *r;
}

fn main(): i32 {
    var p: P = {x: 1, y: 2};
    twice(&mut p);
    return get(&p) + local() + conflict() + escape(false);
}
""",
}
BORROW_LOAN_FNS = {"get": None, "bump": None, "twice": None, "local": None, "conflict": "E0202",
                   "escape": "E0204", "main": None}


def borrow_loan_parity(cruxc, work):
    """P3.5 B4 slice 2: the Crux forward pass with loans: each fn is checked with the C++ first
    diagnostic (slice 4: the conflict too, E0202 with its line:col)."""
    project = work / "borrow-loans"
    project.mkdir()
    for file, text in BORROW_LOAN_FILES.items():
        (project / file).write_text(text, encoding="utf-8")
    texts = {}
    for side in ("cxx", "crux"):
        dump = work / f"borrow-loans-{side}.dump"
        dump.unlink(missing_ok=True)
        result = run([cruxc, "check", project / "main.cx", f"--frontend={side}",
                      "--cache-root", work / f"cache-borrow-loans-{side}"], project,
                     CRUX_INTERNAL_DUMP=f"borrow:{dump}")
        check(result.returncode == 1 and "E0202" in result.stderr and "E0204" in result.stderr,
              f"borrow loans {side}: the conflict is E0202, the escape E0204", result)
        texts[side] = dump.read_text(encoding="utf-8") if dump.exists() else ""
    mine, theirs = borrow_sections(texts["crux"]), borrow_sections(texts["cxx"])
    names = [f'  fn "crux_fn_main${n}"' for n in BORROW_LOAN_FNS]
    verdicts = borrow_verdicts(names, mine, theirs)
    for fn, code in BORROW_LOAN_FNS.items():
        name = f'  fn "crux_fn_main${fn}"'
        diags = [line for line in mine.get(name, []) if line.startswith("    diag ")]
        want = [] if code is None else [f"    diag {code} "]
        check(verdicts.get(name) == "checked" and
              [line[:len("    diag E0000 ")] for line in diags] == want,
              f"borrow loans {fn}: checked, {code or 'accepted'} ({mine.get(name)!r})")


# P3.5 B4 slice 3: borrowed returns (verify_return: a `from` input, static text, both E0204s),
# `if let` (present / null / borrowed scrutinee), `??`, `null` / `Present` wraps, array literals,
# element reads / writes / borrows, E0205 / E0206 on noncopyable elements, raw addresses and
# pointer methods.
BORROW_SLICE3_FILES = {
    "main.cx": """module main;

struct P {
    x: i32;
    y: i32;
}

struct D {
    value: i32;
}

drop fn D(self: &mut D) {
}

fn pick(p: &P): &i32 {
    return &p.x;
}

fn first(a: &P, b: &P): &i32 from a, b {
    return &b.y;
}

fn wrong(a: &P, b: &P): &i32 from a {
    return &b.x;
}

fn stray(): &i32 {
    let x = 1;
    return &x;
}

fn opt(c: bool): i32 {
    var o: i32? = null;
    if (c) {
        o = 3;
    }
    if let v = o {
        return v;
    }
    let n = o ?? 4;
    let none: i32? = null;
    if let w = none {
        return w + n;
    }
    return n;
}

fn shared(o: i32?): i32 {
    var m = o;
    if let v = &m {
        return *v;
    }
    if let u = &mut m {
        *u = 2;
    }
    return m ?? 0;
}

fn elems(i: usize): i32 {
    var a: i32[3] = [1, 2, 3];
    a[i] = a[0] + 1;
    let r = &a[1];
    let z: i32[4] = [0; 4];
    return *r + a[2] + z[i];
}

fn copied(i: usize): i32 {
    var ds: D[2] = [{value: 1}, {value: 2}];
    let d = ds[i];
    return d.value;
}

fn moved(i: usize): i32 {
    var ds: D[2] = [{value: 1}, {value: 2}];
    let d = move ds[i];
    return d.value;
}

fn raw(): i32 {
    var x = 1;
    let p = &raw mut x;
    unsafe {
        p.add(0).write(2);
    }
    x += 1;
    return x;
}

fn main(): i32 {
    let p: P = {x: 1, y: 2};
    let n = *pick(&p) + *first(&p, &p) + *wrong(&p, &p);
    return n + opt(true) + shared(null) + elems(0) + copied(0) + moved(0) + raw();
}
""",
}
# `main` (calls with a borrow source) is outside the slice.
BORROW_SLICE3_FNS = {"pick": None, "first": None, "wrong": "E0204", "stray": "E0204",
                     "opt": None, "shared": None, "elems": None, "copied": "E0205", "moved": "E0206",
                     "raw": None}


# P3.5 B4 slice 4: E0202 access conflicts (certain / may wording, the loan's line:col and its
# related notes; a `for` head's note), the access spans (a statement, a name, a member, an
# element, a call argument) and a loop-carried reborrow.
BORROW_SLICE4_FILES = {
    "main.cx": """module main;

struct P {
    x: i32;
    y: i32;
}

fn read(r: &i32): i32 {
    return *r;
}

fn bump(r: &mut i32) {
    *r = *r + 1;
}

fn certain(): i32 {
    var x = 1;
    let r = &mut x;
    x = 2;
    return *r;
}

fn shared_write(): i32 {
    var x = 1;
    let r = &x;
    x = 3;
    return *r;
}

fn maybe(c: bool): i32 {
    var x = 1;
    var y = 2;
    var r = &mut y;
    if (c) {
        r = &mut x;
    }
    let v = x;
    *r = 5;
    return v;
}

fn field(): i32 {
    var p: P = {x: 1, y: 2};
    let r = &mut p.x;
    let z = p.x;
    *r = z;
    return p.y;
}

fn arg(): i32 {
    var x = 1;
    let r = &mut x;
    let n = read(&x);
    bump(r);
    return n;
}

fn element(i: usize): i32 {
    var a: i32[3] = [1, 2, 3];
    let r = &a[0];
    a[i] = 4;
    return *r;
}

fn heads(): i32 {
    var a: i32[3] = [1, 2, 3];
    var t = 0;
    for (v in a) {
        a[0] = *v;
        t = t + *v;
    }
    return t;
}

fn heads_view(): i32 {
    var a: i32[3] = [1, 2, 3];
    var t = 0;
    for (v in &a) {
        a[0] = *v;
        t = t + *v;
    }
    return t;
}

fn carried(n: i32): i32 {
    var x = 1;
    var r = &mut x;
    var i = 0;
    while (i < n) {
        r = &mut x;
        i = i + 1;
    }
    return *r;
}

fn main(): i32 {
    return certain() + shared_write() + maybe(true) + field() + arg() + element(0) + heads() +
           heads_view() + carried(2);
}
""",
}
BORROW_SLICE4_FNS = {"read": None, "bump": None, "certain": "E0202", "shared_write": "E0202",
                     "maybe": "E0202", "field": "E0202", "arg": "E0202", "element": "E0202",
                     "carried": "E0202", "main": None}
BORROW_SLICE4_TEXT = {"certain": "access conflicts with exclusive loan at 18:13",
                      "maybe": "access may conflict: exclusive loan live on a path through 35:13",
                      "element": "access conflicts with shared loan at 60:13"}


# P3.5 B5: plain `from` calls (a borrow_source result): the result's loan below the input's
# referent (held, conflicting, exclusive), a `&mut` reborrow input, a wrong / static source
# (E0204), a loop re-taking the result.
BORROW_CALL_FILES = {
    "main.cx": """module main;

struct P {
    x: i32;
    y: i32;
}

fn pick(p: &P): &i32 {
    return &p.x;
}

fn pick_mut(p: &mut P): &mut i32 {
    return &mut p.y;
}

fn either(a: &P, b: &P): &i32 from a {
    return &a.y;
}

fn chained(p: &P): &i32 {
    return pick(p);
}

fn wrong_source(a: &P, b: &P): &i32 from a {
    return pick(b);
}

fn plain(): i32 {
    let p: P = {x: 1, y: 2};
    let r = pick(&p);
    return *r;
}

fn held(): i32 {
    var p: P = {x: 1, y: 2};
    let r = pick(&p);
    p.x = 3;
    return *r;
}

fn exclusive(): i32 {
    var p: P = {x: 1, y: 2};
    let r = pick_mut(&mut p);
    *r = 4;
    let s = pick_mut(&mut p);
    *s = 5;
    return p.y;
}

fn overlap(): i32 {
    var p: P = {x: 1, y: 2};
    let r = pick_mut(&mut p);
    let n = p.x;
    *r = n;
    return p.y;
}

fn through(q: &mut P): i32 {
    let r = pick_mut(q);
    *r = 1;
    q.x = 2;
    return q.y;
}

fn through_held(q: &mut P): i32 {
    let r = pick_mut(q);
    q.x = 2;
    *r = 1;
    return q.y;
}

fn source_only(c: bool): i32 {
    let a: P = {x: 1, y: 2};
    let b: P = {x: 3, y: 4};
    let r = either(&a, &b);
    return *r;
}

fn escape(): &i32 {
    let p: P = {x: 1, y: 2};
    return pick(&p);
}

fn looped(n: i32): i32 {
    var p: P = {x: 1, y: 2};
    var r = pick(&p);
    var i = 0;
    while (i < n) {
        r = pick(&p);
        i = i + 1;
    }
    return *r;
}

fn main(): i32 {
    var q: P = {x: 1, y: 2};
    return plain() + held() + exclusive() + overlap() + through(&mut q) + through_held(&mut q) +
           source_only(true) + looped(2);
}
""",
}
BORROW_CALL_FNS = {"pick": None, "pick_mut": None, "either": None, "chained": None,
                   "wrong_source": "E0204", "plain": None, "held": "E0202", "exclusive": None,
                   "overlap": "E0202", "through": None, "through_held": "E0202",
                   "source_only": None, "escape": "E0204", "looped": None, "main": None}


def borrow_calls_parity(cruxc, work):
    """P3.5 B5: each plain `from` call fn is checked (not a punt) with the C++ diagnostic."""
    project = work / "borrow-calls"
    project.mkdir()
    for file, text in BORROW_CALL_FILES.items():
        (project / file).write_text(text, encoding="utf-8")
    texts = {}
    for side in ("cxx", "crux"):
        dump = work / f"borrow-calls-{side}.dump"
        dump.unlink(missing_ok=True)
        result = run([cruxc, "check", project / "main.cx", f"--frontend={side}",
                      "--cache-root", work / f"cache-borrow-calls-{side}"], project,
                     CRUX_INTERNAL_DUMP=f"borrow:{dump}")
        check(result.returncode == 1 and "E0202" in result.stderr and "E0204" in result.stderr,
              f"borrow calls {side}: the conflicts are E0202, the escapes E0204", result)
        texts[side] = dump.read_text(encoding="utf-8") if dump.exists() else ""
    mine, theirs = borrow_sections(texts["crux"]), borrow_sections(texts["cxx"])
    names = [f'  fn "crux_fn_main${n}"' for n in BORROW_CALL_FNS]
    verdicts = borrow_verdicts(names, mine, theirs)
    for fn, code in BORROW_CALL_FNS.items():
        name = f'  fn "crux_fn_main${fn}"'
        diags = [line for line in mine.get(name, []) if line.startswith("    diag ")]
        want = [] if code is None else [f"    diag {code} "]
        check(verdicts.get(name) == "checked" and
              [line[:len("    diag E0000 ")] for line in diags] == want,
              f"borrow calls {fn}: checked, {code or 'accepted'} ({mine.get(name)!r})")


# P3.5 B5: subslice views (`a[i..j]`): a shared / `&mut` view of a local, a view through a
# reference (inherited loans) or a `&mut` one (a reborrow), the shared reservation while the
# bounds run, and the `for` heads (a view of the sequence) with their note.
BORROW_VIEW_FILES = {
    "main.cx": """module main;

fn heads(): i32 {
    var a: i32[3] = [1, 2, 3];
    var t = 0;
    for (v in a) {
        a[0] = *v;
        t = t + *v;
    }
    return t;
}

fn heads_view(): i32 {
    var a: i32[3] = [1, 2, 3];
    var t = 0;
    for (v in &a) {
        a[0] = *v;
        t = t + *v;
    }
    return t;
}

fn shared_view(): i32 {
    var a: i32[4] = [1, 2, 3, 4];
    let s = a[1..3];
    return s[0];
}

fn view_held(): i32 {
    var a: i32[4] = [1, 2, 3, 4];
    let s = &a[1..3];
    a[0] = 9;
    return s[0];
}

fn mut_view(): i32 {
    var a: i32[4] = [1, 2, 3, 4];
    let s = &mut a[1..3];
    s[0] = 7;
    return a[1];
}

fn mut_view_held(): i32 {
    var a: i32[4] = [1, 2, 3, 4];
    let s = &mut a[1..3];
    let n = a[0];
    s[0] = n;
    return a[1];
}

fn through(r: &i32[4]): i32 {
    let s = (*r)[1..2];
    return s[0];
}

fn through_mut(r: &mut i32[4]): i32 {
    let s = &mut (*r)[1..2];
    s[0] = 3;
    return r[0];
}

fn through_mut_held(r: &mut i32[4]): i32 {
    let s = &mut (*r)[1..2];
    r[0] = 4;
    s[0] = 3;
    return r[0];
}

fn bump(a: &mut i32[4]): usize {
    a[0] = 1;
    return 2;
}

fn bound_conflict(): i32 {
    var a: i32[4] = [1, 2, 3, 4];
    let s = &a[0..bump(&mut a)];
    return s[0];
}

fn main(): i32 {
    var a: i32[4] = [1, 2, 3, 4];
    return heads() + heads_view() + shared_view() + view_held() + mut_view() + mut_view_held() +
           through(&a) + through_mut(&mut a) + through_mut_held(&mut a) +
           bound_conflict();
}
""",
}
BORROW_VIEW_FNS = {"heads": "E0202", "heads_view": "E0202", "shared_view": None,
                   "view_held": "E0202", "mut_view": None, "mut_view_held": "E0202",
                   "through": None, "through_mut": None, "through_mut_held": "E0202",
                   "bump": None, "bound_conflict": "E0202", "main": None}
BORROW_VIEW_TEXT = {"heads": "access conflicts with shared loan at 6:15",
                    "mut_view_held": "access conflicts with exclusive loan at 45:13",
                    "bound_conflict": "access conflicts with shared loan at 76:13"}


def borrow_views_parity(cruxc, work):
    """P3.5 B5: each subslice / `for` head fn is checked (not a punt) with the C++ diagnostic."""
    project = work / "borrow-views"
    project.mkdir()
    for file, text in BORROW_VIEW_FILES.items():
        (project / file).write_text(text, encoding="utf-8")
    texts = {}
    for side in ("cxx", "crux"):
        dump = work / f"borrow-views-{side}.dump"
        dump.unlink(missing_ok=True)
        result = run([cruxc, "check", project / "main.cx", f"--frontend={side}",
                      "--cache-root", work / f"cache-borrow-views-{side}"], project,
                     CRUX_INTERNAL_DUMP=f"borrow:{dump}")
        check(result.returncode == 1 and "E0202" in result.stderr,
              f"borrow views {side}: the conflicts are E0202", result)
        texts[side] = dump.read_text(encoding="utf-8") if dump.exists() else ""
    mine, theirs = borrow_sections(texts["crux"]), borrow_sections(texts["cxx"])
    names = [f'  fn "crux_fn_main${n}"' for n in BORROW_VIEW_FNS]
    verdicts = borrow_verdicts(names, mine, theirs)
    for fn, code in BORROW_VIEW_FNS.items():
        name = f'  fn "crux_fn_main${fn}"'
        diags = [line for line in mine.get(name, []) if line.startswith("    diag ")]
        want = [] if code is None else [f"    diag {code} "]
        check(verdicts.get(name) == "checked" and
              [line[:len("    diag E0000 ")] for line in diags] == want,
              f"borrow views {fn}: checked, {code or 'accepted'} ({mine.get(name)!r})")
        if fn in BORROW_VIEW_TEXT:
            check(diags[:1] and diags[0].endswith(f'"{BORROW_VIEW_TEXT[fn]}"'),
                  f"borrow views {fn}: {BORROW_VIEW_TEXT[fn]!r} ({diags!r})")


# P3.5 B5: raw views: an anchored `from_raw_parts[_mut](anchor, p, n)` / `bytes_of[_mut](&v)`
# (a reborrow of the anchor's loans), an unanchored `from_raw_parts(p, n)` (a loan on the
# pointer place), `from_raw_parts_split` (sibling views below a split origin) and their
# E0202 / E0204.
BORROW_RAW_VIEW_FILES = {
    "main.cx": """module main;
import std::memory;

struct Buf {
    ptr: i32*;
    count: usize;
}

fn view(b: &Buf): Slice<i32> from b {
    unsafe {
        return Slice.from_raw_parts(b, b.ptr.cast_const(), b.count);
    }
}

fn view_mut(b: &mut Buf): SliceMut<i32> from b {
    let p = b.ptr;
    let n = b.count;
    unsafe {
        return SliceMut.from_raw_parts_mut(b, p, n);
    }
}

fn wrong(a: &Buf, b: &Buf): Slice<i32> from a {
    unsafe {
        return Slice.from_raw_parts(b, b.ptr.cast_const(), b.count);
    }
}

fn unanchored(p: const i32*, n: usize): i32 {
    unsafe {
        let s = Slice.from_raw_parts(p, n);
        return s[0];
    }
}

fn unanchored_escape(p: const i32*, n: usize): Slice<i32> {
    unsafe {
        return Slice.from_raw_parts(p, n);
    }
}

fn bytes(): u8 {
    let w: u32 = 7;
    let b = memory::bytes_of(&w);
    return b[0];
}

fn bytes_held(): u8 {
    var w: u32 = 7;
    let b = memory::bytes_of(&w);
    w = 8;
    return b[0];
}

fn bytes_mut(): u32 {
    var w: u32 = 7;
    let m = memory::bytes_of_mut(&mut w);
    m[0] = 1;
    return w;
}

fn bytes_mut_held(): u32 {
    var w: u32 = 7;
    let m = memory::bytes_of_mut(&mut w);
    let x = w;
    m[0] = 1;
    return x;
}

fn bytes_escape(): Slice<u8> {
    let w: u32 = 7;
    return memory::bytes_of(&w);
}

fn split(view: SliceMut<i32>, head: i32*, tail: i32*, n: usize): i32 {
    unsafe {
        let first = SliceMut.from_raw_parts_split(view, head, 1);
        let rest = SliceMut.from_raw_parts_split(view, tail, n - 1);
        first[0] = rest[0];
        return first[0];
    }
}

fn split_held(view: SliceMut<i32>, head: i32*): i32 {
    unsafe {
        let first = SliceMut.from_raw_parts_split(view, head, 1);
        view[0] = 2;
        first[0] = 1;
        return view[0];
    }
}

fn main(): i32 {
    return bytes() as i32 + bytes_held() as i32 + bytes_mut() as i32 + bytes_mut_held() as i32;
}
""",
}
BORROW_RAW_VIEW_FNS = {"view": None, "view_mut": None, "wrong": "E0204", "unanchored": None,
                       "unanchored_escape": "E0204", "bytes": None, "bytes_held": "E0202",
                       "bytes_mut": None, "bytes_mut_held": "E0202", "bytes_escape": "E0204",
                       "split": None, "split_held": "E0202", "main": None}


def borrow_raw_views_parity(cruxc, work):
    """P3.5 B5: each raw view fn is checked (not a punt) with the C++ diagnostic."""
    project = work / "borrow-raw-views"
    project.mkdir()
    for file, text in BORROW_RAW_VIEW_FILES.items():
        (project / file).write_text(text, encoding="utf-8")
    texts = {}
    for side in ("cxx", "crux"):
        dump = work / f"borrow-raw-views-{side}.dump"
        dump.unlink(missing_ok=True)
        result = run([cruxc, "check", project / "main.cx", f"--frontend={side}",
                      "--cache-root", work / f"cache-borrow-raw-views-{side}"], project,
                     CRUX_INTERNAL_DUMP=f"borrow:{dump}")
        check(result.returncode == 1 and "E0202" in result.stderr and "E0204" in result.stderr,
              f"borrow raw views {side}: the conflicts are E0202, the escapes E0204", result)
        texts[side] = dump.read_text(encoding="utf-8") if dump.exists() else ""
    mine, theirs = borrow_sections(texts["crux"]), borrow_sections(texts["cxx"])
    names = [f'  fn "crux_fn_main${n}"' for n in BORROW_RAW_VIEW_FNS]
    verdicts = borrow_verdicts(names, mine, theirs)
    for fn, code in BORROW_RAW_VIEW_FNS.items():
        name = f'  fn "crux_fn_main${fn}"'
        diags = [line for line in mine.get(name, []) if line.startswith("    diag ")]
        want = [] if code is None else [f"    diag {code} "]
        check(verdicts.get(name) == "checked" and
              [line[:len("    diag E0000 ")] for line in diags] == want,
              f"borrow raw views {fn}: checked, {code or 'accepted'} ({mine.get(name)!r})")


# P3.5 B5: a `&T` -> `&I` cast keeps the operand's loans (held: E0202, returned: E0204).
BORROW_CAST_FILES = {
    "main.cx": """module main;

interface Shape {
    fn area(self: &Self): i32;
}

struct Sq impl Shape {
    s: i32;
}

fn Sq.area(self: &Self): i32 {
    return self.s * self.s;
}

fn total(s: &Shape): i32 {
    return s.area();
}

fn plain(): i32 {
    let q: Sq = {s: 2};
    let r: &Shape = &q;
    return total(r);
}

fn held(): i32 {
    var q: Sq = {s: 2};
    let r: &Shape = &q;
    q.s = 3;
    return total(r);
}

fn escape(): &Shape {
    let q: Sq = {s: 2};
    let r: &Shape = &q;
    return r;
}

fn main(): i32 {
    return plain() + held();
}
""",
}
BORROW_CAST_FNS = {"Sq.area": None, "total": None, "plain": None, "held": "E0202",
                   "escape": "E0204", "main": None}


def borrow_casts_parity(cruxc, work):
    """P3.5 B5: each interface cast fn is checked (not a punt) with the C++ diagnostic."""
    project = work / "borrow-casts"
    project.mkdir()
    for file, text in BORROW_CAST_FILES.items():
        (project / file).write_text(text, encoding="utf-8")
    texts = {}
    for side in ("cxx", "crux"):
        dump = work / f"borrow-casts-{side}.dump"
        dump.unlink(missing_ok=True)
        result = run([cruxc, "check", project / "main.cx", f"--frontend={side}",
                      "--cache-root", work / f"cache-borrow-casts-{side}"], project,
                     CRUX_INTERNAL_DUMP=f"borrow:{dump}")
        check(result.returncode == 1 and "E0202" in result.stderr and "E0204" in result.stderr,
              f"borrow casts {side}: the conflict is E0202, the escape E0204", result)
        texts[side] = dump.read_text(encoding="utf-8") if dump.exists() else ""
    mine, theirs = borrow_sections(texts["crux"]), borrow_sections(texts["cxx"])
    names = [f'  fn "crux_fn_main${n}"' for n in BORROW_CAST_FNS]
    verdicts = borrow_verdicts(names, mine, theirs)
    for fn, code in BORROW_CAST_FNS.items():
        name = f'  fn "crux_fn_main${fn}"'
        diags = [line for line in mine.get(name, []) if line.startswith("    diag ")]
        want = [] if code is None else [f"    diag {code} "]
        check(verdicts.get(name) == "checked" and
              [line[:len("    diag E0000 ")] for line in diags] == want,
              f"borrow casts {fn}: checked, {code or 'accepted'} ({mine.get(name)!r})")


# P3.5 B5 slice 2: ref-struct values (per-reference projections): a ref-struct parameter's loan per
# borrow path, field reads, initializers embedding at a field, call results borrowing per path.
BORROW_REF_STRUCT_FILES = {
    "main.cx": """module main;

ref struct R {
    a: &i32;
    n: i32;
}

ref struct W {
    a: &i32;
    b: &mut i32;
}

fn get(r: R): i32 {
    return *r.a + r.n;
}

fn first(w: W): i32 {
    return *w.a;
}

fn make(a: &i32): R {
    return R{a: a, n: 1};
}

fn fine(): i32 {
    let x: i32 = 1;
    let r: R = {a: &x, n: 2};
    return get(r);
}

fn held(): i32 {
    var x: i32 = 1;
    let r = make(&x);
    x = 2;
    return get(r);
}

fn field(): i32 {
    var x: i32 = 1;
    let r: R = {a: &x, n: 2};
    let p = r.a;
    x = 2;
    return *p;
}

fn both(): i32 {
    let x: i32 = 1;
    var y: i32 = 2;
    let w: W = {a: &x, b: &mut y};
    y = 3;
    return first(w);
}

fn escape(): R {
    let x: i32 = 1;
    return R{a: &x, n: 0};
}

fn main(): i32 {
    return fine() + held() + field() + both();
}
""",
}
BORROW_REF_STRUCT_FNS = {"get": None, "first": None, "make": None, "fine": None, "held": "E0202",
                         "field": "E0202", "both": "E0202", "escape": "E0204", "main": None}


def borrow_ref_structs_parity(cruxc, work):
    """P3.5 B5 slice 2: each ref-struct fn is checked (not a punt) with the C++ diagnostic."""
    project = work / "borrow-ref-structs"
    project.mkdir()
    for file, text in BORROW_REF_STRUCT_FILES.items():
        (project / file).write_text(text, encoding="utf-8")
    texts = {}
    for side in ("cxx", "crux"):
        dump = work / f"borrow-ref-structs-{side}.dump"
        dump.unlink(missing_ok=True)
        result = run([cruxc, "check", project / "main.cx", f"--frontend={side}",
                      "--cache-root", work / f"cache-borrow-ref-structs-{side}"], project,
                     CRUX_INTERNAL_DUMP=f"borrow:{dump}")
        check(result.returncode == 1 and "E0202" in result.stderr and "E0204" in result.stderr,
              f"borrow ref structs {side}: the conflicts are E0202, the escape E0204", result)
        texts[side] = dump.read_text(encoding="utf-8") if dump.exists() else ""
    mine, theirs = borrow_sections(texts["crux"]), borrow_sections(texts["cxx"])
    names = [f'  fn "crux_fn_main${n}"' for n in BORROW_REF_STRUCT_FNS]
    verdicts = borrow_verdicts(names, mine, theirs)
    for fn, code in BORROW_REF_STRUCT_FNS.items():
        name = f'  fn "crux_fn_main${fn}"'
        diags = [line for line in mine.get(name, []) if line.startswith("    diag ")]
        want = [] if code is None else [f"    diag {code} "]
        check(verdicts.get(name) == "checked" and
              [line[:len("    diag E0000 ")] for line in diags] == want,
              f"borrow ref structs {fn}: checked, {code or 'accepted'} ({mine.get(name)!r})")

def borrow_fixture_parity(cruxc, work, tag, files, fns):
    """P3.5 B5+: each fn of `fns` ({name: first diag code or None}) is checked (not a punt) with
    the C++ first diagnostic; the run exits 1 when any fn is rejected."""
    project = work / f"borrow-{tag}"
    project.mkdir()
    for file, text in files.items():
        (project / file).write_text(text, encoding="utf-8", newline="\r\n")
    texts = {}
    codes = {code for code in fns.values() if code}
    for side in ("cxx", "crux"):
        dump = work / f"borrow-{tag}-{side}.dump"
        dump.unlink(missing_ok=True)
        result = run([cruxc, "check", project / "main.cx", f"--frontend={side}",
                      "--cache-root", work / f"cache-borrow-{tag}-{side}"], project,
                     CRUX_INTERNAL_DUMP=f"borrow:{dump}")
        check(result.returncode == (1 if codes else 0) and
              all(code in result.stderr for code in codes),
              f"borrow {tag} {side}: the diagnostics {sorted(codes)!r}", result)
        texts[side] = dump.read_text(encoding="utf-8") if dump.exists() else ""
    mine, theirs = borrow_sections(texts["crux"]), borrow_sections(texts["cxx"])
    names = [f'  fn "crux_fn_main${n}"' for n in fns]
    verdicts = borrow_verdicts(names, mine, theirs)
    for fn, code in fns.items():
        name = f'  fn "crux_fn_main${fn}"'
        diags = [line for line in mine.get(name, []) if line.startswith("    diag ")]
        want = [] if code is None else [f"    diag {code} "]
        check(verdicts.get(name) == "checked" and
              [line[:len("    diag E0000 ")] for line in diags] == want,
              f"borrow {tag} {fn}: checked, {code or 'accepted'} ({mine.get(name)!r})")


# P3.5 B5 slice 2 part 2: `&R` parameters' carried loans (borrowing.cpp `carried_parameters`):
# reads through `(*r).f` / `*rr`, copies, writes beside them, a reborrow conflict, a return.
BORROW_CARRIED_FILES = {
    "main.cx": """module main;

ref struct R {
    a: &i32;
    n: i32;
}

ref struct M {
    a: &mut i32;
    n: i32;
}

fn get(r: &R): i32 {
    return *r.a + r.n;
}

fn copy(r: &R): i32 {
    let p = r.a;
    let q = r;
    return *p + *q.a;
}

fn set(m: &mut M): i32 {
    m.n = 2;
    *m.a = 3;
    return m.n;
}

fn keep(m: &mut M): i32 {
    let p = m.a;
    m.n = 4;
    return *p;
}

fn pass(r: &R): i32 {
    return get(r) + copy(r);
}

fn back(r: &R): &i32 from r {
    return r.a;
}

fn deep(r: &&i32): i32 {
    let p = *r;
    return *p;
}

fn twice(m: &mut M): i32 {
    let p = &mut *m.a;
    let q = &*m.a;
    *p = 1;
    return *q;
}

fn main(): i32 {
    return 0;
}
""",
}
BORROW_CARRIED_FNS = {"get": None, "copy": None, "set": None, "keep": "E0205", "pass": None,
                      "back": None, "deep": None, "twice": "E0202", "main": None}


def borrow_slice4_parity(cruxc, work):
    """P3.5 B4 slice 4: each E0202 conflict fn is checked (not a punt) with the C++ diagnostic,
    message and related notes."""
    project = work / "borrow-slice4"
    project.mkdir()
    for file, text in BORROW_SLICE4_FILES.items():
        (project / file).write_text(text, encoding="utf-8")
    texts = {}
    for side in ("cxx", "crux"):
        dump = work / f"borrow-slice4-{side}.dump"
        dump.unlink(missing_ok=True)
        result = run([cruxc, "check", project / "main.cx", f"--frontend={side}",
                      "--cache-root", work / f"cache-borrow-slice4-{side}"], project,
                     CRUX_INTERNAL_DUMP=f"borrow:{dump}")
        check(result.returncode == 1 and "E0202" in result.stderr,
              f"borrow slice 4 {side}: the conflicts are E0202", result)
        texts[side] = dump.read_text(encoding="utf-8") if dump.exists() else ""
    mine, theirs = borrow_sections(texts["crux"]), borrow_sections(texts["cxx"])
    names = [f'  fn "crux_fn_main${n}"' for n in BORROW_SLICE4_FNS]
    verdicts = borrow_verdicts(names, mine, theirs)
    for fn, code in BORROW_SLICE4_FNS.items():
        name = f'  fn "crux_fn_main${fn}"'
        diags = [line for line in mine.get(name, []) if line.startswith("    diag ")]
        want = [] if code is None else [f"    diag {code} "]
        check(verdicts.get(name) == "checked" and
              [line[:len("    diag E0000 ")] for line in diags] == want,
              f"borrow slice 4 {fn}: checked, {code or 'accepted'} ({mine.get(name)!r})")
        if fn in BORROW_SLICE4_TEXT:
            check(diags[:1] and diags[0].endswith(f'"{BORROW_SLICE4_TEXT[fn]}"'),
                  f"borrow slice 4 {fn}: the message ({diags!r})")
        related = [line for line in mine.get(name, []) if line.startswith("      related ")]
        check(code is None or related[:1] and related[0].endswith(" loan taken here\""),
              f"borrow slice 4 {fn}: the loan note ({related!r})")


def borrow_slice3_parity(cruxc, work):
    """P3.5 B4 slice 3: borrowed returns, `if let`, `??`, optional wraps, elements: each fn is
    checked (not a punt) with the C++ first diagnostic."""
    project = work / "borrow-slice3"
    project.mkdir()
    for file, text in BORROW_SLICE3_FILES.items():
        (project / file).write_text(text, encoding="utf-8")
    texts = {}
    for side in ("cxx", "crux"):
        dump = work / f"borrow-slice3-{side}.dump"
        dump.unlink(missing_ok=True)
        result = run([cruxc, "check", project / "main.cx", f"--frontend={side}",
                      "--cache-root", work / f"cache-borrow-slice3-{side}"], project,
                     CRUX_INTERNAL_DUMP=f"borrow:{dump}")
        check(result.returncode == 1 and "E0204" in result.stderr,
              f"borrow slice 3 {side}: the wrong input is E0204", result)
        texts[side] = dump.read_text(encoding="utf-8") if dump.exists() else ""
    mine, theirs = borrow_sections(texts["crux"]), borrow_sections(texts["cxx"])
    names = [f'  fn "crux_fn_main${n}"' for n in BORROW_SLICE3_FNS]
    verdicts = borrow_verdicts(names, mine, theirs)
    for fn, code in BORROW_SLICE3_FNS.items():
        name = f'  fn "crux_fn_main${fn}"'
        diags = [line for line in mine.get(name, []) if line.startswith("    diag ")]
        want = [] if code is None else [f"    diag {code} "]
        check(verdicts.get(name) == "checked" and
              [line[:len("    diag E0000 ")] for line in diags] == want,
              f"borrow slice 3 {fn}: checked, {code or 'accepted'} ({mine.get(name)!r})")
    wrong = [line for line in mine.get('  fn "crux_fn_main$wrong"', [])
             if line.startswith("    diag ")]
    check(wrong[:1] and wrong[0].endswith("\"returned reference must borrow from input 'a'\""),
          f"borrow slice 3: the E0204 names the input ({wrong!r})")


def borrow_parity(cruxc, work):
    """P3.5 B0-B1: CRUX_INTERNAL_DUMP=borrow:<file> under both frontends: the C++ side lists every
    checked fn with its CFGs, work units and diagnostics, the Crux side (cxf_borrow) the same fns
    with the same CFGs and either an `unsupported <reason>` work / diag punt or (B4) the same
    diagnostics, and the cxf_borrow bounds selftest passes."""
    project = work / "borrow"
    project.mkdir()
    for file, text in BORROW_FILES.items():
        (project / file).write_text(text, encoding="utf-8")
    texts = {}
    for side in ("cxx", "crux"):
        dump = work / f"borrow-{side}.dump"
        dump.unlink(missing_ok=True)
        result = run([cruxc, "check", project / "main.cx", f"--frontend={side}",
                      "--cache-root", work / f"cache-borrow-{side}"], project,
                     CRUX_INTERNAL_DUMP=f"borrow:{dump}")
        check(result.returncode == 1 and "E0202" in result.stderr,
              f"borrow {side}: the conflict is E0202", result)
        texts[side] = dump.read_text(encoding="utf-8") if dump.exists() else ""
    cxx, crux = texts["cxx"], texts["crux"]
    check(cxx.startswith("file ") and " borrow cxx\ncrux-borrow-1\n" in cxx and
          " borrow crux\ncrux-borrow-1\n" in crux, "borrow: both sides dump, headed by their side")
    names = [f'  fn "crux_fn_main${n}"' for n in BORROW_FNS]
    got = [line for line in cxx.splitlines() if line.startswith('  fn "crux_fn_main$')]
    check(got == names, f"borrow cxx: the checked fns in order ({got!r})")
    check('    diag E0202 ' in cxx and "    work " in cxx, "borrow cxx: work + diag lines")
    got_crux = [line for line in crux.splitlines() if line.startswith('  fn "crux_fn_main$')]
    check(got_crux == names, f"borrow crux: the same fns ({got_crux!r})")
    # P3.5 B1: every body's forward / rank / liveness lines match the C++ borrow_cfg graphs; the
    # Crux side's `    unsupported not-ported` stands for the work / diag lines.
    mine, theirs = borrow_sections(crux), borrow_sections(cxx)
    check(list(mine) == list(theirs) and any("std.string.view$" in n for n in theirs),
          f"borrow: the same fn list on both sides, std units included ({list(mine)!r})")
    verdicts = borrow_verdicts(names, mine, theirs)
    # P3.5 B4: the loan-free bodies are checked (stop, jumps), slice 4 the E0202 conflict too.
    check(verdicts['  fn "crux_fn_main$stop"'] == "checked" and
          verdicts['  fn "crux_fn_main$jumps"'] == "checked" and
          verdicts['  fn "crux_fn_main$conflict"'] == "checked",
          f"borrow: the checked / unsupported split ({verdicts!r})")
    # P3.5 B2 / B3: the instruction, A, referent and live-in lines are present (and matched
    # above): a referent use (`U`), a D769 `ref` row, a projected / borrowed root in A, a
    # hashed wide live set, a drop-reading binding's use.
    lines = {name: theirs.get(name, []) for name in names}
    chained = lines['  fn "crux_fn_main$chained"']
    check(any(line.startswith("    ref ") for line in chained) and
          any(" U" in line for line in chained) and
          any(line.startswith("    addressed ") for line in chained),
          f"borrow chained: referents, their uses and A ({chained!r})")
    check(any(" in #" in line for line in lines['  fn "crux_fn_main$wide"']),
          "borrow wide: a hashed live-in set")
    check(any(" U" in line for line in lines['  fn "crux_fn_main$guarded"']),
          "borrow guarded: the ref struct's drop use")
    check([line for line in cxx.splitlines() if line.startswith("unit ")] ==
          [line for line in crux.splitlines() if line.startswith("unit ")],
          "borrow: the same unit lines")
    hello = work / "hello.cx"
    result = run([cruxc, "check", hello, "--frontend=crux"], work,
                 CRUX_INTERNAL_FRONTEND_SELFTEST="borrow")
    check(result.returncode == 0 and "cxfront selftest borrow: ok" in result.stderr,
          "selftest borrow (cxf_borrow facts bounds)", result)


def main():
    cruxc, crux, work =Path(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3])
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    hello = work / "hello.cx"
    hello.write_text(HELLO, encoding="utf-8")

    result = run([cruxc, "check", hello, "--frontend=crux"], work)
    check(result.returncode == 0 and result.stderr == "", "handshake: check --frontend=crux", result)
    result = run([cruxc, "check", hello], work, CRUX_FRONTEND="crux")
    check(result.returncode == 0, "handshake: CRUX_FRONTEND=crux", result)
    result = run([cruxc, "check", hello, "--frontend=cxx"], work, CRUX_FRONTEND="crux")
    check(result.returncode == 0, "--frontend=cxx overrides CRUX_FRONTEND", result)
    for bad in (["--frontend=rust"], ["--frontend="]):
        result = run([cruxc, "check", hello, *bad], work)
        check(result.returncode == 1 and "E0005" in result.stderr, f"E0005 for {bad}", result)
    result = run([cruxc, "check", hello], work, CRUX_FRONTEND="zz")
    check(result.returncode == 1 and "E0005" in result.stderr, "E0005 for CRUX_FRONTEND=zz", result)

    timings = work / "timings.json"
    result = run([cruxc, "check", hello, "--frontend=crux", "--timings", timings], work)
    check(result.returncode == 0 and "cx.start" in timings.read_text(encoding="utf-8"),
          "--timings has cx.start", result)

    for mode in ("threads", "forged-handle"):
        result = run([cruxc, "check", hello, "--frontend=crux"], work,
                     CRUX_INTERNAL_FRONTEND_SELFTEST=mode)
        check(result.returncode == 0 and f"cxfront selftest {mode}: ok" in result.stderr,
              f"selftest {mode}", result)
    result = run([cruxc, "check", hello, "--frontend=crux"], work,
                 CRUX_INTERNAL_FRONTEND_SELFTEST="abi-mismatch")
    # The selftest offers the library's version + 1 (any ABI bump keeps this pattern).
    handshake = re.search(r"refused the handshake \(host ABI (\d+), library ABI (\d+)\)",
                          result.stderr)
    check(result.returncode == 1 and "E9000" in result.stderr and handshake is not None and
          int(handshake.group(1)) == int(handshake.group(2)) + 1,
          "ABI mismatch is E9000", result)
    result = run([cruxc, "check", hello, "--frontend=crux"], work,
                 CRUX_INTERNAL_FRONTEND_SELFTEST="panic")
    check(result.returncode == 70 and "cxfront selftest panic" in result.stderr and
          "E9000: internal compiler error: the Crux frontend panicked" in result.stderr,
          "Crux panic -> E9000 crash report", result)
    result = run([cruxc, "check", hello, "--frontend=crux", "--format", "json"], work,
                 CRUX_INTERNAL_FRONTEND_SELFTEST="panic")
    report = None
    try:
        report = json.loads(result.stdout)
    except ValueError:
        pass
    check(result.returncode == 70 and report is not None and
          report["diagnostics"][0]["code"] == "E9000", "Crux panic -> JSON E9000 report", result)

    # D-P3.7: the frontend joins the identity, so a switch never reuses the other's no-op.
    out = work / ("hello" + (".exe" if os.name == "nt" else ""))
    cache = work / "cache"
    build = [cruxc, "build", hello, "--frontend=cxx", "-o", out, "--cache-root", cache]
    first = run(build, work)
    again = run(build, work)
    switched = run([cruxc, "build", hello, "--frontend=crux", "-o", out, "--cache-root", cache], work)
    switched_again = run(
        [cruxc, "build", hello, "--frontend=crux", "-o", out, "--cache-root", cache], work)
    check(first.returncode == 0 and "(cache hit)" in again.stdout, "cxx rebuild is a no-op", again)
    check(switched.returncode == 0 and "(cache hit)" not in switched.stdout,
          "crux build does not take the cxx no-op", switched)
    check("(cache hit)" in switched_again.stdout, "crux rebuild is a no-op", switched_again)

    # The crux driver passes CRUX_FRONTEND through to the cruxc it spawns.
    package = work / "package"
    (package / "src").mkdir(parents=True)
    (package / "crux.toml").write_text(
        '[package]\nname = "hello"\nversion = "0.1.0"\nentry = "src/main.cx"\n', encoding="utf-8")
    (package / "src" / "main.cx").write_text(HELLO, encoding="utf-8")
    result = run([crux, "check"], package, CRUX_FRONTEND="crux",
                 CRUX_INTERNAL_FRONTEND_SELFTEST="abi-mismatch")
    check(result.returncode != 0 and "refused the handshake" in result.stdout + result.stderr,
          "crux passes CRUX_FRONTEND to cruxc", result)

    package_display(crux, work)
    lexer(cruxc, work)
    ast_dump(cruxc, work)
    ast_import(cruxc, work)
    crux_parser(cruxc, work)
    crux_resolver(cruxc, crux, work)
    crux_load_walk(cruxc, work)
    crux_checker(cruxc, work)

    for failure in failures:
        print("FAIL", failure)
    print(f"test_frontend_cx: {len(failures)} failures")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
