"""ctest c-header-roundtrip (RF2.b2, docs/architecture/library-output.md "C header emit"): the
header `cruxc build --lib .. --emit-header` writes, read back by `crux bind-c`, gives the
declarations the Crux source has.

Usage: python -I tests/interop_twins/test_c_header_roundtrip.py <crux> <cruxc> <work_dir>

- fixture = test_c_header.py's module (records, union, enum, opaque, distinct, Simd field,
  callback); shared + static headers.
- bind-c binds everything but the header's own function-like macros (a `Simd` field included).
- signatures: every `export C fn` = one bound `extern C fn` (parameter names, types, result),
  modulo what C cannot carry (`c enum` / `distinct` -> their repr, nullability of pointers).
- records: size / align / field offsets equal three ways: cruxc on the source, cruxc on the bound
  module, clang (bind-c manifest); field types equal like signatures; enum values equal.
- the guard: a host that lays records out unlike Crux (`-fpack-struct`) or a hand-edited header
  record fails the host build at its `_Static_assert`s.
"""
import json
import os
import re
import shutil
import subprocess
import sys
import tomllib
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parent.parent / "scripts"))
import test_c_header as fixture  # noqa: E402
import vendor_c  # noqa: E402

WINDOWS = os.name == "nt"
TARGET = "windows-x64" if WINDOWS else "linux-x64"
failures = []
# The header's own macros (`API_ALIGNOF`, ..) are function-like or not constants: never bound.
EXPECTED_SKIPS = {"macro API_ALIGNOF", "macro API_ALIGNAS", "macro API_STATIC_ASSERT"}
# C scalar spellings bind-c picks for what Crux spells with fixed widths (both targets: LP64 / LLP64
# agree on these).
SCALARS = {"c_int": "i32", "c_uint": "u32", "c_uchar": "u8", "c_schar": "i8", "c_short": "i16",
           "c_ushort": "u16", "c_longlong": "i64", "c_ulonglong": "u64", "c_bool": "bool"}


def run(args, **kw):
    return subprocess.run([str(a) for a in args], capture_output=True, text=True, timeout=240, **kw)


def check(label, ok, detail=""):
    if not ok:
        failures.append(f"{label}: {detail}")
        print(f"FAIL {label}: {detail}")


def split_top(text):
    """`a: T, f: extern C fn(i32, i32): i32` -> top-level comma parts."""
    parts, depth, start = [], 0, 0
    for i, ch in enumerate(text):
        if ch in "([":
            depth += 1
        elif ch in ")]":
            depth -= 1
        elif ch == "," and depth == 0:
            parts.append(text[start:i])
            start = i + 1
    if text[start:].strip():
        parts.append(text[start:])
    return [p.strip() for p in parts]


def normal(type_text, aliases):
    """One spelling for what C carries: no nullability marks / grouping parentheses, `c_*`
    scalars as fixed widths, enum / distinct / typedef names as what they stand for."""
    t = type_text.strip()
    t = t.replace("?", "")
    t = re.sub(r"\((const [^()]*\*)\)", r"\1", t)
    while t.startswith("(") and t.endswith(")"):
        t = t[1:-1].strip()
    for _ in range(4):
        t = re.sub(r"\b\w+\b", lambda m: aliases.get(m.group(0), SCALARS.get(m.group(0),
                                                                              m.group(0))), t)
    return re.sub(r"\s+", " ", t)


def functions(text, pattern, aliases):
    out = {}
    for m in re.finditer(pattern + r"\s+(\w+)\((.*)\):\s*([^{;]+?)\s*[{;]", text):
        params = []
        for p in split_top(m.group(2)):
            name, _, kind = p.partition(":")
            params.append((name.strip().rstrip("_"), normal(kind, aliases)))
        out[m.group(1)] = (params, normal(m.group(3), aliases))
    return out


def records(text, aliases):
    out = {}
    for m in re.finditer(r"c (struct|union) (\w+) \{\n(.*?)\n\}", text, re.S):
        fields = [(f.group(1), normal(f.group(2), aliases)) for f in
                  re.finditer(r"^\s*(?:pub )?(\w+): (.+);$", m.group(3), re.M)]
        out[m.group(2)] = (m.group(1), fields)
    return out


def layouts(cruxc, source, json_path, module):
    checked = run([cruxc, "check", source, "--emit-layout", json_path])
    check(f"cruxc check {source.name}", checked.returncode == 0, checked.stdout + checked.stderr)
    if checked.returncode:
        return {}
    report = json.loads(json_path.read_text(encoding="utf-8"))
    return {r["name"].removeprefix(module + "."):
            (r["size"], r["align"], [(f["name"], f["offset"]) for f in r["fields"]])
            for r in report["records"] if r["kind"] in ("c struct", "c union")}


def main():
    crux = Path(sys.argv[1]).resolve()
    cruxc = Path(sys.argv[2]).resolve()
    work = Path(sys.argv[3]).resolve()
    clang = vendor_c.find_tool(None, ["clang"])
    host_env = vendor_c.msvc_environment()
    resource = run([clang, "-print-resource-dir"]).stdout.strip()
    if work.exists():
        shutil.rmtree(work)
    work.mkdir(parents=True)
    source = work / "api.cx"
    source.write_bytes(fixture.CRUX_SOURCE.encode())
    source_aliases = {m.group(1): m.group(2) for m in
                      re.finditer(r"(?:c enum|distinct) (\w+): (\w+)", fixture.CRUX_SOURCE)}
    want_fns = functions(fixture.CRUX_SOURCE, r"export C fn", source_aliases)
    want_records = records(fixture.CRUX_SOURCE, source_aliases)
    want_layouts = layouts(cruxc, source, work / "source-layout.json", "api")
    check("fixture parsed", len(want_fns) == 5 and len(want_records) == 3 and
          len(want_layouts) == 3, f"{want_fns} {want_records} {want_layouts}")
    for kind in ("shared", "static"):
        out_dir = work / kind
        header = out_dir / "include" / "api.h"
        out_dir.mkdir()
        built = run([cruxc, "build", source, "--lib", kind, "-o",
                     out_dir / fixture.library_name(kind), "--emit-header", header], cwd=work)
        check(f"{kind} build", built.returncode == 0, built.stdout + built.stderr)
        if built.returncode:
            continue
        bound = out_dir / "bound" / "api.cx"
        bound.parent.mkdir()
        bind = run([crux, "bind-c", "--header", header, "--module", "api", "--target", TARGET,
                    "--out", bound, "--system-include", Path(resource) / "include"])
        check(f"{kind} bind-c", bind.returncode == 0, bind.stdout + bind.stderr)
        if bind.returncode:
            continue
        skipped = {line.removeprefix("warning: bind-c: not bound: ").split(":")[0]
                   for line in bind.stderr.splitlines()
                   if line.startswith("warning: bind-c: not bound: ")}
        # A shared header's `API_API` = `__declspec(dllimport)` on Windows, else (clang is GNUC)
        # `__attribute__((visibility("default")))`: not a constant either way; empty when static.
        expected = EXPECTED_SKIPS | ({"macro API_API"} if kind == "shared" else set())
        # The ABI-check variable (bind-c binds no variables); a Crux host needs no link tie.
        skipped = {name for name in skipped if not name.startswith("variable API_CRUX_ABI_")
                   and name != "variable API_crux_abi_ref"}
        check(f"{kind} bind-c binds every declaration", skipped == expected,
              sorted(skipped ^ expected))
        text = bound.read_text(encoding="utf-8")
        bound_aliases = {m.group(1): m.group(2) for m in
                         re.finditer(r"^pub type (\w+) = (\w+);$", text, re.M)}
        got_fns = functions(text, r"pub extern C fn", bound_aliases)
        for name, want in want_fns.items():
            check(f"{kind} signature {name}", got_fns.get(name) == want,
                  f"want {want} got {got_fns.get(name)}")
        check(f"{kind} no extra functions", set(got_fns) == set(want_fns), sorted(got_fns))
        got_records = records(text, bound_aliases)
        for name, want in want_records.items():
            check(f"{kind} record {name}", got_records.get(name) == want,
                  f"want {want} got {got_records.get(name)}")
        for member, value in (("Kind_circle", 1), ("Kind_square", 2)):
            check(f"{kind} enum {member}",
                  re.search(rf"^pub const {member}: \w+ = {value};$", text, re.M) is not None,
                  text[-600:])
        bound_layouts = layouts(cruxc, bound, out_dir / "bound-layout.json", "api")
        manifest = tomllib.loads((bound.parent / "api.bind-c.toml").read_text(encoding="utf-8"))
        clang_layouts = {i["name"]: (i["size"], i["align"],
                                     [(f["name"], f["offset_bits"] // 8) for f in i["fields"]])
                         for i in manifest.get("item", []) if i["kind"] in ("struct", "union")}
        for name, want in want_layouts.items():
            check(f"{kind} layout {name} (bound Crux)", bound_layouts.get(name) == want,
                  f"want {want} got {bound_layouts.get(name)}")
            check(f"{kind} layout {name} (clang)", clang_layouts.get(name) == want,
                  f"want {want} got {clang_layouts.get(name)}")
        # The guard: a C layout unlike Crux's fails the host build, not the run.
        host_c = out_dir / "host.c"
        host_c.write_bytes(fixture.C_HOST.encode())
        compile_only = [clang, "-std=c11", "-fsyntax-only", "-I", header.parent, host_c]
        good = run(compile_only, env=host_env)
        check(f"{kind} host compiles", good.returncode == 0, good.stderr)
        packed = run(compile_only + ["-fpack-struct=1"], env=host_env)
        check(f"{kind} -fpack-struct host refused", packed.returncode != 0 and
              "static assert" in packed.stderr.lower(), packed.stderr[-800:])
        edited = out_dir / "edited" / "api.h"
        edited.parent.mkdir()
        original = header.read_bytes().decode()
        drifted = re.sub(r"(struct Point \{\n\s*)float x;", r"\1double x;", original, count=1)
        check(f"{kind} edit applies", drifted != original, original[:400])
        edited.write_bytes(drifted.encode())
        stale = run([clang, "-std=c11", "-fsyntax-only", "-I", edited.parent, host_c],
                    env=host_env)
        check(f"{kind} drifted header refused", stale.returncode != 0 and
              "static assert" in stale.stderr.lower(), stale.stderr[-800:])
    if failures:
        print(f"{len(failures)} failure(s)")
        return 1
    print("c-header-roundtrip: all rows pass")
    return 0


if __name__ == "__main__":
    sys.exit(main())
