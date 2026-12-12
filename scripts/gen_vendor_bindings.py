"""Generate or verify committed std vendored-C binding leaves from third_party/vendor/<lib>/bind.toml.

Usage:
  python -I scripts/gen_vendor_bindings.py <lib>|--all --built-root DIR [--crux PATH] [--check]
  python -I scripts/gen_vendor_bindings.py <lib> --built DIR [--crux PATH] [--out PATH] [--check]
"""
import difflib
import os
import re
import subprocess
import sys
import tempfile
import tomllib
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
VENDOR = REPO / "third_party" / "vendor"
BIND_SYS = VENDOR / "_bind_sys"
sys.path.insert(0, str(REPO / "scripts"))
import vendor_c  # noqa: E402


def find_crux(explicit=None):
    if explicit:
        return explicit
    ext = ".exe" if os.name == "nt" else ""
    for candidate in (
        REPO / "build" / f"crux{ext}",
        REPO / "build" / "Release" / f"crux{ext}",
        REPO / "build" / "Fast" / f"crux{ext}",
    ):
        if candidate.is_file():
            return str(candidate)
    raise SystemExit("gen_vendor_bindings: crux binary not found; pass --crux PATH")


def parse_blocks(text):
    """Split raw `crux bind-c` output after `module ...;` into (kind, name, text) blocks."""
    lines = text.splitlines()
    blocks = []
    i = 0
    while i < len(lines) and not lines[i].startswith("module "):
        i += 1
    i += 1  # skip `module ...;`

    def flush(buf):
        block = "\n".join(buf).strip()
        if not block:
            return
        # Identify declaration kind + Crux name from the declaration line(s).
        for line in buf:
            m = re.match(r"^pub extern (?:\"[^\"]+\"|[A-Za-z0-9_]+) fn ([A-Za-z_][A-Za-z0-9_]*)\b", line)
            if m:
                blocks.append(("function", m.group(1), block))
                return
            m = re.match(r"^pub c (?:struct|union|enum|opaque) ([A-Za-z_][A-Za-z0-9_]*)\b", line)
            if m:
                blocks.append(("type", m.group(1), block))
                return
            m = re.match(r"^pub type ([A-Za-z_][A-Za-z0-9_]*)\b", line)
            if m:
                blocks.append(("type", m.group(1), block))
                return
            m = re.match(r"^pub const ([A-Za-z_][A-Za-z0-9_]*)\s*:", line)
            if m:
                blocks.append(("constant", m.group(1), block))
                return

    buf = []
    depth = 0
    while i < len(lines):
        line = lines[i]
        i += 1
        if not line.strip() and depth == 0:
            flush(buf)
            buf = []
            continue
        # Consecutive `pub const ...;` declarations are separated without blank lines; split each.
        if depth == 0 and buf and buf[-1].startswith("pub const ") and line.startswith("pub const "):
            flush(buf)
            buf = []
        buf.append(line)
        depth += line.count("{") - line.count("}")
    flush(buf)
    return blocks


KIND_DOC = {"function": "C function", "type": "C type", "constant": "C constant"}
FIELD_RE = re.compile(r"^(\s+)pub ([A-Za-z_][A-Za-z0-9_]*)\s*:")


def add_docs(kind, item_name, block):
    """Give a generated block the `///` lines std's doc check requires (W0700 is an error in std):
    one above the item (above its attributes) and one above each `pub` field without its own."""
    out = [] if block.startswith("///") else [f"/// Binding of the {KIND_DOC[kind]} `{item_name}`."]
    prev = ""
    for line in block.splitlines():
        m = FIELD_RE.match(line)
        if m and not prev.strip().startswith("///"):
            out.append(f"{m.group(1)}/// C field `{m.group(2)}`.")
        out.append(line)
        prev = line
    return "\n".join(out)


def render_lib(name, built_dir, crux):
    directory = VENDOR / name
    manifest = vendor_c.read_manifest(directory)
    recipe = vendor_c.read_recipe(directory)
    bind_path = directory / "bind.toml"
    if not bind_path.is_file():
        raise SystemExit(f"gen_vendor_bindings: missing {bind_path}")
    cfg = tomllib.loads(bind_path.read_text(encoding="utf-8"))
    module_name = cfg["module"]
    out_rel = cfg["out"]
    headers = cfg["headers"]
    built_path = Path(built_dir).resolve()
    include_dir = built_path / "include"
    if not include_dir.is_dir():
        raise SystemExit(f"gen_vendor_bindings: missing built headers at {include_dir} (run vendor_c.py build {name})")
    dep_include_dirs = [built_path.parent / dep / "include" for dep in recipe.get("deps", [])]
    missing_deps = [str(p) for p in dep_include_dirs if not p.is_dir()]
    if missing_deps:
        raise SystemExit(
            f"gen_vendor_bindings: {name} missing dep built headers: {', '.join(missing_deps)}"
        )

    prefix = vendor_c.symbol_prefix(manifest)
    with tempfile.TemporaryDirectory(prefix=f"bind-{name}-") as td:
        td_path = Path(td)
        umbrella = td_path / f"{name}_umbrella.h"
        umbrella.write_text("".join(f'#include "{h}"\n' for h in headers), encoding="utf-8", newline="\n")
        raw_out = td_path / "raw.cx"
        cmd = [
            crux,
            "bind-c",
            "--header",
            str(umbrella),
            "--module",
            module_name,
            "--target",
            "linux-x64",
            "--include",
            str(include_dir),
            *(arg for p in dep_include_dirs for arg in ("--include", str(p))),
            "--system-include",
            str(BIND_SYS),
            "--strip-prefix",
            prefix,
            "--out",
            str(raw_out),
        ]
        for d in cfg.get("defines", []):
            cmd.extend(["--define", d])
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0:
            raise SystemExit(
                f"gen_vendor_bindings: crux bind-c failed for {name}:\n{res.stdout}\n{res.stderr}"
            )
        raw_text = raw_out.read_text(encoding="utf-8")

    want_fn = set(cfg.get("functions", []))
    want_ty = set(cfg.get("types", []))
    want_const = set(cfg.get("constants", []))
    seen_fn, seen_ty, seen_const = set(), set(), set()
    kept = []
    for kind, item_name, block in parse_blocks(raw_text):
        if kind == "function" and item_name in want_fn:
            seen_fn.add(item_name)
            kept.append(add_docs(kind, item_name, block))
        elif kind == "type" and item_name in want_ty:
            seen_ty.add(item_name)
            kept.append(add_docs(kind, item_name, block))
        elif kind == "constant" and item_name in want_const:
            seen_const.add(item_name)
            kept.append(add_docs(kind, item_name, block))

    missing = []
    for label, want, seen in (
        ("functions", want_fn, seen_fn),
        ("types", want_ty, seen_ty),
        ("constants", want_const, seen_const),
    ):
        diff = sorted(want - seen)
        if diff:
            missing.append(f"{label}: {', '.join(diff)}")
    if missing:
        raise SystemExit(f"gen_vendor_bindings: {name}: allow-listed items not emitted: {'; '.join(missing)}")

    header = (
        f"/// Generated by scripts/gen_vendor_bindings.py from third_party/vendor/{name}/bind.toml. Do not edit.\n"
        f"///\n"
        f"/// Layer: platform.\n"
        f"module {module_name};\n"
    )
    rendered = header + "\n" + "\n\n".join(kept) + "\n"
    # The selected declarations gain documentation and can contain long
    # callback signatures. Use the same formatter as the committed std tree.
    target = REPO / out_rel
    formatted = subprocess.run(
        [crux, "fmt", "--stdin", "--stdin-filepath", str(target)],
        input=rendered.encode("utf-8"), capture_output=True,
    )
    if formatted.returncode != 0:
        raise SystemExit(f"gen_vendor_bindings: crux fmt failed for {name}: {formatted.stderr.decode('utf-8', 'replace')}")
    return target, formatted.stdout.decode("utf-8")


def main(argv):
    args = list(argv)
    check = "--check" in args
    args = [a for a in args if a != "--check"]

    def pop_opt(flag):
        if flag in args:
            i = args.index(flag)
            if i + 1 >= len(args):
                raise SystemExit(f"{flag} requires a value")
            v = args[i + 1]
            del args[i : i + 2]
            return v
        return None

    crux = find_crux(pop_opt("--crux"))
    built_root = pop_opt("--built-root")
    built = pop_opt("--built")
    out_override = pop_opt("--out")
    if args == ["--all"]:
        libs = sorted(p.parent.name for p in VENDOR.glob("*/bind.toml"))
        if out_override:
            raise SystemExit("gen_vendor_bindings: --out cannot be combined with --all")
    elif len(args) == 1:
        libs = [args[0]]
    else:
        print(__doc__, file=sys.stderr)
        return 2

    if not libs:
        raise SystemExit("gen_vendor_bindings: no bind.toml entries found")

    for lib in libs:
        lib_built = Path(built) if built else (Path(built_root) / lib if built_root else None)
        if not lib_built:
            raise SystemExit("gen_vendor_bindings: pass --built DIR or --built-root DIR")
        out_path, rendered = render_lib(lib, lib_built, crux)
        if out_override:
            out_path = Path(out_override)
        label = str(out_path.relative_to(REPO)) if out_path.is_relative_to(REPO) else str(out_path)
        if check:
            existing = out_path.read_text(encoding="utf-8") if out_path.is_file() else ""
            if existing != rendered:
                diff = "".join(
                    difflib.unified_diff(
                        existing.splitlines(keepends=True),
                        rendered.splitlines(keepends=True),
                        fromfile=str(out_path),
                        tofile=f"{out_path} (generated)",
                    )
                )
                print(diff, file=sys.stderr)
                return 1
            print(f"gen_vendor_bindings: {label} ok")
        else:
            out_path.parent.mkdir(parents=True, exist_ok=True)
            out_path.write_text(rendered, encoding="utf-8", newline="\n")
            print(f"gen_vendor_bindings: wrote {label}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
