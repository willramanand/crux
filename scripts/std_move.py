#!/usr/bin/env python3
"""SO.1 std moves by script (docs/architecture/std-organization.md `## Old -> new move map`).

Two kinds of move, both mechanical (code is cut and pasted, never retyped):

- Path moves (`PATH_MOVES`): `git mv` a module file, fix its `module` line, then rewrite the old
  path everywhere it is spelled (`std::a::b`, `std.a.b`, `std/a/b.cx`) in std, src, tests,
  examples, tools, editors and the current-state docs. User import paths change.
- Facade splits (`SPLITS`): cut a facade file's top-level items into leaf files under
  `<facade>/`; the facade keeps its doc header and `pub import`s every moved `pub` item, so
  user import paths stay. A leaf copies the facade's plain imports, imports what it uses from
  sibling leaves (never the facade: an import cycle through re-exports is an error, spec), and
  private helpers a sibling needs become `pub` (std-internal until `pub(std)`, D939) only when
  listed in `promote`.

Each move is skipped when already done, so the script re-runs on a newer `main` tip.

  python scripts/std_move.py [--root DIR] [--dry-run]
"""
import argparse
import pathlib
import re
import subprocess
import sys

# (old module, new module); the old file moves to the new module's path.
PATH_MOVES = [
    ("std::arena", "std::memory::arena"),
    ("std::ascii", "std::string::ascii"),
    ("std::sys::cmdline", "std::sys::windows::cmdline"),
    ("std::sync::atomic_shared", "std::sync::arc"),
    ("std::win::bstr", "std::os::windows::bstr"),
    ("std::win::com", "std::os::windows::com"),
    ("std::win::ole", "std::os::windows::ole"),
]

# Imports a moved module must take from leaves instead of the facade that now re-exports it.
LEAF_IMPORTS = {
    "std::memory::arena": [
        ("import std::memory;", "import std::memory::core as memory;"),
        ("import std::memory::AllocError;", "import std::memory::core::AllocError;"),
        ("import std::memory::AllocRef;", "import std::memory::alloc_ref::AllocRef;"),
        ("import std::memory::Layout;", "import std::memory::core::Layout;"),
    ],
}

# Facade re-exports added for a path move ((facade file, line after which to insert, lines)).
PATH_FACADES = {
    "std::memory::arena": ("memory.cx", "pub import std::memory::alloc_ref::AllocRef;\n",
                           ["pub import std::memory::arena::Arena;\n"]),
}

# facade module -> ordered leaves: (leaf, item owners, or "*" for every item left).
SPLITS = [
    ("std::collection", [("array_list", "*")], []),
    ("std::io", [
        ("error", ["ErrorKind", "Error", "os_error", "kind_of", "os_kind"]),
        ("stream", ["Read", "Write", "write_all", "read_to_end", "write_str"]),
        ("buffered", ["BufWriter", "after_last_newline"]),
        ("stdio", "*"),
    ], ["os_error", "after_last_newline"]),
    ("std::sync", [
        ("mutex", ["UNLOCKED", "LOCKED", "CONTENDED", "SPINS", "key", "nanos_of", "Mutex",
                   "MutexGuard", "Condvar"]),
        ("once", ["INCOMPLETE", "RUNNING", "QUEUED", "COMPLETE", "Once"]),
        ("barrier", ["Barrier", "BarrierRound"]),
        ("mpsc", "*"),
    ], ["key"]),
    ("std::os", [("wait", "*")], []),
    ("std::time", [("duration", "*")], []),
]

# Where path moves are rewritten (current-state text; design-doc history is left alone).
REWRITE_DIRS = ["stdlib", "src", "tests", "examples", "tools", "editors", "benchmarks",
                "docs/manual", "docs/agents"]
REWRITE_FILES = ["docs/Crux_Language_Spec.md", "docs/STANDARD_LIBRARY.md", "docs/LSP.md",
                 "docs/FORMATTING.md", "docs/std-index.md", "CMakeLists.txt"]
REWRITE_SUFFIXES = {".cx", ".py", ".cpp", ".hpp", ".h", ".md", ".json", ".golden", ".txt",
                    ".toml", ".scm", ".js", ".ts", ".rs", ".ps1", ".sh"}
NEVER_TOUCH = {"examples/overflow.cx"}  # the user's uncommitted file in the main tree

DECL = re.compile(
    r"^(?:pub\s+)?(?:(?:unsafe|drop|ref|linear|c|extern\s+C|export\s+C)\s+)*"
    r"(fn|struct|enum|interface|type|const|static|choice|union)\s+([A-Za-z_]\w*)"
    r"(?:<[^>(]*>)?(?:\.([A-Za-z_][\w.]*))?")
IMPL = re.compile(r"^([A-Z]\w*)(?:<[^>]*>)?\s+impl\b")


def module_path(root, module):
    return root / "stdlib" / (module.replace("::", "/") + ".cx")


def split_items(text):
    """Chunks of a module file: ('head', text) up to and including the `module` line, then
    ('import', text) / ('item', text, owner, name, public) / ('gap', text). A chunk's leading
    comments and `@` attributes belong to it; blank lines between chunks are gaps."""
    lines = text.splitlines(keepends=True)
    i = 0
    while not lines[i].startswith("module "):
        i += 1
    chunks = [("head", "".join(lines[:i + 1]))]
    i += 1
    pending = []
    while i < len(lines):
        line = lines[i]
        stripped = line.strip()
        if not stripped:
            if pending:
                pending.append(line)
            else:
                chunks.append(("gap", line))
            i += 1
            continue
        if stripped.startswith("//") or stripped.startswith("@"):
            pending.append(line)
            i += 1
            continue
        if line.startswith("import ") or line.startswith("pub import "):
            chunks.append(("import", "".join(pending) + line))
            pending = []
            i += 1
            continue
        match = DECL.match(line)
        conformance = IMPL.match(line)
        if not match and not conformance:
            raise SystemExit(f"std_move: unknown top-level line {i + 1}: {line!r}")
        end = item_end(lines, i)
        body = "".join(pending) + "".join(lines[i:end + 1])
        if match:
            owner = match.group(2)
            name = owner + ("." + match.group(3) if match.group(3) else "")
        else:  # `Type<T: Share> impl unsafe Share;` travels with its type
            owner = conformance.group(1)
            name = owner + ".impl"
        chunks.append(("item", body, owner, name, line.startswith("pub ")))
        pending = []
        i = end + 1
    if pending:
        chunks.append(("gap", "".join(pending)))
    if "".join(c[1] for c in chunks) != text:
        raise SystemExit("std_move: chunking does not round-trip")
    return chunks


def item_end(lines, start):
    """Last line of the item starting at `start`: the `;` ending a brace-less item, or the
    line where its braces balance again. Strings, chars and `//` comments are skipped."""
    depth = 0
    opened = False
    for j in range(start, len(lines)):
        k = 0
        line = lines[j]
        while k < len(line):
            ch = line[k]
            if line.startswith("//", k):
                break
            if ch == '"':
                k += 1
                while k < len(line) and line[k] != '"':
                    k += 2 if line[k] == "\\" else 1
            elif ch == "'" and k + 2 < len(line) and (line[k + 2] == "'" or line[k + 1] == "\\"):
                k = line.index("'", k + 2 if line[k + 1] != "\\" else k + 3)
            elif ch == "{":
                depth += 1
                opened = True
            elif ch == "}":
                depth -= 1
            elif ch == ";" and depth == 0 and not opened:
                return j
            k += 1
        if opened and depth == 0:
            return j
    raise SystemExit(f"std_move: item at line {start + 1} never ends")


def code_of(text):
    """Text without `//` comments (doc comments included), for identifier scans."""
    return "\n".join(line.split("//", 1)[0] for line in text.splitlines())


def uses(text, name):
    return re.search(r"(?<![\w:.])" + re.escape(name) + r"\b", code_of(text)) is not None


def git(root, *args):
    subprocess.run(["git", "-C", str(root), *args], check=True)


def rewrite_files(root, pairs, dry):
    """Replaces each (old, new) spelling (`::`, `.` and `/` forms) in the rewrite scope."""
    forms = []
    for old, new in pairs:
        for sep in ("::", "."):
            forms.append((re.compile(re.escape(old.replace("::", sep)) + r"(?![\w])"),
                          new.replace("::", sep)))
        forms.append((re.compile(re.escape(old.replace("::", "/") + ".cx")),
                      new.replace("::", "/") + ".cx"))
    paths = [root / f for f in REWRITE_FILES if (root / f).exists()]
    for d in REWRITE_DIRS:
        paths += [p for p in (root / d).rglob("*") if p.is_file() and p.suffix in REWRITE_SUFFIXES]
    changed = []
    for p in paths:
        rel = p.relative_to(root).as_posix()
        if rel in NEVER_TOUCH or "/build" in "/" + rel or rel.startswith("tests/vendor/third"):
            continue
        try:
            text = p.read_text(encoding="utf-8")
        except (UnicodeDecodeError, OSError):
            continue
        new = text
        for pattern, repl in forms:
            new = pattern.sub(repl, new)
        if new != text:
            changed.append(rel)
            if not dry:
                p.write_bytes(new.encode("utf-8"))
    return changed


def path_moves(root, dry):
    done = []
    for old, new in PATH_MOVES:
        src, dst = module_path(root, old), module_path(root, new)
        if not src.exists():
            continue
        if not dry:
            dst.parent.mkdir(parents=True, exist_ok=True)
            git(root, "mv", str(src), str(dst))
            text = dst.read_text(encoding="utf-8")
            text = text.replace(f"\nmodule {old};\n", f"\nmodule {new};\n", 1)
            for a, b in LEAF_IMPORTS.get(new, []):
                text = text.replace(a + "\n", b + "\n", 1)
            dst.write_bytes(text.encode("utf-8"))
            if new in PATH_FACADES:
                name, anchor, extra = PATH_FACADES[new]
                facade = root / "stdlib" / "std" / name
                ftext = facade.read_text(encoding="utf-8")
                if anchor not in ftext:
                    raise SystemExit(f"std_move: anchor missing in {name}")
                ftext = ftext.replace(anchor, anchor + "".join(extra), 1)
                facade.write_bytes(ftext.encode("utf-8"))
        done.append((old, new))
    if done:
        for rel in rewrite_files(root, done, dry):
            print(f"  rewrote {rel}")
    return done


def leaf_header(facade, leaf, first_pub):
    short = facade.split("::")[-1]
    return (f"/// The `{leaf}` leaf of `{facade}` (SO.1, docs/architecture/std-organization.md);\n"
            f"/// users import it through the facade: `import {facade}::{first_pub};`.\n"
            f"module {facade}::{leaf};\n") if first_pub else (
            f"/// The `{leaf}` leaf of `{facade}` (SO.1, docs/architecture/std-organization.md).\n"
            f"module {facade}::{leaf};\n")


def promote(body, name):
    """`fn key(` -> `pub fn key(` on the item's declaration line, with a std-internal note."""
    lines = body.splitlines(keepends=True)
    for n, line in enumerate(lines):
        if DECL.match(line) and not line.startswith("pub "):
            lines[n] = "pub " + line
            lines.insert(n, "/// Std-internal (SO.1 D945: a sibling leaf calls it; `pub(std)` later, D939).\n")
            return "".join(lines)
    raise SystemExit(f"std_move: cannot promote {name}")


def split(root, facade, leaves, promoted, dry):
    path = module_path(root, facade)
    leaf_dir = path.with_suffix("")
    first = leaf_dir / (leaves[0][0] + ".cx")
    if first.exists():
        return False
    text = path.read_text(encoding="utf-8")
    chunks = split_items(text)
    head = chunks[0][1]
    imports = [c[1] for c in chunks if c[0] == "import"]
    plain_imports = "".join(c for c in imports if c.splitlines()[-1].startswith("import "))
    items = [c for c in chunks if c[0] == "item"]
    assigned = {}
    for leaf, owners in leaves:
        for c in items:
            if id(c) in assigned:
                continue
            if owners == "*" or c[2] in owners:
                assigned[id(c)] = leaf
    for leaf, owners in leaves:
        if owners != "*":
            missing = set(owners) - {c[2] for c in items}
            if missing:
                raise SystemExit(f"std_move: {facade}: no items named {sorted(missing)}")
    by_leaf = {leaf: [c for c in items if assigned.get(id(c)) == leaf] for leaf, _ in leaves}
    # Top-level symbols (not methods) each leaf defines.
    defines = {}
    for leaf, cs in by_leaf.items():
        names = {}
        for c in cs:
            if "." not in c[3]:  # `drop fn T` shares the type's name: public when either is
                names[c[2]] = names.get(c[2], False) or c[4]
        defines[leaf] = names
    bodies = {leaf: [c[1] for c in cs] for leaf, cs in by_leaf.items()}
    for leaf in bodies:
        bodies[leaf] = [promote(b, c[3]) if c[3] in promoted else b
                        for b, c in zip(bodies[leaf], by_leaf[leaf])]
    public = {leaf: {n: (pub or n in promoted) for n, pub in d.items()} for leaf, d in defines.items()}
    errors = []
    leaf_imports = {leaf: [] for leaf in bodies}
    for leaf, bs in bodies.items():
        code = "".join(bs)
        for other, names in public.items():
            if other == leaf:
                continue
            for name, pub in names.items():
                if name in defines[leaf] or not uses(code, name):
                    continue
                if not pub:
                    errors.append(f"{facade}::{leaf} uses private {other}::{name}")
                leaf_imports[leaf].append(f"import {facade}::{other}::{name};\n")
        # Names the facade itself re-exports from elsewhere (`pub import std::sync::arc::..`).
        for chunk in imports:
            last = chunk.splitlines()[-1]
            reexport = re.match(r"pub import ([\w:]+)::(\w+);", last)
            if reexport and uses(code, reexport.group(2)):
                leaf_imports[leaf].append(f"import {reexport.group(1)}::{reexport.group(2)};\n")
        # Private methods of another leaf's types called here (`.m(`): flag, the build decides.
        for other, cs in by_leaf.items():
            if other == leaf:
                continue
            for c in cs:
                if "." in c[3] and not c[4]:
                    method = c[3].split(".")[-1]
                    if re.search(r"\." + re.escape(method) + r"\(", code_of(code)) and \
                            c[2] in code_of(code):
                        print(f"  note: {facade}::{leaf} may call private {c[3]}")
    if errors:
        raise SystemExit("std_move: " + "; ".join(errors))
    if dry:
        for leaf, cs in by_leaf.items():
            print(f"  {facade}::{leaf}: {[c[3] for c in cs]}")
        return True
    leaf_dir.mkdir(exist_ok=True)
    for leaf, bs in bodies.items():
        pubs = [n for n, p in defines[leaf].items() if p]
        out = leaf_header(facade, leaf, pubs[0] if pubs else None) + "\n"
        out += plain_imports + "".join(leaf_imports[leaf])
        out += "\n" + "\n".join(b.strip("\n") + "\n" for b in bs)
        (leaf_dir / (leaf + ".cx")).write_bytes(out.encode("utf-8"))
    # The facade: header, its pub imports, then one re-export per moved pub item.
    reexports = "".join(f"pub import {facade}::{leaf}::{name};\n"
                        for leaf, _ in leaves for name, pub in defines[leaf].items() if pub)
    kept = "".join(c for c in imports if c.splitlines()[-1].startswith("pub import "))
    note = f"\n// SO.1 (D940): items live in the leaves; this facade re-exports them.\n"
    facade_text = head + "\n" + kept + note + reexports
    path.write_bytes(re.sub(r"\n{3,}", "\n\n", facade_text).encode("utf-8"))
    return True


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--root", default=pathlib.Path(__file__).resolve().parents[1], type=pathlib.Path)
    parser.add_argument("--dry-run", action="store_true")
    args = parser.parse_args()
    root = args.root.resolve()
    for old, new in path_moves(root, args.dry_run):
        print(f"moved {old} -> {new}")
    for facade, leaves, promoted in SPLITS:
        if split(root, facade, leaves, promoted, args.dry_run):
            print(f"split {facade} -> {[leaf for leaf, _ in leaves]}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
