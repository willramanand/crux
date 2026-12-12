"""S1 slices 1-2 (docs/architecture/crux-fmt-s1.md): the Crux formatter lexer
(tools/fmt-cx/lex.cx) must produce the C++ lexer's piece stream (tokens + trivia, kind + byte
span each, End included) on every .cx file in the repo, and fail where the C++ lexer fails with
the same code + span (corpus files C++ rejects + the SNIPPETS below).

Usage: test_fmt_cx.py [--layout] <cruxc> <crux-lex-probe> <workdir> [file.cx ...]
(`--layout`: slice 3 layout parser roles vs `crux-lex-probe --roles`, see LAYOUT_PROGRAM.)
       test_fmt_cx.py --render <cruxc> <crux> <fmt-cx> <workdir> [file.cx ...]
(`--render`: slice 8 `fmt-cx` exe output bytes vs `crux fmt`, default options + OPTION_SETS;
generated programs for the safety-net trips NET_TRIPS and BAD_OPTIONS.)
       test_fmt_cx.py --cli|--fuzz <fmt-cx> <crux> <workdir>
(`--cli`: exit codes, stdin, directory walk, config lookup, untouched files; `--fuzz`: seeded
differential vs `crux fmt` over the `crux-fuzz-formatter` seed set.)

Lexer / layout modes embed each file (they compare internal tables, not CLI output): the harness writes one
program per input holding the source bytes and the C++ triples (from crux-lex-probe) as array
literals; it walks `lex::piece` from 0 and exits 0 on a match, 10 + piece index (capped) at the
first mismatch, 1 / 2 on a length mismatch. A rejected input (probe prints
`error <code> <start> <end>`) must yield `.invalid` with that code + span (exit 3 when the Crux
stream ends without one, 4 on a different code / span).
"""

import concurrent.futures
import os
import pathlib
import random
import shutil
import subprocess
import sys
import time

import job_guard
from git_files import tracked_names  # tests/ is sys.path[0] when run as a script

ROOT =pathlib.Path(__file__).resolve().parents[1]
LEXER = ROOT / "tools" / "fmt-cx" / "lex.cx"
LAYOUT = ROOT / "tools" / "fmt-cx" / "layout.cx"
WRITER = ROOT / "tools" / "fmt-cx" / "writer.cx"
SKIP_DIRS = {".git", ".claude", "third_party"}
# Worker pool size: CRUX_TEST_JOBS (ctest sets it to match the test's PROCESSORS, T2 D-T2.2), else every CPU.
JOBS = int(os.environ.get("CRUX_TEST_JOBS") or os.cpu_count() or 4)
# Known fmt-cx gaps (each a docs/hardening-debt.md row). UA user annotations (`@ns::Type {..}`,
# `@meta::*`, annotated fields / variants): fmt-cx refuses them (FMT0003) until the twin port.
GAP_FILES = set()
# D-C261: `crux fmt` runs fmt-cx when it sits beside crux; this harness compares fmt-cx against the
# C++ formatter, so every `crux fmt` it spawns takes the C++ oracle path.
os.environ["CRUX_FMT_ENGINE"] = "cxx"


def words(values):
    # A u32 table as little-endian bytes: the harness programs read it via @build::embed + `word`.
    return b"".join(v.to_bytes(4, "little") for v in values)


def corpus(goldens=False):
    # Git-tracked files only: untracked / ignored .cx (scratch, user work in progress) never count.
    # `goldens` (render mode, S1.8b slice 2): the bind-c `*.cx.golden` outputs join the corpus.
    patterns = ["*.cx", "*.cx.golden"] if goldens else ["*.cx"]
    files = []
    for name in tracked_names(ROOT, patterns):
        parts = pathlib.PurePosixPath(name).parts
        if SKIP_DIRS & set(parts) or parts[0].startswith("build") or name in GAP_FILES:
            continue
        files.append(ROOT / name)
    return sorted(files)


# Small inputs (name -> bytes). `ok-*` the C++ lexer accepts, `err-*` it rejects; either way the
# Crux stream / error must equal the C++ one.
SNIPPETS = {
    "ok-nested-interp": b'let a = $"x{$"in{b:x2}"}y{c, 4}";\n',
    "ok-interp-hole-literals": b"let a = $\"{f(\"s}\", 'c', [1])}{{}}\";\n",
    "ok-interp-raw": b'let a = $"""q{"x"}"""; let b = $"""\n  {c}\n  """;\n',
    "ok-raw-multiline": b'let a = """\n    one\n\n    two\n    """;\n',
    "ok-raw-crlf": b'let a = """\r\n  x\r\n  """;\r\n',
    "ok-escapes": b"let a = \"\\n\\t\\u{1F600}\\\"\"; let b = '\\u{41}'; let c = b'\\n';\n",
    "ok-bom-comments": b"\xef\xbb\xbf// c\n/* b */ x\n",
    "err-utf8": b"let a = 1;\xff\n",
    "err-block-comment": b"x  /* abc",
    "err-hole-block-comment": b'let a = $"{ /* x";\n',
    "err-plain-unterminated": b'let a = "abc',
    "err-plain-newline": b'let a = "ab\ncd";\n',
    "err-plain-escape-newline": b'let a = "ab\\\ncd";\n',
    "err-plain-unknown-escape": b'let a = "a\\qb";\n',
    "err-plain-unicode-brace": b'let a = "\\u41";\n',
    "err-plain-unicode-digit": b'let a = "\\u{zz}";\n',
    "err-plain-unicode-scalar": b'let a = "\\u{D800}";\n',
    "err-raw-unterminated": b'let a = """abc',
    "err-raw-long-close": b'let a = """a"""";\n',
    "err-raw-open-line": b'let a = """x\n  a\n  """;\n',
    "err-raw-indent": b'let a = """\n  a\n b\n  """;\n',
    "err-raw-close-line": b'let a = """\n  a\n  x""";\n',
    "err-raw-no-content": b'let a = """\n  """;\n',
    "err-raw-lone-cr": b'let a = """\n  a\rb\n  """;\n',
    "err-interp-escape-newline": b'let a = $"a\\\n";\n',
    "err-interp-newline": b'let a = $"a\nb";\n',
    "err-interp-lone-close": b'let a = $"a}b";\n',
    "err-interp-unterminated": b'let a = $"abc',
    "err-interp-hole": b'let a = $"{a',
    "err-interp-hole-text": b'let a = $"{"a}";\n',
    "err-interp-format": b'let a = $"{a:x"};\n',
    "err-interp-nested": b'let a = $"{$"{b"}"};\n',
    "err-interp-raw-long-close": b'let a = $"""a"""";\n',
    "err-char-empty": b"let a = '';\n",
    "err-char-two": b"let a = 'ab';\n",
    "err-char-newline": b"let a = '\n';\n",
    "err-char-escape": b"let a = '\\q';\n",
    "err-char-unicode": b"let a = '\\u{110000}';\n",
    "err-char-unicode-digits": b"let a = '\\u{1234567}';\n",
    "err-char-unterminated": b"let a = 'a",
    "err-byte-unicode": b"let a = b'\\u{41}';\n",
    "err-byte-non-ascii": b"let a = b'\xc3\xa9';\n",
    "err-hole-char": b"let a = $\"{''}\";\n",
    "err-unexpected": b"let a = 1 # 2;\n",
    # R6a.9f `c"..."` / `w"..."`: one text token with its prefix; NUL E0010, no raw form E0007.
    "ok-c-strings": b'let a = c"x\\t\\u{e9}"; let b = w"\\u{1F600}"; let c = c""; f(c"a".ptr());\n',
    "ok-c-word": b"let c = 1; let w = c; let cw = c\"\";\n",
    "err-c-nul": b'let a = c"a\\0b";\n',
    "err-c-unicode-nul": b'let a = c"\\u{00}";\n',
    "err-w-nul": b'let a = w"\\0";\n',
    "err-c-raw": b'let a = c"""x""";\n',
    "err-c-escape": b'let a = c"\\q";\n',
    "err-c-unterminated": b'let a = w"abc',
    # R6a.9g `b"..."` / `b'\xNN'`: ASCII + byte escapes; non-ASCII E0009, bad escape / raw E0007.
    "ok-bytes": b'let a = b"GET \\x7F\\xff\\0\\n\\\\\\"\\\'"; let b = b\'\\xFF\'; let c = b""; let d = b;\n',
    "err-bytes-non-ascii": b'let a = b"caf\xc3\xa9";\n',
    "err-bytes-unicode": b'let a = b"\\u{41}";\n',
    "err-bytes-short-hex": b'let a = b"\\x4";\n',
    "err-bytes-bad-hex": b'let a = b"\\xg0z";\n',
    "err-bytes-escape": b'let a = b"\\q";\n',
    "err-bytes-raw": b'let a = b"""x""";\n',
    "err-bytes-unterminated": b'let a = b"abc',
    "err-byte-short-hex": b"let a = b'\\x4';\n",
    "err-char-hex": b"let a = '\\x41';\n",
    # Hostile `$"` nesting: both lexers must stop at their depth cap (E0002), not overflow the stack.
    "err-interp-deep": b"let a = " + b'$"{' * 20000 + b"\n",
}

# `$"` nesting cap (D-C48), Crux side only (the C++ limit is host-dependent): exactly
# `lex::max_nesting` (32) levels lex, one more is error 2.
def nested(levels):
    return b"let a = " + b'$"{' * levels + b"1" + b'}"' * levels + b";\n"


CAP_CASES = {"cap-32": (nested(32), 0), "cap-33": (nested(33), 2)}

CAP_PROGRAM = """module fmt_cx_check;
import lex;
import std::string::StringView;
// SAFETY: every harness source is well-formed UTF-8 where it reaches `view`.
fn view(bytes: Slice<u8>): StringView {{
    unsafe {{
        return StringView.from_utf8_unchecked(bytes);
    }}
}}
fn main(): i32 {{
    var src: u8[{n}] = [{src}];
    var at: usize = 0;
    while (true) {{
        let t = lex::piece(view(&src), at);
        if (lex::code(t.kind) == 7) {{
            return t.error as i32;
        }}
        if (lex::code(t.kind) == 4) {{
            return 0;
        }}
        at = t.end;
    }}
    return 99;
}}
"""


def check_cap(cruxc, work, name, data, want):
    folder = work / f"cap_{name}"
    shutil.rmtree(folder, ignore_errors=True)
    folder.mkdir(parents=True)
    status, detail = build_and_run(cruxc, folder, CAP_PROGRAM.format(
        n=len(data), src=", ".join(str(b) for b in data)))
    if status != want:
        return f"FAIL {name}: exit {status} want {want} {detail}", False, 0
    return f"ok {name}: error {want}", True, 0

PROGRAM = """module fmt_cx_check;
import lex;
import std::string::StringView;
// SAFETY: every harness source is well-formed UTF-8 where it reaches `view`.
fn view(bytes: Slice<u8>): StringView {{
    unsafe {{
        return StringView.from_utf8_unchecked(bytes);
    }}
}}
fn word(b: Slice<u8>, i: usize): u32 {{
    return (b[4 * i] as u32) | ((b[4 * i + 1] as u32) << 8) | ((b[4 * i + 2] as u32) << 16) |
        ((b[4 * i + 3] as u32) << 24);
}}
fn main(): i32 {{
    let src = @build::embed("src.bin");
    let want = @build::embed("want.bin");
    let wants = want.len() / 4;
    if (lex::code(lex::check_utf8(src).kind) != 4) {{
        return 3;
    }}
    var at: usize = 0;
    var i: usize = 0;
    while (true) {{
        let t = lex::piece(view(src), at);
        if (i + 2 >= wants) {{
            return 1;
        }}
        if (lex::code(t.kind) != word(want, i) || t.start != word(want, i + 1) as usize ||
            t.end != word(want, i + 2) as usize) {{
            let index = i / 3;
            if (index > 200) {{
                return 210;
            }}
            return (10 + index) as i32;
        }}
        i += 3;
        if (lex::code(t.kind) == 4) {{
            break;
        }}
        at = t.end;
    }}
    if (i != wants) {{
        return 2;
    }}
    return 0;
}}
"""

ERROR_PROGRAM = """module fmt_cx_check;
import lex;
import std::string::StringView;
// SAFETY: every harness source is well-formed UTF-8 where it reaches `view`.
fn view(bytes: Slice<u8>): StringView {{
    unsafe {{
        return StringView.from_utf8_unchecked(bytes);
    }}
}}
fn main(): i32 {{
    let src = @build::embed("src.bin");
    var t = lex::check_utf8(src);
    var at: usize = 0;
    while (lex::code(t.kind) != 7) {{
        t = lex::piece(view(src), at);
        if (lex::code(t.kind) == 4) {{
            return 3;
        }}
        at = t.end;
    }}
    if ({mismatch}) {{
        return 4;
    }}
    return 0;
}}
"""


# `--layout` (slices 3-4): `layout::parse` roles + logical splits == C++ `SyntaxLayout` (from
# `crux-lex-probe --roles`) on the whole file (slice 4 dropped the D-C49 skips).
# Exit: 6 Crux parse error, 7 table overflow, 8 depth cap, 20 + index (capped 210) first role
# mismatch, 4 Crux has extra roles, 9 split mismatch, 11 statement-end mismatch (slice 5).
LAYOUT_PROGRAM = """module fmt_cx_check;
import lex;
import layout;
import std::string::StringView;
// SAFETY: every harness source is well-formed UTF-8 where it reaches `view`.
fn view(bytes: Slice<u8>): StringView {{
    unsafe {{
        return StringView.from_utf8_unchecked(bytes);
    }}
}}
fn word(b: Slice<u8>, i: usize): u32 {{
    return (b[4 * i] as u32) | ((b[4 * i + 1] as u32) << 8) | ((b[4 * i + 2] as u32) << 16) |
        ((b[4 * i + 3] as u32) << 24);
}}
fn main(): i32 {{
    let src = @build::embed("src.bin");
    let roles = @build::embed("roles.bin");
    let splits = @build::embed("splits.bin");
    let ends = @build::embed("ends.bin");
    var p = layout::empty();
    layout::parse(view(src), &mut p);
    if (p.failed != 0) {{
        return (5 + p.failed) as i32;
    }}
    var mine: usize = 0;
    var i: usize = 0;
    while (i + 2 < (roles.len() / 4)) {{
        let at = word(roles, i) as usize;
        if (mine >= p.mark_count || p.marks[mine].at != at || p.marks[mine].role != word(roles, i + 1)) {{
            if (mine > 190) {{
                return 210;
            }}
            return (20 + mine) as i32;
        }}
        mine += 1;
        i += 2;
    }}
    if (mine != p.mark_count) {{
        return 4;
    }}
    mine = 0;
    i = 0;
    while (i + 1 < (splits.len() / 4)) {{
        let at = word(splits, i) as usize;
        if (mine >= p.split_count || p.splits[mine] != at) {{
            return 9;
        }}
        mine += 1;
        i += 1;
    }}
    if (mine != p.split_count) {{
        return 9;
    }}
    if (p.end_count + 1 != (ends.len() / 4)) {{
        return 11;
    }}
    i = 0;
    while (i < p.end_count) {{
        if (p.ends[i] != word(ends, i) as usize) {{
            return 11;
        }}
        i += 1;
    }}
    return 0;
}}
"""


# Declaration shapes the corpus lacks (layout mode only; all must parse in C++).
LAYOUT_SNIPPETS = {
    "ok-lang-items": (b'module m;\n@runtime::lang_item("Atomic") pub struct Atomic<T> { value: T; }\n'
                      b'@runtime::lang_item("P\\u{6f}ll") pub enum Poll<T> { ready { value: T }, pending }\n'),
    "reject-lang-item-name": b'module m;\n@runtime::lang_item("AtomicX") struct AtomicX {}\n',
    "reject-lang-item-target": b'module m;\n@runtime::lang_item("Atomic") fn atomic() {}\n',
    "ok-lang-item-c-struct": b'module m;\n@runtime::lang_item("Vec3A") pub c struct Vec3A { v:Simd<f32,3>; }\n',
    "reject-lang-item-c-union": b'module m;\n@runtime::lang_item("Vec3A") pub c union Vec3A { v:f32; }\n',
    "reject-enum-struct-directive": b'module m;\n@layout::align(8) enum E { a, b }\n',
    "ok-lang-item-interface": (b'module m;\n@runtime::lang_item("Add") pub interface Add<Rhs = Self> {\n'
                               b'    type Output;\n    fn add(self: Self, rhs: Rhs): Self.Output;\n}\n'),
    "reject-interface-struct-directive": b'module m;\n@layout::align(8) interface Add {}\n',
    # D1104 grouped imports: nested groups, aliases, trailing commas, `pub`; empty / glob refused.
    "ok-import-groups": b'module m;\nimport a::{b::{X, Y as Z}, c, d::e::F,};\npub import a::{G};\n',
    "reject-import-group-empty": b'module m;\nimport a::{};\n',
    "reject-import-group-glob": b'module m;\nimport a::*;\n',
    "reject-import-group-alias": b'module m;\nimport a::{X} as Y;\n',
    # D1106 `pub(pkg)` on items and struct fields; refused on enum payload fields.
    "ok-pub-pkg": b'module m;\npub(pkg) fn f() {}\npub struct S { pub(pkg) a: i32; pub b: i32; }\npub(std) fn g() {}\n',
    "reject-pub-pkg-payload": b'module m;\nenum E { a { pub(pkg) x: i32 } }\n',
    # H5.1-H5.4b: condition combinators, new predicates, `@build::` conditions, gated block
    # statements / variants / match arms (C++ `condition_term`, `at_condition`, `gated_part`).
    "ok-target-combinators": b'module m;\n@target::any(os("linux"), all(arch("aarch64"), not(family("windows")))) @target::pointer_width("64") fn f() {}\n@target::abi("sysv") @target::env("gnu") @target::endian("little") fn g() {}\n',
    "ok-build-conditions": b'module m;\n@build::test import std::io;\n@build::feature("fast-io") @build::profile("bench") fn f() {}\n@target::not(build::feature("x_2")) fn g() {}\n@target::not(build::test) fn h() {}\n@build::test test "t" { assert(true); }\n',
    "ok-target-blocks": b'module m;\nfn f(): i32 {\n    var a = 0;\n    @target::os("linux") {\n        a = 1;\n    }\n    @build::feature("x") @target::family("posix") { a += 2; }\n    @build::test { a += 3; }\n    return a;\n}\n',
    "ok-gated-variants-arms": b'module m;\nenum E {\n    a,\n    @build::feature("d3d") b { x: i32 },\n    @target::os("windows") c,\n}\nfn f(e: E): i32 {\n    match e {\n        .a => { return 1; }\n        @build::feature("d3d") .b { x } => { return x; }\n        @target::os("windows") .c => { return 3; }\n    }\n}\n',
    "reject-target-not-arity": b'module m;\n@target::not(os("linux"), os("macos")) fn f() {}\n',
    "reject-target-any-empty": b'module m;\n@target::any() fn f() {}\n',
    "reject-target-width": b'module m;\n@target::pointer_width("128") fn f() {}\n',
    "reject-build-name": b'module m;\n@build::feature("Bad") fn f() {}\n',
    "reject-build-test-arg": b'module m;\n@build::test("x") fn f() {}\n',
    "reject-build-unknown": b'module m;\n@target::any(build::flavor("x")) fn f() {}\n',
    "reject-condition-let": b'module m;\nfn f() { @target::os("linux") let a = 1; }\n',
    "reject-gated-variant-directive": b'module m;\nenum E { @layout::packed a, b }\n',
    # D851 `main fails E`: the synthesized wrapper must not add a C++ statement end at `main`.
    "main-fails": b"module m;\nfn main(): i32 fails E {\n    match x {\n        _ => {},\n    }\n    return ok(1);\n}\n",
    "nested-generics": b"module m;\ntype A = Holder<Holder<i32>>;\ntype B = Result<Slice<u8>, Map<K, Holder<V>>>;\n",
    "split-ge": b"module m;\nconst a: Holder<Holder<i32>>= 1;\nvar g: Holder<i32>= 2;\n",
    # R6a.7: C declarations (`c enum` `-` is a Prefix, `{` an Enum body; `c` a plain word else).
    "c-declarations": (b"module m;\nc struct H { size: u32; }\nc union U { a: u8; b: u16; }\n"
                       b"c enum S: u8 impl Eq { a = 0, b = -1, }\nc enum D { x = 7 }\nc opaque T;\n"
                       b"extern C fn f(p: T*, s: S): c_int;\nexport C unsafe fn g(): S { return S.a; }\n"
                       b"fn c(c: i32): i32 { return c; }\n"
                       # R6a.7 slice 4: foreign storage.
                       b"extern C let v: u32;\nextern C var w: H[2];\n"),
    # D-C216: `<linear T>` prefix (a lone `linear` stays a parameter name).
    "linear-params": (b"module m;\nstruct Box<linear T> { v: T; }\nfn f<linear T, U: A, linear V>(a: T) { }\n"
                      b"fn g<linear>(a: linear) { }\n"),
    # DF.3a: `<ref T>` / `<linear ref T>` prefix (a lone `ref` stays a parameter name).
    "ref-params": (b"module m;\nref struct W<ref T> { t: T; }\nfn f<ref I: A, linear ref V>(a: I) { }\n"
                   b"fn g<ref>(a: ref) { }\n"
                   # DF.3b slice 4: `ref type X;` in an interface.
                   b"interface It { ref  type Item;\n type Key; fn next(self: &mut Self): Self.Item?; }\n"),
    "const-args": b"module m;\ntype V = Vec<i32, -4>;\ntype W = Vec<char, 'x'>;\n",
    # R5.8b: contextual `params` (a lone `params` / `params: T` stays a parameter name).
    "params": (b"module m;\nfn sum(params   xs:Slice<i64>):i64 { return 0; }\n"
               b"fn g(a: i32, params ys: Slice<u8>) { }\nfn h(params: i32, b: i32) { }\n"
               b"fn f() { sum(); sum(1, 2, 3); g(1, &[2]); }\n"),
    "shapes": (b"module m;\n@target::os(\"windows\") import a::b as c;\n"
               b"pub struct S<T: A + B, const N: usize> { pub a: &mut T?; b: own u8[N * 2][3]; }\n"
               b"enum E { a, b { x: i32, y: Slice<u8> }, }\n"
               b"enum L<T> { io wraps a::IoError, inner wraps Holder<T>, }\n"
               b"interface I<T> { type Item; fn get(self: &Self): Self.Item?; }\n"
               # IS1 A5: was a legacy `impl I<i32> for S { .. }` block (now E0003, SA.11).
               b"S impl I<i32>;\ntype S.I<i32>.Item = i32;\npub fn S.I<i32>.get(self: &Self): i32 { return 1; }\n"
               b"inline fn f<T>(var a: T, b: (i32)): i32 fails E from a { return 0; }\n"
               b"drop fn S(self: &mut S) { }\n"),
    # Hostile type nesting: C++ E0002, Crux `failed` (depth cap), never a stack overflow.
    "deep-type": b"module m;\ntype A = " + b"& " * 3000 + b"i32;\n",
    # Slice 4: statements + expressions (precedence, prefix / suffix, D560 `<`, match arms).
    "expressions": (b"module m;\nconst K: i32 = -(1 + 2) * 3 << 1;\n"
                    b"fn f(a: &mut S, b: i32*, c: const u8*, d: (const u8*)?): i32 {\n"
                    b"    let x = a.b.c(1, -b[2], &mut q, *p, !t, ~u) as u64 * 2;\n"
                    b"    var y = Holder<i32>.make(1) ?? g<A, B>(c) + (a < b) as i32;\n"
                    b"    let w = a < b && c > d;\n"
                    b"    x += [1, 2][0]; y = [0; 4]; q = S { a: 1, b: .v { x: 2 } };\n"
                    b"    let n = new Holder<i32> { v: 1 }; defer close(x); discard try f(move s);\n"
                    b"    if (a) { return 1; } else if (b) { break; } else { continue; }\n"
                    b"    if let v = opt { } while (x > 0) { x -= 1; }\n"
                    b"    for (var i = 0; i < n; i += 1) { } for (;;) { }\n"
                    b"    unsafe { *p = 1; } { }\n"
                    b"    match x { _ => 1, }\n"
                    b"    let r = match e { .a => 1, .b { x, y: z } => 2, ok(v) => 3, err() => 4,"
                    b" 1 | 2..=3 | -4 => { }, 'c' => 5, };\n"
                    b"    return $\"{x + 1}\";\n}\n"),
    # D-C85: annotation `)` ends on interfaces and conformance statements break the line too.
    "annotation-ends": (b"module m;\n@target::os(\"linux\") @target::arch(\"x86_64\") interface I"
                        b" { fn f(); }\nstruct S { }\n@target::family(\"posix\") S impl I;\n"
                        b"@target::os(\"windows\") pub interface K { }\n"
                        b"@target::os(\"linux\") S impl K;\n@target::os(\"linux\") type S.T = i32;\n"),
    # R5.7b (D840): `unsafe interface I` and `impl unsafe I` conformances.
    "unsafe-interface": (b"module m;\npub unsafe interface Raw { unsafe fn f(self: &Self); }\n"
                         b"struct S impl unsafe Raw { }\nu8 impl unsafe Raw;\n"),
    # Slice 5 statement ends: annotations (interfaces / conformance statements too, D-C85), nested
    # statement matches; `(a)` keeps the Name shape; method calls on members.
    "statement-ends": (b"module m;\n@target::os(\"windows\") import a;\n"
                       b"@target::os(\"linux\") @target::arch(\"x86_64\") struct S { }\n"
                       b"@target::os(\"linux\") interface I { fn f(); }\n"
                       b"@target::os(\"linux\") S impl I;\n"
                       b"@target::os(\"linux\") S impl J; fn S.g() { } fn S.h() { }\n"
                       b"fn f() {\n    match x { _ => { match y { _ => { } } } }\n"
                       b"    let q = (a) { v: 1 }; let r = (a).b(1); let s = f().g(2).h(3);\n"
                       b"    let t = a[0].m(1); let u = match z { _ => 1, }.n();\n}\n"),
    # IS1 C2: conformance lists / statements (annotated), `type T.Name`, qualified receivers; a
    # `>>` closing a qualifier splits; `fn Pair.m<C>(` keeps method generics.
    "is1-conformance": (b"module m;\nstruct S<T: A> impl unsafe Share, Mul<Holder<f32>>, io::W { a: T; }\n"
                        b"enum E impl A { x, y }\n@target::os(\"linux\") u32 impl Hash, A<i32>;\n"
                        b"q::Sq impl Shape;\nHolder<T> impl Score;\n"
                        b"@target::os(\"linux\") type Vec3.Mul<Holder<f32>>.Output = Vec3;\n"
                        b"type q::Sq.Unit = i32;\ntype B.Item = u8;\n"
                        b"fn Vec3.Mul<Holder<f32>>.mul(self: Vec3, r: f32): Vec3 { return self; }\n"
                        b"fn Vec3.Debug.show(self: &Vec3) { }\nfn q::Sq.area(self: &q::Sq) { }\n"
                        b"fn Pair.m<C>(self: &Pair, c: C) { }\n"),
    "statement-match": (b"module m;\nfn f(): i32 {\n    match x { .a => { return 1; } _ => { } }\n"
                        b"    match y { _ => 2, };\n    return 0;\n}\n"),
    # `*=` after a pointer type splits into `*` Suffix + `=` (H2.1a review); `as (T*)` parses `*`.
    "pointer-split": (b"module m;\nvar g:i32*=p;\nfn f() {\n    let q:const u8*=p;\n"
                      b"    let s = x as (u8*); let t = y as u64 * 2; var r: (u8*)? = null;\n}\n"),
    # Hostile expression / block nesting: C++ E0002, Crux `failed` 3, never a stack overflow.
    "deep-expr": b"module m;\nconst a: i32 = " + b"(" * 3000 + b"1" + b")" * 3000 + b";\n",
    "deep-prefix": b"module m;\nconst a: i32 = " + b"-" * 3000 + b"1;\n",
    "deep-block": b"module m;\nfn f() " + b"{" * 3000 + b"}" * 3000 + b"\n",
    "deep-pointer": b"module m;\ntype A = i32" + b"*" * 3000 + b";\n",
    # Inputs C++ rejects: Crux must refuse too (accept / reject must match, D-C50).
    "reject-annotation-arg": b"module m;\n@target::os(1) import a;\n",
    "reject-annotation-space": b"module m;\n@layout::os(\"windows\") import a;\n",
    "reject-annotation-predicate": b"module m;\n@target::cpu(\"x\") import a;\n",
    "reject-type-dot": b"module m;\ntype A = a.B;\n",
    "reject-self-path-dot": b"module m;\ntype A = Self::a.B;\n",
    "reject-reserved": b"module m;\ntype A = match;\n",
    # IS1 C4: an `impl` block (C++ E0003 since SA.11) is refused, never laid out or crashed on.
    "reject-legacy-impl": b"module m;\nimpl I for S {\n    fn f(self: &S) { }\n}\n",
    "reject-const-no-pointer": b"module m;\ntype A = const u8;\n",
    "reject-const-optional": b"module m;\ntype A = const u8*?;\n",
    "reject-unsized": b"module m;\ntype A = u8[];\n",
    # L8 (D-C220): half-open `1..2` is a pattern now; a range without its high bound is not.
    "reject-range-no-high": b"module m;\nfn f() { match x { 1.. => 1, } }\n",
    "reject-closure": b"module m;\nfn f() { let a = fn; }\n",
    # R4d d2 slice 2: closure literals (block + `=>` body, nested, in args / fields / arrays);
    # capture list (C++ E0901), type params, `=> {` and an immediate call are refused.
    "closures": (b"module m;\nfn f() {\n    let a = fn(x: i32): i32 => x + 1;\n"
                 b"    let b = g(fn(x: i32): i32 { return x; }, 2);\n"
                 b"    let c = S { f: fn() {} }; let d = [fn(): i32 => 1, fn(): i32 => h(fn() {})];\n}\n"),
    # R4d d4: `[move x]` capture lists parse; a non-`move` entry is refused (C++ E0003).
    "closure-capture-list": b"module m;\nfn f(x: i32, y: i32) { let a = fn [move x, move y]() {}; }\n",
    "reject-closure-capture-list": b"module m;\nfn f(x: i32) { let a = fn [x]() {}; }\n",
    "reject-closure-generic": b"module m;\nfn f() { let a = fn<T>(x: T) {}; }\n",
    "reject-closure-arrow-block": b"module m;\nfn f() { let a = fn() => { }; }\n",
    "reject-closure-call": b"module m;\nfn f() { let a = fn() {}(); }\n",
    # R4d d2: calls through fn pointers parse (`a[0](1)`, `f()(x)`, `(a)(1)`); a contextual
    # variant stays not callable (C++ E0102). `fn(A): R` types, also in type arguments.
    "indirect-calls": b"module m;\nfn f() { a[0](1); f()(x); (s.g)(2); (a)(1); }\n",
    "reject-indirect-variant": b"module m;\nfn f() { let a = .v(1); }\n",
    # D743: a suffix after `fn(..)` with no result is refused (C++ E0003): parenthesize.
    "reject-fn-pointer-suffix": b"module m;\nstruct S { a: fn(&mut S)[4]; }\n",
    "fn-pointer-types": (b"module m;\nstruct S { a: (fn(&mut S))[4]; b: fn(i32, u8): i32?; }\n"
                         b"fn f(g: fn(): (fn(i32))): fn() { let n = size_of<fn(i32): i32>(); }\n"),
    "callable-fails": (b"module m;\nfn run<F:FnMut(i32):void fails E>(var f:F,g:&Fn():i32 fails E) {}\n"
                       b"fn factory():fn():i32 fails E { let f:own FnOnce():i32 fails E=make(); }\n"
                       b"fn both():(fn():i32 fails E) fails Other { let n=size_of<fn():i32 fails E>(); }\n"
                       b"fn nested(f:fn(fn():i32 fails E): (fn():i32 fails E) fails Other) {}\n"),
    "owned-callable-args": (b"module m;\nfn main() { let a=List<own FnMut(&mut S,&E)>.new();\n"
                            b"let b=List<List<own FnOnce(i32):i32 fails E>>.new();\n"
                            b"let c=List<own Fn():void fails E>.new();\n"
                            b"both(a<Fn(a),b>(a)); all3(a<b,&Fn(a),b>(a)); }\n"),
    "reject-owned-callable-args": b"module m;\nfn f() { let a=List<own FnMut(): void fails >.new(); }\n",
    "reject-callable-fails-error": b"module m;\nfn f<F: Fn(): void fails >(g: F) {}\n",
    "reject-callable-fails-result": b"module m;\nfn f(g: &Fn() fails E) {}\n",
    "reject-callable-fails-twice": b"module m;\nfn f(g: fn(): i32 fails E fails Other) {}\n",
    # c-fmt-generics: `&raw` token set = C++ raw_address_follows (D595); `T.Name` only for a type
    # parameter of the current fn (C++ `type_parameter_names`, D475), cleared after its body.
    "raw-address-tokens": (b"module m;\nfn f() {\n    let a = &raw x; let b = &raw mut x; let c = &raw *p;\n"
                           b"    let d = &raw 1; let e = &raw 'c'; let g = &raw \"s\"; let h = &raw true;\n"
                           b"    let i = &raw move x; let j = &raw - 1; let k = &raw[0]; let l = &raw.f;\n"
                           b"    let m = &raw (*p).f; let q = &raw(x); let n = &raw as u8; let o = &raw;\n}\n"),
    "associated-types": (b"module m;\nfn f<const N: usize, S: Seq>(s: &S): S.Item { let x: S.Item = s.get(); }\n"
                         b"struct P impl Seq { }\ntype P.Item = u8;\nfn P.get<T>(self: &Self): T.Out { }\n"),
    # R4-11: interface `const NAME: T;` + conformance `const X.NAME: T = ..;`.
    "associated-consts": (b"module m;\ninterface L { const SLOTS: u32; fn id(self: &Self): u32; }\n"
                          b"const G.SLOTS: u32 = 3;\nfn f<T: L>(): u32 { return T.SLOTS + G.SLOTS; }\n"),
    "reject-assoc-const-default": b"module m;\ninterface L { const S: u32 = 1; }\n",
    # R4-2: associated-type bounds (interface paths + args, `+`-joined).
    "associated-type-bounds": (b"module m;\ninterface R { type Dev: Device + ops::Mul<f32>;\n"
                               b"ref type V: q::Seq; fn d(self: &Self): Self.Dev; }\n"),
    "reject-assoc-type-fn-bound": b"module m;\ninterface R { type F: Fn(): i32; }\n",
    "reject-raw-float": b"module m;\nfn f() { let a = &raw 1.5; }\n",
    "reject-raw-keyword": b"module m;\nfn f() { let a = &raw if; }\n",
    "reject-bound-dot": b"module m;\nfn f<S: Seq>(s: &S): Seq.Item { }\n",
    # c-debt-batch1 (is1-c12 nit): statements start at `Word {:: Word} [<..>] impl` only (C++
    # conformance_statement_start); other decl-start words keep the declaration path.
    # H3.1b2 / H3.1b3: `c struct` / `c union` are declarations now (C++ accepts them); `c enum`
    # keeps the reject case (the cx formatter learns them in lane C H3.5).
    "reject-c-enum": b"module m;\nc enum S { x }\n",
    "reject-c-fn": b"module m;\nc fn f();\n",
    "reject-union": b"module m;\nunion U { x: i32; }\n",
    "reject-pointer-statement": b"module m;\nu8* impl Hash;\n",
    "statement-heads": b"module m;\nu32 impl Hash;\nc impl Hash;\nVec<Holder<i32>> impl I;\nm::T impl J;\n",
    "reject-param-dot-after-body": b"module m;\nfn f<T>() { }\nstruct S { a: T.Item; }\n",
    "reject-alias-param-dot": b"module m;\ntype A<T> = T.Item;\n",
    # c-fmt-generics2: a requirement's `<T>` ends with its signature (C++ clears it too).
    "reject-requirement-param-dot": (b"module m;\ninterface I { fn f<T>(x: T): T.Out; }\n"
                                     b"struct S { a: T.Item; }\n"),
    # c-generic-methods: c5 slice 3 forms (D476-D478) + `&` / `{` after `&raw` borrow `raw`.
    "generic-type-methods": (b"module m;\nstruct Pair<A: Copy, B: Hash + Eq> { a: A; b: B; }\n"
                             b"enum Opt<T: Copy> { some { v: T }, none }\n"
                             b"fn Pair.swap(self: Self): Pair<B, A> { return Pair<B, A> { a: move self.b, b: move self.a }; }\n"
                             b"fn Pair.make(a: A, b: B): Self { return Self { a: move a, b: move b }; }\n"
                             b"fn f() {\n    let p = Pair<u8, u64>.make(1, 2); let q = m::Pair<u8>.make(1, 2);\n"
                             b"    let t = Twin<u8> { a: 1, b: 2 }; let o = Opt<u8>.some { v: 1 }; let n = Opt<u8>.none;\n"
                             b"    let s = p.swap();\n}\n"),
    "raw-address-amp-brace": b"module m;\nfn f() {\n    let q = &raw &x; let p = &raw { a: 1 };\n}\n",
    # c-static-assert-ed2: static_assert item / statement, offset_of field paths (H2.3a), impls
    # on generic types (c5 slice 4).
    "static-assert-offset-of": (b"module m;\nimport std::memory;\nstruct S { a: u8; b: u32; }\nstruct Q { s: S; }\n"
                                b"static_assert(memory::size_of<S>() == 8, \"S\");\n"
                                b"static_assert(memory::offset_of<Q>(.s.b) == 4,   \"b\");\n"
                                b"fn f() {\n    static_assert(memory::align_of<u64>()==8, \"a\"); let n = memory::offset_of<Q>( .s );\n}\n"),
    # c-raw-mem-ed2: Plain bounds, byte operations (H2.3b), Uninit<T> `.new` / unsafe assume_init.
    "memory-plain-uninit": (b"module m;\nimport std::memory;\n"
                            b"fn zero<T: Copy+Plain, U:Plain>(): T { return memory::zeroed<T>(); }\n"
                            b"fn f() {\n    var u = memory::Uninit<u32>.new(); u.write(7);\n"
                            b"    var v: u32 = 0; unsafe { v = u.assume_init(); }\n"
                            b"    let w = memory::bitcast<u32>( 1.0 as f32 ); let x = std::memory::bitcast<u32>(1.0 as f32);\n"
                            b"    let b = memory::bytes_of(&w); let r = memory::read_from<u16>(b,1);\n"
                            b"    let m = memory::bytes_of_mut(&mut v); unsafe { let t = memory::transmute<f32>(v); }\n}\n"),
    # c-static-assert-ed4: annotated module static_assert (own line after the annotation).
    "static-assert-annotated": (b"module m;\nimport std::memory;\n"
                                b"@target::os(\"windows\") static_assert(memory::size_of<u64>() == 8, \"w\");\n"
                                b"@target::os(\"linux\")\n@target::arch(\"x86_64\")   static_assert(true, \"l\");\n"
                                b"fn f() {}\n"),
    "generic-impl-bound": (b"module m;\ninterface Show { fn show(self: &Self): i32; }\n"
                           b"struct Holder<T> impl Show { v: T; }\nfn Holder.show(self: &Self): i32 { return 1; }\n"
                           b"fn f() { let b = Holder<u8> { v: 1 }; let n = b.show(); }\n"),
    # R5c.1 (D-R5c.11): bounded member re-spells the owner params (a ':' at depth 1).
    "bounded-member": (b"module m;\nimport std::ops;\nstruct Box<T, U> { v: T; w: U; }\n"
                       b"fn Box<T: ops::Eq + Copy, U>.same(self: &Self, o: &Self): bool { return self.v == o.v; }\n"
                       b"fn Box.plain(self: &Self): i32 { return 1; }\n"),
    # R5c.1 slice 3: a plain owner head (E0419 program) + a conditional conformance head (D-C294).
    "plain-owner-args": (b"module m;\nstruct Box<T> { v: T; }\nfn Box<T>.m(self: &Self): i32 { return 1; }\n"
                         b"fn Box<u8, Box<T>>.n(self: &Self) {}\n"),
    # Fuzz find (is1-owner-args cut): `type Owner<T>.I.Name` keeps its owner args too; `crux fmt`
    # dropped `<T>` (unrecorded layout tokens) and fmt-cx refused.
    "plain-owner-args-type": (b"module m;\ninterface G<A> { type Out; }\nstruct H<T> impl G<i32> { v: T; }\n"
                              b"type H<T>.G<i32>.Out = T;\ntype H<H<u8>>.G<i32>.Out = u8;\n"),
    "assoc-owner-param-proj": (b"module m;\ninterface It { ref type Item; fn next(self: &mut Self): Self.Item?; }\n"
                               b"ref struct Filter<ref I: It> impl It { inner: I; }\n"
                               b"type Filter.Item = I.Item;\n"),
    "conditional-conformance": (b"module m;\nimport std::ops;\nstruct Box<T, U> { v: T; w: U; }\n"
                                b"Box<T: ops::Eq + ops::Order, U: ops::Eq> impl ops::Eq;\n"),
    "tuples-and-patterns": (b"module m;\nstruct Point { x: i32; y: i32; }\n"
                            b"fn pair(): (i32, (i32, Point)) { return (1, (2, Point { x: 3, y: 4 })); }\n"
                            b"fn f(xs: Slice<i32>) {\n    let (a, (var b, p)) = pair();\n"
                            b"    let { x, y: py } = p;\n    let Point { x: qx, .. } = p;\n"
                            b"    let v = pair().1.0 + pair().1.1.x;\n"
                            b"    var t = ((1, 2), (3, 4)); t.0.1 = 5;\n"
                            b"    for ((i, elem) in xs.enumerate()) { }\n"
                            b"    for ({ x: fx, .. } in pts) { }\n"
                            b"    match (a, p) { (-1, { x: -2, .. }) => { }, (0, { y: 1..=3, .. }) => 1, _ => 2, }\n"
                            b"    if let (1, true) = opt { }\n}\n"),
}

# Large tables (slice 7: growable, no capacity caps): 1000 `>>=` splits of nested generics,
# 4200 statement `match` ends (> 8192 role marks in all), 1200 D560 `<` candidates open in one
# scan. Each exceeded a slice 5-6 fixed table (`max_splits` 512, `max_marks` 8192, `max_ends`
# 4096, `max_open` 1024); now roles must equal C++ (layout only: the render cost ~18 s, while
# `load-items` / `load-output` cover the Writer tables).
LOAD_TABLES = (b"module m;\n" + b"var g: H<H<i32>>= 1;\n" * 1000 + b"fn f() {\n"
               + b"    match x { _ => {} }\n" * 4200 + b"    g(" + b"a < b, " * 1200 + b"c);\n}\n")

# Layout-only load cases: 5000 D560 `<` scans in one body keep the verdict memo short only
# when verdicts behind the parser are dropped (`drop_verdicts`, slice 5); roles must still equal
# C++.
LOAD_SNIPPETS = {
    "load-verdicts": b"module m;\nfn f() {\n" + b"    x = a < b;\n" * 5000 + b"}\n",
    "load-tables": LOAD_TABLES,
}

# Render-only shapes (slice 5): comments, blank lines, wrapping, CRLF, BOM, pattern signs.
RENDER_SNIPPETS = {
    "render-comments": (b"module m; // tail\n\n\n/* block\n   two */\nfn f( a:i32,b:i32 ) {   // c\n"
                        b"    let x=1;/* in */ let y = 2;\n\n\n    return; }\n// end\n"),
    "render-wrap": (b"module m;\nfn f() {\n    g(aaaaaaaaaaaaaaaaaaaa, bbbbbbbbbbbbbbbbbbbbbbbbbb, cccccccccccccccccccccccc,"
                    b" dddddddddddddddddddddd, eeeeeeeeeeee);\n    h(1, [2, 3], S { a: 1 });\n}\n"),
    "render-crlf": b"module m;\r\nfn f() {\r\n    // c\r\n    match x { -5..=-1 | 3 => 1, _ => 2, }\r\n}\r\n",
    "render-tuples-and-patterns": (b"module m;\nstruct Pt { x: i32; y: i32; }\n"
                                   b"fn f(xs: Slice<i32>): (i32, Pt) {\n"
                                   b"    let (a, var b) = (1, 2); let { x, y: py } = Pt { x: 1, y: 2 };\n"
                                   b"    let v = n.0.1.2 + n.0.x;\n"
                                   b"    for ((i, elem) in xs.enumerate()) { }\n"
                                   b"    match (a, b) { (-1, { x: -2 }) => { }, _ => 1, }\n"
                                   b"    return (a, Pt { x: b, y: v });\n}\n"),
    # R5.8b: C++ E0124 refusals (`params` not last, not exactly `Slice<T>`, in a closure).
    "params-not-last": b"module m;\nfn f(params xs: Slice<i32>, y: i32) { }\n",
    "params-slice-mut": b"module m;\nfn f(params xs: SliceMut<i32>) { }\n",
    "params-optional": b"module m;\nfn f(params xs: Slice<i32>?) { }\n",
    "params-closure": b"module m;\nfn f() { let g = fn(params xs: Slice<i32>) { }; }\n",
    "render-bom":b"\xef\xbb\xbfmodule m;\nconst a: i32 = 1;\n",
    # c-fmt-newline (audit #11): mixed endings (CRLF first, then LF; LF first, then CRLF) take
    # one terminator; raw `"""` / `$"""` content keeps its bytes (CRLF and LF) under every
    # `newline` setting (D-C112). Each runs under every OPTION_SETS entry (newline lf / crlf).
    "render-mixed-crlf-first": (b"module m;\r\nfn f() {\n    // c\r\n    let x = 1;\n}\r\n"
                                b"/* b\r\n   c\n*/\nconst a: i32 = 2;\n"),
    "render-mixed-lf-first": b"module m;\nfn f() {\r\n    let x = 1; // t\r\n}\n",
    "render-raw-crlf": (b"module m;\r\nfn f() {\r\n    let a = \"\"\"\r\n      x\n      y\r\n      \"\"\";\r\n"
                        b"    let b = $\"\"\"\r\n      {a}\r\n      \"\"\";\r\n}\r\n"),
    # Slice 7 (no capacity caps): over the old `writer::max_items` (16384) items and
    # `max_output` (192 KiB) bytes; formatted equal to `crux fmt` (slices 5-6 refused them).
    "load-items": b"module m;\n" + b"const a: i32 = 1;\n" * 3000,
    "load-output": b"module m;\n//" + b"x" * 200000 + b"\n",
    # Slice 6 option shapes: multiline commas (enum, list ending in a comment, nested closer,
    # repeat literal), preserve wrapping (broken vs flat call), next-line braces on match / conformance list (IS1 A5: was a legacy `impl I for S` block).
    "render-options": (b"module m;\nenum E { a, b { x: i32 } }\nfn f() {\n"
                       b"    g(aaaaaaaaaaaaaaaaaaaaaaaaaaaaaa, bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb,\n"
                       b"      h(cccccccccccccccccccccc, ddddddddddddddddd) // tail\n    );\n"
                       b"    let z = [eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee; 4096000000000000];\n"
                       b"    k(1,\n      2);\n    match x { _ => { } }\n}\n"
                       b"struct S impl I { }\nfn S.m() { }\n"),
    "render-annotations": (b"module m;\n@target::os(\"linux\") import a; @target::os(\"windows\") fn f() {"
                           b" match x { _ => { } } let y = 1; }\n"),
    # Slice 8 fuzz find: assignment targets are places (C++ E0106), else both refuse.
    "render-assign-places": b"module m;\nfn f() { a = 1; s.x = 2; f().y += 3; *p = 4; a[0] = 5; (b) = 6; }\n",
    "render-assign-sum": b"module m;\nfn f() {\n    total +otal += run(&add, 1);\n}\n",
    "render-assign-call": b"module m;\nfn f() { g() = 1; }\n",
    # S1.8b: `extern C fn(..)` pointer types (C++ R6a.7) and pointer type arguments (H2.3a scan:
    # `*` before `>` / `,` / `*` / `?` / `[` / `)`, `const` pointee); `b * c` stays a product.
    "render-extern-c-fn": (b"module m;\nextern C fn hook(flush: extern C fn());\n"
                           b"struct S { a: extern C fn(i32, u8*): i32; b: (extern C fn())?; c: (extern C fn())[2]; }\n"
                           b"fn f(g: &extern C fn(): u8) { let h: extern C fn() = k; }\n"),
    # H9.1 / H9.2: C variadic `...` (imports, pointer types) and `extern C fn` type arguments.
    "render-c-variadic": (b"module m;\nextern C fn printf(f: const c_char*,...): c_int;\n"
                          b"fn f(p: extern C fn(c_int,  ...): c_int) {\n"
                          b"    let s = lib.symbol<extern C fn(c_int, c_int): c_int>(\"add\");\n"
                          b"    let v = lib.symbol<extern C fn(const c_char*, ...): c_int>(\"printf\");\n}\n"),
    # H9.2b: `@link::name` on a c struct field (the load_table symbol).
    "render-link-name-field": (b"module m;\nc struct Vk {\n    @link::name(\"vkCreateThing\")\n"
                               b"    create: extern C fn(c_int): c_int;\n"
                               b"    opt: (extern C fn(): void)?;\n}\n"),
    "render-pointer-type-args": (b"module m;\nfn f() {\n    let a = memory::transmute<void*>(x);\n"
                                 b"    let b = size_of<u8*>() + size_of<const u8*>() + size_of<u8**>();\n"
                                 b"    let c = g<i32*?, u8*[2]>(1); let d = h<(u8*)>(2);\n"
                                 b"    let e = (a < b * c) == (d > 1); let k = a < b * c;\n}\n"),
    "reject-extern-abi": b"module m;\nstruct S { a: extern Rust fn(); }\n",
    "reject-extern-no-fn": b"module m;\nstruct S { a: extern C i32; }\n",
    # S1.8b gap sweep: C++ E0004 chained comparisons (`a < b * c > (d)` is one), E0003
    # `inline` before a non-fn; H3.1c `distinct D: T;`.
    "reject-chained-comparison": b"module m;\nfn f() { let e = a < b * c > (d); }\n",
    "reject-chained-equality": b"module m;\nfn f() { let e = a == b != c; }\n",
    "reject-inline-const": b"module m;\ninline const a: i32 = 1;\n",
    "render-distinct": b"module m;\npub distinct Id:u64;\ndistinct H: void*;\n",
    # S1.8b slice 2: built-in directives (C++ `annotations::table`): attach kinds, argument
    # forms (power of two, `0x1_0`, const names, texts), stacks with `@target`, field stacks,
    # `@build::embed` expressions; refusals mirror C++ E0801 / E0802 / E0803 / E0901 / E0122.
    "render-directives": (b"module m;\n@link::name(\"type\")\npub extern C fn type_(x: c_int): c_int;\n"
                          b"@link::name(\"g\") extern C let g: c_int;\n@link::name(\"h\") export C fn h() {}\n"
                          b"@target::os(\"windows\") @link::dllimport @link::name(\"w\") pub extern C let w: c_int;\n"
                          b"@layout::align(16) struct S { @layout::align(8) a: u8; b: u32; }\n"
                          b"@layout::packed c struct P { a: u8; @layout::bits(3) b: u32; @layout::bits(0x1_0) c: u32; }\n"
                          b"@layout::packed(2) struct Q { x: u8; }\n@layout::align(m::N) c union U { a: u8; }\n"
                          b"@layout::gpu(\"std140\") c struct G { @layout::vec a: f32; b: f32; }\n"),
    "render-embed": (b"module m;\nfn f() {\n    let a = @build::embed(\"x.bin\");\n"
                     b"    let b = @build::embed_text(\"y.txt\").len();\n}\n"),
    "reject-directive-unknown": b"module m;\n@layout::nope struct S { a: u8; }\n",
    # UA.1: `@mine::x` is a user annotation now; an unqualified one stays refused (E0801).
    "reject-directive-user": b"module m;\n@mine struct S { a: u8; }\n",
    "reject-directive-repeat": b"module m;\n@layout::packed @layout::packed struct S { a: u8; }\n",
    "reject-directive-fn": b"module m;\n@layout::align(8) fn f() {}\n",
    "reject-align-three": b"module m;\n@layout::align(3) struct S { a: u8; }\n",
    "reject-align-big": b"module m;\n@layout::align(8589934592) struct S { a: u8; }\n",
    "reject-align-static": b"module m;\n@layout::align(8) let x: u8 = 1;\n",
    "reject-packed-empty": b"module m;\n@layout::packed() struct S { a: u8; }\n",
    "reject-gpu-hlsl": b"module m;\n@layout::gpu(\"hlsl_cbuffer\") c struct G { a: f32; }\n",
    "reject-vec-plain": b"module m;\nc struct G { @layout::vec a: f32; }\n",
    "reject-cb-element": b"module m;\n@layout::cb_element c struct G { a: f32; }\n",
    "reject-link-plain-let": b"module m;\n@link::name(\"x\") let x: u8 = 1;\n",
    "reject-dllimport-fn": b"module m;\n@link::dllimport extern C fn f();\n",
    "reject-embed-decl": b"module m;\n@build::embed(\"x\") let a: u8 = 1;\n",
    "reject-embed-interp": b"module m;\nfn f() { let a = @build::embed($\"x{y}\"); }\n",
    "reject-field-target": b"module m;\nstruct S { @target::os(\"linux\") a: u8; }\n",
    "reject-export-let": b"module m;\nexport C let x: c_int;\n",
    "reject-extern-decl-abi": b"module m;\nextern Rust fn f();\n",
    # S1 slice 9: directive texts decode like C++ `decode_text` (`$"` E0007, escapes) and
    # `@target` values are checked (E0121).
    "render-directive-escapes": (b"module m;\n@layout::gpu(\"std\\u{34}30\") c struct G { a: f32; }\n"
                                 b"@target::os(\"win\\u{64}ows\") @link::name(\"a\\tb\") extern C fn f();\n"),
    "reject-link-interp": b"module m;\n@link::name($\"x{y}\") extern C fn f();\n",
    "reject-gpu-interp": b"module m;\n@layout::gpu($\"std140\") c struct G { a: f32; }\n",
    "reject-link-escape": b"module m;\n@link::name(\"a\\q\") extern C fn f();\n",
    "reject-target-value": b"module m;\n@target::os(\"plan9\") fn f() {}\n",
    "reject-target-interp": b"module m;\n@target::arch($\"x86_64\") fn f() {}\n",
    # S1 slice 9b: C++ `local_names` checks on `[move name]` closure captures (E0100 / E0003).
    "render-capture-scopes": b"module m;\nfn f(a: i32) { let b = 1; if let c = g() { let h = fn[move a, move b, move c]() {}; } }\n",
    "reject-capture-unknown": b"module m;\nfn f(){let x=fn[move y](){};}\n",
    "reject-capture-out-of-block": b"module m;\nfn f() { { let y = 1; } let x = fn[move y]() {}; }\n",
    "reject-capture-twice": b"module m;\nfn f(y: i32) { let x = fn[move y, move y]() {}; }\n",
    "reject-capture-shadowed": b"module m;\nfn f(y: i32) { let x = fn[move y](y: i32) {}; }\n",
    "reject-capture-other-fn": b"module m;\nfn g(y: i32) {}\nfn f() { let x = fn[move y]() {}; }\n",
    # V-009 fixes: test/bench, module annotations, user annotations, struct field defaults + ..,
    # const fn / const for, generic interface bounds, &&T, interface default bodies, align on static.
    "render-v009-grammar": (
        b"@build::feature(\"foo\") module m;\n"
        b"import net;\n"
        b"@meta::annotation(\"struct\", \"field\", \"variant\", \"fn\")\n"
        b"pub struct Tag { pub x: i32 = 1; }\n"
        b"@net::Tag { x: 2 }\n"
        b"pub struct S<T: ops::Mul<f32>> { a: i32 = 0; }\n"
        b"interface I { fn m(self: &Self): i32 { return 1; } }\n"
        b"@codegen::target_feature(\"avx2\")\n"
        b"pub const fn cfn(r: &&mut i32): i32 { let s = Tag { .. }; const for (f in meta::fields<Tag>()) {} return **r; }\n"
        b"@layout::align(16) static G: i32 = 1;\n"
        b"test \"t\" { assert(true); }\n"
        b"@test::tag(\"slow\", \"gpu\")\n"
        b"@test::serial\n"
        b"test \"p\" panics P0001 { assert(false); }\n"
        b"bench \"b\" (b: &mut test::Bencher) {}\n"
    ),
}

DEEP_PROGRAM = """module fmt_cx_check;
import lex;
import layout;
import std::string::StringView;
// SAFETY: every harness source is well-formed UTF-8 where it reaches `view`.
fn view(bytes: Slice<u8>): StringView {{
    unsafe {{
        return StringView.from_utf8_unchecked(bytes);
    }}
}}
fn main(): i32 {{
    let src = @build::embed("src.bin");
    var p = layout::empty();
    layout::parse(view(src), &mut p);
    if (p.failed == 0) {{
        return 1;
    }}
    return 0;
}}
"""


def check_layout(cruxc, probe, work, index, path):
    probe_run = subprocess.run([probe, "--roles", str(path)], capture_output=True, text=True)
    deep = (probe_run.returncode == 1 and probe_run.stdout.split()[:2] == ["error", "2"]) or (
        path.name in CAP_REFUSALS)
    if path.name.startswith("reject-"):
        if probe_run.returncode != 1:
            return f"FAIL {path.name}: C++ accepts a reject- snippet", False, 0
        deep = True
    if probe_run.returncode == 1 and not deep:
        return f"skip {path.name}: C++ rejects ({probe_run.stdout.strip()})", True, 0
    if probe_run.returncode != 0 and not deep:
        return f"FAIL {path.name}: probe {probe_run.returncode} {probe_run.stderr.strip()}", False, 0
    roles, splits, ends = [], [], []
    for line in probe_run.stdout.splitlines() if not deep else []:
        fields = line.split()
        if fields[0] == "r":
            roles += [int(fields[1]), int(fields[2])]
        elif fields[0] == "e":
            ends.append(int(fields[1]))
        else:
            splits.append(int(fields[1]))
    folder = work / f"{index:03d}_{path.stem}"
    shutil.rmtree(folder, ignore_errors=True)
    folder.mkdir(parents=True)
    data = path.read_bytes()
    if deep:
        # C++ E0002 (nesting over its limit) or a reject- snippet: Crux must refuse too (any
        # `failed`), not crash.
        why = "rejects" if path.name.startswith("reject-") else ("cap D-C48" if path.name in CAP_REFUSALS else "E0002")
        (folder / "src.bin").write_bytes(data)
        status, detail = build_and_run(cruxc, folder, DEEP_PROGRAM.format())
        if status != 0:
            return f"FAIL {path.name}: refusal input exit {status} {detail}", False, 0
        return f"ok {path.name}: refused (C++ {why})", True, 0
    # A trailing sentinel keeps every table non-empty; the loops stop before it.
    (folder / "src.bin").write_bytes(data)
    (folder / "roles.bin").write_bytes(words(roles + [0, 0]))
    (folder / "splits.bin").write_bytes(words(splits + [0]))
    (folder / "ends.bin").write_bytes(words(ends + [0]))
    status, detail = build_and_run(cruxc, folder, LAYOUT_PROGRAM.format())
    if status is None:
        return f"FAIL {path.name}: {detail}", False, 0
    if status != 0:
        return f"FAIL {path.name}: exit {status}", False, 0
    return f"ok {path.name}: {len(roles) // 2} C++ roles", True, len(roles) // 2


# `--render` (slice 8): each corpus file goes through the real `fmt-cx` exe (`--stdin
# --stdin-filepath --config`) and `crux fmt` with the same arguments, default options +
# OPTION_SETS: bytes equal, or both refuse (a C++ F0001 refusal needs the Crux F0001 line).
# Slice 6 option matrix: each option non-default once + 2 combos. Name -> (`crux fmt` TOML,
# Crux `Options` assignments).
OPTION_SETS = [
    ("indent-2", "indent_width = 2\n", ["indent_width = 2"]),
    ("width-40", "line_width = 40\n", ["line_width = 40"]),
    ("tabs", "use_tabs = true\n", ["use_tabs = true"]),
    ("braces-next-line", 'brace_style = "next_line"\n', ["braces = .next_line"]),
    ("wrap-preserve", 'wrap = "preserve"\n', ["wrapping = .preserve"]),
    ("wrap-always", 'wrap = "always"\n', ["wrapping = .always"]),
    ("commas-multiline", 'trailing_commas = "multiline"\n', ["commas = .multiline"]),
    ("newline-lf", 'newline = "lf"\n', ["newline = .lf"]),
    ("newline-crlf", 'newline = "crlf"\n', ["newline = .crlf"]),
    ("combo-tabs-next-line", 'use_tabs = true\nline_width = 60\nbrace_style = "next_line"\n'
     'trailing_commas = "multiline"\n',
     ["use_tabs = true", "line_width = 60", "braces = .next_line", "commas = .multiline"]),
    ("combo-wide-always", 'indent_width = 8\nline_width = 120\nwrap = "always"\nnewline = "crlf"\n'
     'trailing_commas = "multiline"\n',
     ["indent_width = 8", "line_width = 120", "wrapping = .always", "newline = .crlf",
      "commas = .multiline"]),
]


RENDER_REFUSE_PROGRAM = """module fmt_cx_check;
import lex;
import layout;
import writer;
fn main(): i32 {{
    var src: u8[{n}] = [{src}];
    var p = layout::empty();
    var f = writer::empty();
    var c = writer::check_empty();
    writer::format_bytes(&src, &mut p, &mut f, &mut c);
    if ({refused} == false) {{
        return 1;
    }}
    return 0;
}}
"""

# Forced safety-net trips (slice 6): format, corrupt one output byte, then `safety_net` must
# refuse with `failed` 6 (F0001). Name -> (source, output byte index, replacement byte).
NET_PROGRAM = """module fmt_cx_check;
import lex;
import layout;
import writer;
import std::string::StringView;
// SAFETY: every harness source is well-formed UTF-8 where it reaches `view`.
fn view(bytes: Slice<u8>): StringView {{
    unsafe {{
        return StringView.from_utf8_unchecked(bytes);
    }}
}}
fn main(): i32 {{
    var src: u8[{n}] = [{src}];
    var p = layout::empty();
    var f = writer::empty();
    var c = writer::check_empty();
    writer::format(view(&src), &mut p, &mut f);
    if (f.failed != 0 || f.out[{at}] != {old}) {{
        return 1;
    }}
    f.out[{at}] = {new};
    writer::safety_net(view(&src), &mut p, &mut f, &mut c);
    if (f.failed != 6) {{
        return 2;
    }}
    // An untouched output passes.
    writer::format_checked(view(&src), &mut p, &mut f, &mut c);
    if (f.failed != 0) {{
        return 3;
    }}
    return 0;
}}
"""
NET_SOURCE = b"module m;\nconst a: i32 = 1;\nfn f(x: i32) { g(x); }\n"
NET_TRIPS = {
    # `a` -> `b`: the token signature differs.
    "net-signature": (NET_SOURCE.index(b"a:"), ord("a"), ord("b")),
    # `;\n` -> `; `: same signature, but the output is not a fixpoint (reformat breaks the line).
    "net-fixpoint": (NET_SOURCE.index(b";\n") + 1, ord("\n"), ord(" ")),
    # `{` -> `(`: the output no longer parses.
    "net-reparse": (NET_SOURCE.index(b"{"), ord("{"), ord("(")),
}
# The output equals NET_SOURCE up to the first `{` (only the body breaks), so these source
# indices are output indices (the program checks the old byte: exit 1 otherwise).


def check_net(cruxc, work, name, at, old, new):
    folder = work / name
    shutil.rmtree(folder, ignore_errors=True)
    folder.mkdir(parents=True)
    data = NET_SOURCE
    status, detail = build_and_run(cruxc, folder, NET_PROGRAM.format(
        n=len(data), src=", ".join(str(b) for b in data), at=at, old=old, new=new))
    if status != 0:
        return f"FAIL {name}: safety net exit {status} {detail}", False, 0
    return f"ok {name}: refused (F0001)", True, 0


# Out-of-range widths refuse like C++ E0005 (`failed` 7), before any parse.
BAD_OPTIONS = {"options-indent-0": "f.options.indent_width = 0;",
               "options-width-241": "f.options.line_width = 241;"}


def check_bad_options(cruxc, work, name, assign):
    folder = work / name
    shutil.rmtree(folder, ignore_errors=True)
    folder.mkdir(parents=True)
    data = b"module m;\n"
    program = RENDER_REFUSE_PROGRAM.replace("    writer::format_bytes",
                                            f"    {assign}\n    writer::format_bytes")
    status, detail = build_and_run(cruxc, folder, program.format(
        n=len(data), src=", ".join(str(b) for b in data), refused="(f.failed == 7)"))
    if status != 0:
        return f"FAIL {name}: exit {status} {detail}", False, 0
    return f"ok {name}: refused (E0005)", True, 0


# Inputs `crux fmt` accepts but the Crux side refuses by a fixed cap (no stack-derived limits in
# Crux): `$"` nesting over `lex::max_nesting` (D-C48). Crux must refuse them with the nesting-cap
# code (`failed` 5 = exit 10), not crash and not any other parse error.
CAP_REFUSALS = {"deep-interpolation.cx"}


def run_formatter(command, folder, data, name, toml):
    """`crux fmt` or `fmt-cx` over stdin with config `toml`: (output bytes, "") or (None, stderr)."""
    config = folder / f"{name}.toml"
    config.write_text(toml, encoding="utf-8")
    run = subprocess.run(command + ["--stdin", "--stdin-filepath", str(folder / "in.cx"),
                                    "--config", str(config)], input=data, capture_output=True,
                         timeout=120)
    if run.returncode != 0:
        why = run.stderr.decode("utf-8", "replace").strip()
        return None, why or f"exit {run.returncode}"
    return run.stdout, ""


def differ(fmt_cx, crux, folder, data, name, toml):
    """None when `fmt-cx` == `crux fmt` (bytes, or both refuse), else what differs."""
    want, why = run_formatter([crux, "fmt"], folder, data, name, toml)
    got, crux_why = run_formatter([fmt_cx], folder, data, name, toml)
    if want is None:
        if got is not None:
            return f"C++ refuses ({why.splitlines()[0]}), Crux formats"
        if "F0001" in why and "F0001" not in crux_why:
            return f"C++ F0001, Crux refuses otherwise ({crux_why.splitlines()[-1]})"
        return None
    if got is None:
        return f"Crux refuses ({crux_why.splitlines()[-1]})"
    if got != want:
        at = next((i for i, (a, b) in enumerate(zip(got, want)) if a != b), min(len(got), len(want)))
        return f"bytes differ at {at} (line {want[:at].count(b'\n') + 1}), {len(got)} vs {len(want)}"
    return None


def check_render(fmt_cx, crux, work, index, path):
    folder = work / f"{index:03d}_{path.stem}"
    shutil.rmtree(folder, ignore_errors=True)
    folder.mkdir(parents=True)
    data = path.read_bytes()
    size = 0
    for name, toml, _ in [("default", "", [])] + OPTION_SETS:
        problem = differ(fmt_cx, crux, folder, data, name, toml)
        if problem and path.name in CAP_REFUSALS and problem.startswith("Crux refuses"):
            return f"skip {path.name}: Crux cap refuses (D-C48)", True, 0
        if problem:
            return f"FAIL {path.name}: options {name}: {problem}", False, 0
        if name == "default":
            size = len(run_formatter([crux, "fmt"], folder, data, name, toml)[0] or b"")
            if size == 0 and data:
                return f"ok {path.name}: refused", True, 0
    return f"ok {path.name}: {size} bytes x {len(OPTION_SETS) + 1} option sets", True, size


# `--fuzz` (slice 8): differential over the C++ `crux-fuzz-formatter` seed set (the replay dirs in
# CMakeLists.txt) plus MUTANTS seeded mutations of each (fixed RNG seed): bytes equal or both
# refuse. Mutations: delete / duplicate / swap a range, insert a token, truncate.
FUZZ_DIRS = ["examples", "tests/fuzz/regressions", "tests/fuzz/text", "tests/fuzz/r4"]
FUZZ_FMT_DIR = "tests/fuzz/fmt"  # formatter-only seeds (built-in directives, S1 slice 9)
MUTANTS = 24
FUZZ_TOKENS = [b"{", b"}", b"(", b")", b";", b",", b"\n", b"//x\n", b"/*c*/", b"$\"{a}\"", b"fn ",
               b"let ", b"match x {", b"=>", b"<", b">", b"::", b"\"", b"'", b"@", b"\r\n", b" "]


def mutate(data, rng):
    if not data:
        return rng.choice(FUZZ_TOKENS)
    n = len(data)
    a = rng.randrange(n)
    b = min(n, a + rng.randrange(1, 64))
    kind = rng.randrange(5)
    if kind == 0:
        return data[:a] + data[b:]
    if kind == 1:
        return data[:b] + data[a:b] + data[b:]
    if kind == 2:
        c = rng.randrange(n)
        d = min(n, c + (b - a))
        if c < a:
            a, b, c, d = c, d, a, b
        if b > c:
            return data[:a] + data[b:]
        return data[:a] + data[c:d] + data[b:c] + data[a:b] + data[d:]
    if kind == 3:
        return data[:a] + rng.choice(FUZZ_TOKENS) + data[a:]
    return data[:a]


def fuzz_inputs():
    # Git-tracked seeds only (as `corpus`): ignored build output under a seed dir (a package's
    # `.coval/` cache in the main tree) reshuffled every mutant after it, so the run differed
    # between a clean worktree and the main tree.
    def tracked(dirs):
        return sorted(ROOT / name for name in tracked_names(ROOT, dirs) if (ROOT / name).is_file())
    seeds = tracked(FUZZ_DIRS)
    # Formatter-only seeds go after the shared set, so they do not reshuffle its mutants.
    seeds += tracked([FUZZ_FMT_DIR])
    rng = random.Random(8)
    inputs = []
    for seed in seeds:
        data = seed.read_bytes()
        name = seed.relative_to(ROOT).as_posix()
        # A GAP_FILES seed still draws its mutants (later seeds keep theirs) but none run.
        gap = name in GAP_FILES
        if not gap:
            inputs.append((name, data))
        for k in range(MUTANTS):
            mutant = mutate(data, rng)
            if not gap:
                inputs.append((f"{name}#{k}", mutant))
    return seeds, inputs


def check_fuzz(fmt_cx, crux, work, index, name, data):
    folder = work / f"fuzz{index:05d}"
    folder.mkdir(parents=True, exist_ok=True)
    problem = differ(fmt_cx, crux, folder, data, "default", "")
    if problem:
        (work / f"mismatch{index:05d}.cx").write_bytes(data)
        if pathlib.PurePosixPath(name.split("#")[0]).name in CAP_REFUSALS and \
           problem.startswith("Crux refuses"):
            return f"skip {name}: Crux cap refuses (D-C48)", True
        return f"FAIL {name}: {problem} (input mismatch{index:05d}.cx)", False
    shutil.rmtree(folder, ignore_errors=True)
    return f"ok {name}", True


# `--cli` (slice 8): the exe's own behavior (exit codes, stdin, directory walk, config lookup,
# untouched files) in a scratch tree.
UGLY = b"module m;\nfn f( a:i32 ) {   g(a); }\n"
PRETTY = b"module m;\nfn f(a: i32) {\n    g(a);\n}\n"
PRETTY_2 = b"module m;\nfn f(a: i32) {\n  g(a);\n}\n"
# S1.9b: `--help` bytes, pinned across the move of help_text() to a raw `"""` literal.
HELP = (b"fmt-cx [FILE|DIR|@LIST]... [--check] [--config PATH]\n"
        b"fmt-cx --stdin --stdin-filepath PATH [--check] [--config PATH]\n"
        b"DIR: every .cx file below it (hidden and build directories and links skipped). @LIST: one\n"
        b"UTF-8 path per line, relative to the current directory.\n"
        b"Files are replaced only after all inputs format safely.\n"
        b"Exit: 0 success, 1 needs formatting in check mode, 2 error.\n")


def check_cli(fmt_cx, crux, work):
    root = work / "cli"
    shutil.rmtree(root, ignore_errors=True)
    failures = []

    def run(*args, data=None, cwd=None):
        return subprocess.run([fmt_cx, *map(str, args)], input=data, capture_output=True,
                              cwd=cwd or root, timeout=60)

    def expect(label, condition, detail=""):
        if not condition:
            failures.append(f"FAIL cli {label} {detail}".rstrip())

    tree = {
        "a.cx": UGLY, "ok.cx": PRETTY, "sub/b.cx": UGLY, "sub/deep/crux-fmt.toml": b"indent_width = 2\n",
        "sub/deep/c.cx": UGLY, ".hidden/h.cx": UGLY, "build/x.cx": UGLY, "vendor/v.cx": UGLY,
        "notes.txt": b"x", "bad.cx": b"module m;\nfn f( {\n",
    }
    for name, data in tree.items():
        (root / name).parent.mkdir(parents=True, exist_ok=True)
        (root / name).write_bytes(data)
    # --stdin: formatted bytes on stdout; --check over stdin: exit 1 + the name on stderr.
    r = run("--stdin", "--stdin-filepath", "in.cx", data=UGLY)
    expect("stdin", (r.returncode, r.stdout) == (0, PRETTY), r.stderr)
    r = run("--stdin", "--stdin-filepath", "sub/deep/in.cx", data=UGLY)
    expect("stdin-config", (r.returncode, r.stdout) == (0, PRETTY_2), r.stderr)
    r = run("--stdin", "--stdin-filepath", "in.cx", "--check", data=UGLY)
    expect("stdin-check", r.returncode == 1 and b"needs formatting" in r.stderr, r.returncode)
    r = run("--stdin", "--check", "--stdin-filepath", "in.cx", data=PRETTY)
    expect("stdin-check-clean", (r.returncode, r.stdout, r.stderr) == (0, b"", b""), r.stderr)
    # --check over a directory: exit 1, the unformatted files listed (hidden / build / vendor
    # skipped), nothing written.
    r = run("--check", "sub", "a.cx", "ok.cx")
    listed = sorted(line.rsplit(os.sep, 1)[-1] for line in r.stderr.decode().splitlines())
    expect("check", r.returncode == 1 and listed == ["a.cx", "b.cx", "c.cx"], r.stderr)
    expect("check-no-write", (root / "a.cx").read_bytes() == UGLY)
    r = run("--check", "ok.cx")
    expect("check-clean", (r.returncode, r.stderr) == (0, b""), r.stderr)
    # A refused input: exit 2, no file touched (all inputs format before any write).
    r = run(".", "bad.cx")
    expect("refuse", r.returncode == 2 and b"FMT0003" in r.stderr, r.stderr)
    expect("refuse-no-write", (root / "a.cx").read_bytes() == UGLY)
    (root / "bad.cx").unlink()
    # Write mode: a directory walk rewrites the unformatted files (config from the nested dir),
    # leaves formatted / skipped ones alone (mtime kept).
    old = (root / "ok.cx").stat().st_mtime_ns
    time.sleep(0.05)
    r = run(".")
    expect("write", r.returncode == 0, r.stderr)
    expect("write-a", (root / "a.cx").read_bytes() == PRETTY)
    expect("write-nested-config", (root / "sub/deep/c.cx").read_bytes() == PRETTY_2)
    expect("write-unchanged-mtime", (root / "ok.cx").stat().st_mtime_ns == old)
    expect("skip-hidden", (root / ".hidden/h.cx").read_bytes() == UGLY)
    expect("skip-build", (root / "build/x.cx").read_bytes() == UGLY)
    expect("skip-vendor", (root / "vendor/v.cx").read_bytes() == UGLY)
    r = run("--check", ".")
    expect("idempotent", (r.returncode, r.stderr) == (0, b""), r.stderr)
    # Config lookup from a nested directory = `crux fmt`'s.
    (root / "sub/deep/c.cx").write_bytes(UGLY)
    want = subprocess.run([crux, "fmt", "--stdin", "--stdin-filepath", "sub/deep/c.cx"], input=UGLY,
                          capture_output=True, cwd=root).stdout
    expect("config-oracle", want == PRETTY_2)
    r = run("sub/deep/c.cx")
    expect("config-file", (root / "sub/deep/c.cx").read_bytes() == want, r.stderr)
    # @LIST, errors: unknown option / bad config key / duplicate file / missing file -> exit 2.
    (root / "a.cx").write_bytes(UGLY)
    (root / "list.txt").write_bytes(b"\xef\xbb\xbfa.cx\r\n\r\n")
    r = run("@list.txt")
    expect("list", r.returncode == 0 and (root / "a.cx").read_bytes() == PRETTY, r.stderr)
    # S1.9b slice 4: the list is validated before any path is used (C++ `response_file`): a
    # NUL line / a non-UTF-8 line is FMT0001 `@LIST:LINE`, the earlier line first, nothing written.
    (root / "a.cx").write_bytes(UGLY)
    nul, utf8 = b"path contains a NUL byte", b"path is not valid UTF-8"
    for label, data, want in (("list-nul", b"a.cx\n\nb\x00.cx\n\xff.cx\n", b"@nul.txt:3: " + nul),
                              ("list-utf8", b"a.cx\n\xff.cx\nb\x00.cx\n", b"@nul.txt:2: " + utf8),
                              ("list-same-line", b"\xff\x00.cx\n", b"@nul.txt:1: " + nul)):
        (root / "nul.txt").write_bytes(data)
        r = run("@nul.txt")
        expect(label, r.returncode == 2 and r.stderr.startswith(b"FMT0001: " + want)
               and (root / "a.cx").read_bytes() == UGLY, r.stderr)
        oracle = subprocess.run([crux, "fmt", "@nul.txt"], capture_output=True, cwd=root)
        expect(label + "-oracle", oracle.returncode == 2 and want in oracle.stderr, oracle.stderr)
    # A config that is not UTF-8: refused as TOML (C++ toml++ "invalid utf-8 sequence").
    (root / "bad.toml").write_bytes(b"# \xff\nindent_width = 2\n")
    r = run("--config", "bad.toml", "a.cx")
    expect("config-utf8", r.returncode == 2 and b"invalid formatter TOML" in r.stderr
           and b"line 1" in r.stderr, r.stderr)
    oracle = subprocess.run([crux, "fmt", "--config", "bad.toml", "a.cx"], capture_output=True, cwd=root)
    expect("config-utf8-oracle", oracle.returncode == 2 and b"invalid formatter TOML" in oracle.stderr,
           oracle.stderr)
    r = run("--bogus")
    expect("unknown-option", r.returncode == 2 and r.stderr.startswith(b"FMT0001"), r.stderr)
    (root / "bad.toml").write_bytes(b"tabs = true\n")
    r = run("--config", "bad.toml", "a.cx")
    expect("bad-config", r.returncode == 2 and b"unknown formatter setting 'tabs'" in r.stderr,
           r.stderr)
    (root / "bad.toml").write_bytes(b"line_width = 300\n")
    r = run("--config", "bad.toml", "a.cx")
    expect("config-range", r.returncode == 2 and b"invalid formatter setting" in r.stderr, r.stderr)
    r = run("a.cx", "a.cx")
    expect("duplicate", r.returncode == 2 and b"duplicate formatter target" in r.stderr, r.stderr)
    r = run("missing.cx")
    expect("missing", r.returncode == 2 and b"FMT0002" in r.stderr, r.stderr)
    r = run()
    expect("no-operand", r.returncode == 2, r.stderr)
    r = run("--stdin", data=UGLY)
    expect("stdin-no-path", r.returncode == 2, r.stderr)
    # Dedup + write target are canonical paths (C++ `fs::canonical`): a link operand writes
    # through to its target, link + target named together is a duplicate (POSIX only: Windows
    # symlinks need a privilege).
    if os.name != "nt":
        (root / "real.cx").write_bytes(UGLY)
        (root / "link.cx").symlink_to("real.cx")
        r = run("link.cx")
        expect("link-write", r.returncode == 0 and (root / "link.cx").is_symlink()
               and (root / "real.cx").read_bytes() == PRETTY, r.stderr)
        r = run("link.cx", "real.cx")
        expect("link-duplicate", r.returncode == 2 and b"duplicate formatter target" in r.stderr,
               r.stderr)
    else:
        # The same file spelled in another case is one target.
        r = run("a.cx", "A.CX")
        expect("case-duplicate", r.returncode == 2 and b"duplicate formatter target" in r.stderr,
               r.stderr)
    # Many files: a directory of 300 (one sorted walk, one dedup pass) formats each once.
    many = root / "many"
    many.mkdir()
    for n in range(300):
        (many / f"f{n:03}.cx").write_bytes(UGLY)
    r = run("many", "many/f007.cx", "many")
    expect("many", r.returncode == 0 and all((many / f"f{n:03}.cx").read_bytes() == PRETTY
                                              for n in range(300)), r.stderr)
    # S1 slice 9b: the `fmt-cx` CLI limits added from D-C258.
    (root / "a.cx").write_bytes(UGLY)
    r = run("--format", "human", "--check", "a.cx")
    expect("format-human", r.returncode == 1, r.stderr)
    r = run("--help")
    expect("help", r.returncode == 0 and r.stdout == HELP, r.stderr)
    r = run("-", "--stdin-filepath", "in.cx", data=UGLY)
    expect("dash-stdin", (r.returncode, r.stdout) == (0, PRETTY), r.stderr)
    # s1-9b4 nit (D788): a directory entry whose name is not UTF-8 (a lone surrogate on Windows,
    # a 0xFF byte on POSIX) is walked: listed by its lossy name, rewritten. Windows C++ engine
    # (`CRUX_FMT_ENGINE=cxx`) converts the path through the ANSI code page and refuses the
    # whole run instead (FMT0002, nothing written); fmt-cx = shipped default keeps the walk.
    odd = "x\ud800.cx" if os.name == "nt" else os.fsdecode(b"x\xff.cx")
    seen = {}
    for tool, command in (("cx", [fmt_cx]), ("cpp", [crux, "fmt"])):
        folder = root / ("odd-" + tool)
        folder.mkdir()
        (folder / odd).write_bytes(UGLY)
        (folder / "a.cx").write_bytes(UGLY)
        check = subprocess.run(command + ["--check", "."], capture_output=True, cwd=folder, timeout=60)
        write = subprocess.run(command + ["."], capture_output=True, cwd=folder, timeout=60)
        names = [line.rsplit(os.sep.encode(), 1)[-1] for line in check.stderr.splitlines()]
        seen[tool] = (check.returncode, names, write.returncode, (folder / odd).read_bytes())
    expect("non-utf8-entry", seen["cx"][0] == 1 and len(seen["cx"][1]) == 2
           and seen["cx"][2] == 0 and seen["cx"][3] == PRETTY, seen)
    if os.name == "nt":
        cpp = seen["cpp"]
        expect("non-utf8-entry-cxx", cpp[0] == 2 and cpp[1][0].startswith(b"FMT0002")
               and cpp[3] == UGLY, cpp)
    failures += check_swap(crux, work)
    return failures


def check_swap(crux, work):
    """D-C261: `crux fmt` runs the `fmt-cx` beside it (output + exit 0 / 1 pass through), C++ for
    `--format json`, no operand, any fmt-cx exit 2 (C++ line:col diagnostics), or
    `CRUX_FMT_ENGINE=cxx`; standard input is read once and reaches both engines."""
    failures = []
    root = work / "swap"
    root.mkdir()

    def expect(label, condition, detail=""):
        if not condition:
            failures.append(f"FAIL swap {label} {detail}".rstrip())

    env = {k: v for k, v in os.environ.items() if k != "CRUX_FMT_ENGINE"}

    def fmt(*args, data=None, cxx=False, exe=crux):
        run_env = dict(env, CRUX_FMT_ENGINE="cxx") if cxx else env
        return subprocess.run([str(exe), "fmt", *map(str, args)], input=data, capture_output=True,
                              cwd=root, env=run_env, timeout=60)

    (root / "a.cx").write_bytes(UGLY)
    (root / "bad.cx").write_bytes(b"module m;\nfn f( {\n")
    # Real fmt-cx beside the build's crux: same results as the C++ path.
    r = fmt("--stdin", "--stdin-filepath", "in.cx", data=UGLY)
    expect("stdin", (r.returncode, r.stdout) == (0, PRETTY), r.stderr)
    r = fmt("--check", "a.cx")
    expect("check", r.returncode == 1 and b"needs formatting" in r.stderr, r.stderr)
    # fmt-cx exit 2 -> C++ re-run: its line:col diagnostics, for files and the same stdin bytes.
    r = fmt("bad.cx")
    expect("refuse-cxx", r.returncode == 2 and b"bad.cx:2:" in r.stderr, r.stderr)
    r = fmt("--stdin", "--stdin-filepath", "in.cx", data=b"module m;\nfn f( {\n")
    expect("refuse-stdin-cxx", r.returncode == 2 and b"in.cx:2:" in r.stderr, r.stderr)
    # A stub fmt-cx (prints "stub", exit 1) beside a copy of crux proves which engine ran.
    cruxc = pathlib.Path(crux).with_name("cruxc" + pathlib.Path(crux).suffix)
    alone = root / "bin"
    alone.mkdir()
    copy = alone / pathlib.Path(crux).name
    shutil.copy(crux, copy)
    r = fmt("--check", "a.cx", exe=copy)
    expect("missing-fmt-cx", r.returncode == 1 and b"needs formatting" in r.stderr, r.stderr)
    (root / "stub.cx").write_text("module stub;\nimport std::io;\nfn main(): i32 fails io::Error {\n"
                                  "    try io::println(\"stub\");\n    return ok(1);\n}\n",
                                  encoding="utf-8")
    stub = alone / ("fmt-cx" + pathlib.Path(crux).suffix)
    build = subprocess.run([str(cruxc), "build", str(root / "stub.cx"), "-o", str(stub)],
                           capture_output=True, text=True)
    expect("stub-build", build.returncode == 0, build.stdout + build.stderr)
    if build.returncode == 0:
        r = fmt("--check", "a.cx", exe=copy)
        expect("spawn", (r.returncode, r.stdout.strip()) == (1, b"stub"), r.stderr)
        r = fmt("--stdin", "--stdin-filepath", "in.cx", data=UGLY, exe=copy)
        expect("spawn-stdin", (r.returncode, r.stdout.strip()) == (1, b"stub"), r.stderr)
        r = fmt("--check", "a.cx", exe=copy, cxx=True)
        expect("engine-cxx", r.returncode == 1 and b"needs formatting" in r.stderr, r.stdout)
        r = fmt("--format", "json", "--check", "a.cx", exe=copy)
        expect("json-cxx", r.returncode == 1 and r.stdout.startswith(b"{"), r.stdout)
    return failures


def build_and_run(cruxc, folder, program):
    shutil.copy(LEXER, folder / "lex.cx")
    shutil.copy(LAYOUT, folder / "layout.cx")
    shutil.copy(WRITER, folder / "writer.cx")
    main = folder / "main.cx"
    main.write_text(program, encoding="utf-8")
    exe = folder / ("check.exe" if os.name == "nt" else "check")
    build = subprocess.run([cruxc, "build", str(main), "-o", str(exe)], capture_output=True,
                           text=True)
    if build.returncode != 0:
        return None, f"build\n{build.stdout}{build.stderr}"
    run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
    return run.returncode, ""


def check(cruxc, probe, work, index, path):
    probe_run = subprocess.run([probe, str(path)], capture_output=True, text=True)
    data = path.read_bytes()
    folder = work / f"{index:03d}_{path.stem}"
    shutil.rmtree(folder, ignore_errors=True)
    folder.mkdir(parents=True)
    # The bytes and C++ tables ride @build::embed files: a corpus file (declare.cx) outgrows
    # the 1 MiB cap on one array-literal value.
    (folder / "src.bin").write_bytes(data)
    expect = path.stem.split("-")[0] + "-" if path.parent.name == "snippets" else ""
    if probe_run.returncode != 0:
        fields = probe_run.stdout.split()
        if len(fields) != 4 or fields[0] != "error":
            return f"FAIL {path.name}: probe {probe_run.returncode} {probe_run.stderr.strip()}", False, 0
        if expect == "ok-":
            return f"FAIL {path.name}: C++ rejects an ok- snippet ({fields})", False, 0
        code, start, end = (int(x) for x in fields[1:])
        # E0002 (`$"` nesting): the C++ limit is stack-derived per host, the Crux one a fixed cap
        # (D-C48), so only the code must match, not the span.
        mismatch = (f"t.error != {code}" if code == 2 else
                    f"t.error != {code} || t.start != {start} || t.end != {end}")
        status, detail = build_and_run(
            cruxc, folder, ERROR_PROGRAM.format(mismatch=mismatch))
        if status is None:
            return f"FAIL {path.name}: {detail}", False, 0
        if status != 0:
            return f"FAIL {path.name}: exit {status} (C++ E{code:04d} {start}..{end})", False, 0
        return f"ok {path.name}: E{code:04d} {start}..{end}", True, 0
    if expect == "err-":
        return f"FAIL {path.name}: C++ accepts an err- snippet", False, 0
    want = [int(x) for x in probe_run.stdout.split()]
    (folder / "want.bin").write_bytes(words(want))
    status, detail = build_and_run(cruxc, folder, PROGRAM.format())
    if status is None:
        return f"FAIL {path.name}: {detail}", False, 0
    if status != 0:
        if status >= 10:
            piece = status - 10
            detail = f" at piece {piece} (C++ {want[piece * 3:piece * 3 + 3]})"
        return f"FAIL {path.name}: exit {status}{detail}", False, 0
    return f"ok {path.name}: {len(want) // 3} pieces", True, len(want) // 3


def cli_or_fuzz(mode, fmt_cx, crux, work):
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    if mode == "--cli":
        failures = check_cli(fmt_cx, crux, work)
        for line in failures:
            print(line)
        print(f"fmt-cx cli: {len(failures)} failed")
    else:
        seeds, inputs = fuzz_inputs()
        with concurrent.futures.ThreadPoolExecutor(max_workers=JOBS) as pool:
            results = list(pool.map(lambda job: check_fuzz(fmt_cx, crux, work, job[0], *job[1]),
                                    enumerate(inputs)))
        failures = [line for line, passed in results if not passed]
        skipped = sum(1 for line, _ in results if line.startswith("skip"))
        for line in failures:
            print(line)
        print(f"fmt-cx fuzz: {len(seeds)} seeds, {len(inputs)} inputs, {skipped} cap skips, "
              f"{len(failures)} mismatches")
    if not failures:
        shutil.rmtree(work, ignore_errors=True)
    return 1 if failures else 0


def main():
    job_guard.die_with_me()  # a killed harness takes its crux fmt / fmt-cx children with it
    args = sys.argv[1:]
    layout = bool(args) and args[0] == "--layout"
    render = bool(args) and args[0] == "--render"
    mode = args[0] if args and args[0] in ("--cli", "--fuzz") else ""
    if layout or render or mode:
        args = args[1:]
    if len(args) < 3 or render and len(args) < 4:
        print(__doc__)
        return 2
    if mode:
        return cli_or_fuzz(mode, args[0], args[1], pathlib.Path(args[2]))
    fmt_cx = ""
    if render:
        fmt_cx = args.pop(2)
    cruxc, probe, work = args[0], args[1], pathlib.Path(args[2])
    work.mkdir(parents=True, exist_ok=True)
    files = [pathlib.Path(p) for p in args[3:]]
    if render:
        if not files:
            files = corpus(goldens=True)
            snippets = work / "render-snippets"
            snippets.mkdir(exist_ok=True)
            for name, data in {**LAYOUT_SNIPPETS, **RENDER_SNIPPETS}.items():
                case = snippets / f"{name}.cx"
                case.write_bytes(data)
                files.append(case)
        with concurrent.futures.ThreadPoolExecutor(max_workers=JOBS) as pool:
            results = list(pool.map(lambda job: check_render(fmt_cx, probe, work, *job),
                                    enumerate(files)))
            if not args[3:]:
                results += list(pool.map(lambda item: check_net(cruxc, work, item[0], *item[1]),
                                         NET_TRIPS.items()))
                results += list(pool.map(lambda item: check_bad_options(cruxc, work, *item),
                                         BAD_OPTIONS.items()))
        failed = sum(1 for _, passed, _ in results if not passed)
        for line, _, _ in results:
            print(line)
        checked = sum(1 for line, _, _ in results if line.startswith("ok"))
        refused = sum(1 for line, _, _ in results if line.endswith(": refused"))
        size = sum(count for _, _, count in results)
        print(f"fmt-cx render: {checked} files match ({size} output bytes, {refused} refused), "
              f"{failed} failed")
        if failed == 0:
            shutil.rmtree(work, ignore_errors=True)
        return 1 if failed or checked == 0 else 0
    if layout:
        if not files:
            files = corpus()
            snippets = work / "layout-snippets"
            snippets.mkdir(exist_ok=True)
            for name, data in {**LAYOUT_SNIPPETS, **LOAD_SNIPPETS}.items():
                case = snippets / f"{name}.cx"
                case.write_bytes(data)
                files.append(case)
        with concurrent.futures.ThreadPoolExecutor(max_workers=JOBS) as pool:
            results = list(pool.map(lambda job: check_layout(cruxc, probe, work, *job),
                                    enumerate(files)))
        failed = sum(1 for _, passed, _ in results if not passed)
        for line, _, _ in results:
            print(line)
        checked = sum(1 for line, _, _ in results if line.startswith("ok"))
        roles = sum(count for _, _, count in results)
        print(f"fmt-cx layout: {checked} files match ({roles} C++ roles), {failed} failed")
        if failed == 0:
            shutil.rmtree(work, ignore_errors=True)
        return 1 if failed or checked == 0 else 0
    if not files:
        files = corpus()
        snippets = work / "snippets"
        snippets.mkdir(exist_ok=True)
        for name, data in SNIPPETS.items():
            case = snippets / f"{name}.cx"
            case.write_bytes(data)
            files.append(case)
    with concurrent.futures.ThreadPoolExecutor(max_workers=JOBS) as pool:
        results = list(pool.map(lambda job: check(cruxc, probe, work, *job), enumerate(files)))
        if not args[3:]:
            results += list(pool.map(lambda item: check_cap(cruxc, work, item[0], *item[1]),
                                     CAP_CASES.items()))
    failed = 0
    for line, passed, _ in results:
        print(line)
        failed += not passed
    checked = sum(1 for line, _, _ in results if line.startswith("ok"))
    pieces = sum(count for _, _, count in results)
    print(f"fmt-cx lexer: {checked} files match ({pieces} pieces), {failed} failed")
    if failed == 0:
        shutil.rmtree(work, ignore_errors=True)
    return 1 if failed or checked == 0 else 0


if __name__ == "__main__":
    sys.exit(main())
