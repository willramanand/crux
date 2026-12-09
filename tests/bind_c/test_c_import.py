"""ctest c-import (R6a.9e, r6a-os-interop.md Steps 9e, D-C236 / D985): `crux.toml`
`[c-import.<name>]` drives bind-c at build time into `.crux/c-import/`, and the imported
module resolves for check / LSP from that cache only.

Cases: cold `crux check` and cold LSP -> one PKG0002 "run crux build" (libclang never loaded); `crux run`
generates + runs a program that reads the bound constants / struct; warm check passes with
libclang unavailable; a header edit regenerates; the LSP sees the bindings (no diagnostic,
hover + completion on imported names). Trust boundary (D985), one reject each: `..` path,
absolute path, a junction / symlink leaving the root, bad table name, reserved-word name,
Windows device name, module paths equal ignoring case, module root `std`, one-segment module, define name / bytes / control characters, include
count, table count, total bytes, `[c-import]` in a dependency (D-C288), a header `#include` outside the roots (bind-c refusal, nothing
written), a linked cache directory.

Slice 3: crux.lock `[[c_import]]` rows + `--locked` drift (headers / output) + 8 hostile rows
(D791), `crux bind-c --vendor` builds and checks without libclang (D792), `${NAME}/sub` include
roots + 5 env rejects (D793), `clang_builtins = true` (D795). CI.3: `dylib_table` adds the
table type, 2 rejects, and adding it after vendoring is options drift.

CI.1: a header edited after `bind-c --vendor` (field, signature, comment, included header) is
PKG0007 (headers) under `build --locked`, `build --locked --no-incremental` and `check --locked`;
a plain build warns (D-CI1-1); re-vendoring clears it. `check --locked` checks cache rows too.
A `[c-import]` config edit after vendoring (define, header file, clang_builtins) is PKG0007
(options) the same way (D-CI1-2); a copied vendored package still passes. Review fixes: a
cache table's define edit not yet built is `check --locked` PKG0007 (options, "run crux build");
a vendored `${NAME}/sub` include switched to another sub is (options); a vendored manifest
without an options digest warns on a plain build and still passes `--locked`.

Usage: python -I tests/bind_c/test_c_import.py <crux> <work_dir>
"""
import json
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

EXE = ".exe" if os.name == "nt" else ""
failures = []

MANIFEST = """[package]
name = "cimp"
version = "0.1.0"

[c-import.demo]
header = "c/demo.h"
include = ["c/inc"]
define = ["DEMO_EXTRA=7"]
"""

HEADER = """#include "extra.h"
#define DEMO_ANSWER 42
typedef struct demo_point { int x; int y; } demo_point;
"""

EXTRA = "#define DEMO_BONUS DEMO_EXTRA\n"

MAIN = """module main;
import c::demo;

fn main(): i32 {
    let p = demo::demo_point { x: 1, y: 2 };
    if (demo::DEMO_ANSWER != 42) {
        return 1;
    }
    if (demo::DEMO_BONUS != 7) {
        return 2;
    }
    if (p.y != 2) {
        return 3;
    }
    return 0;
}
"""


def expect(name, condition, detail=""):
    if condition:
        print(f"ok   {name}")
        return True
    failures.append(name)
    print(f"FAIL {name}")
    if detail:
        print(detail[-4000:])
    return False


def project(work, name, manifest=MANIFEST, header=HEADER, main=MAIN):
    root = work / name
    shutil.rmtree(root, ignore_errors=True)
    (root / "src").mkdir(parents=True)
    (root / "c" / "inc").mkdir(parents=True)
    (root / "crux.toml").write_text(manifest, encoding="utf-8")
    # LF on every host: the CRLF cases below start from a known line end.
    (root / "c" / "demo.h").write_text(header, encoding="utf-8", newline="\n")
    (root / "c" / "inc" / "extra.h").write_text(EXTRA, encoding="utf-8", newline="\n")
    (root / "src" / "main.cx").write_text(main, encoding="utf-8")
    return root


def crux_run(crux, command, root, env=None):
    return subprocess.run([str(crux), command, "--manifest-path", str(root / "crux.toml")],
                          capture_output=True, text=True, timeout=300, env=env)


def no_libclang(work):
    env = dict(os.environ)
    env["CRUX_LIBCLANG"] = str(work / "no-such-libclang" / ("libclang.dll" if os.name == "nt"
                                                            else "libclang.so"))
    return env


def link_dir(link, target):
    """A directory link without privileges: a junction on Windows, a symlink elsewhere."""
    if os.name == "nt":
        made = subprocess.run(["cmd", "/c", "mklink", "/J", str(link), str(target)],
                              capture_output=True, text=True)
        return made.returncode == 0
    try:
        os.symlink(target, link, target_is_directory=True)
        return True
    except OSError:
        return False


def build_cases(crux, work):
    root = project(work, "app")
    output = root / ".crux" / "c-import" / "c" / "demo.cx"
    cold = crux_run(crux, "check", root, no_libclang(work))
    expect("cold check -> PKG0002 run crux build, libclang not loaded, nothing generated",
           cold.returncode != 0 and "PKG0002" in cold.stdout + cold.stderr
           and "run crux build" in cold.stdout + cold.stderr
           and "libclang" not in cold.stdout + cold.stderr and not output.exists(),
           cold.stdout + cold.stderr)
    ran = crux_run(crux, "run", root)
    expect("crux run generates the c-import and the program reads it (exit 0)",
           ran.returncode == 0 and output.is_file(), ran.stdout + ran.stderr)
    text = output.read_text(encoding="utf-8") if output.is_file() else ""
    expect("generated module declares `module demo;` and binds the define-driven macro",
           "module demo;" in text and "DEMO_BONUS" in text, text[:2000])
    warm = crux_run(crux, "check", root, no_libclang(work))
    expect("warm check passes with libclang unavailable (cache only)", warm.returncode == 0,
           warm.stdout + warm.stderr)
    again = crux_run(crux, "build", root)
    expect("unchanged build -> bind-c cache hit (up to date)",
           again.returncode == 0 and "is up to date" in again.stderr, again.stdout + again.stderr)
    (root / "c" / "inc" / "extra.h").write_text(EXTRA + "#define DEMO_MORE 9\n",
                                                encoding="utf-8")
    edited = crux_run(crux, "build", root)
    expect("included header edit -> regenerated",
           edited.returncode == 0 and "is up to date" not in edited.stderr
           and "DEMO_MORE" in output.read_text(encoding="utf-8"), edited.stdout + edited.stderr)
    return root


def module_case(crux, work):
    """D-C237: `module = "vk::raw"` picks the import path."""
    manifest = MANIFEST + 'module = "vk::raw"\n'
    main = MAIN.replace("import c::demo;", "import vk::raw;").replace("demo::", "raw::")
    root = project(work, "custom", manifest=manifest, main=main)
    ran = crux_run(crux, "run", root)
    expect("module = \"vk::raw\" -> import vk::raw resolves, program exit 0",
           ran.returncode == 0 and (root / ".crux" / "c-import" / "vk" / "raw.cx").is_file(),
           ran.stdout + ran.stderr)


def lsp_session(crux, root, requests=(), env=None):
    """Runs one LSP session on `root/src/main.cx`; returns (replies by id, diagnostics)."""
    main = root / "src" / "main.cx"
    uri = main.resolve().as_uri()
    text = main.read_text(encoding="utf-8")
    messages = [
        {"jsonrpc": "2.0", "id": 1, "method": "initialize",
         "params": {"processId": None, "rootUri": root.resolve().as_uri(), "capabilities": {}}},
        {"jsonrpc": "2.0", "method": "initialized", "params": {}},
        {"jsonrpc": "2.0", "method": "textDocument/didOpen",
         "params": {"textDocument": {"uri": uri, "languageId": "crux", "version": 1,
                                     "text": text}}},
        *requests,
        {"jsonrpc": "2.0", "id": 99, "method": "shutdown", "params": None},
        {"jsonrpc": "2.0", "method": "exit", "params": None},
    ]
    payload = b""
    for message in messages:
        body = json.dumps(message).encode("utf-8")
        payload += f"Content-Length: {len(body)}\r\n\r\n".encode("ascii") + body
    result = subprocess.run([str(crux), "lsp"], input=payload, capture_output=True, timeout=120,
                            cwd=root, env=env)
    replies = {}
    diagnostics = []
    data = result.stdout
    while data:
        head, _, rest = data.partition(b"\r\n\r\n")
        length = int(head.split(b":")[1])
        message = json.loads(rest[:length])
        data = rest[length:]
        if "id" in message and "method" not in message:
            replies[message["id"]] = message
        if message.get("method") == "textDocument/publishDiagnostics" and \
                message["params"]["uri"] == uri:
            diagnostics = message["params"]["diagnostics"]
    return replies, diagnostics


def lsp_case(crux, root):
    """One LSP session on the generated project: diagnostics clean, hover + completion see the
    imported names."""
    uri = (root / "src" / "main.cx").resolve().as_uri()
    # `if (demo::DEMO_ANSWER` on line 5 (0-based): hover inside the name, complete after `::`.
    replies, diagnostics = lsp_session(crux, root, [
        {"jsonrpc": "2.0", "id": 2, "method": "textDocument/hover",
         "params": {"textDocument": {"uri": uri}, "position": {"line": 5, "character": 17}}},
        {"jsonrpc": "2.0", "id": 3, "method": "textDocument/completion",
         "params": {"textDocument": {"uri": uri}, "position": {"line": 5, "character": 14}}},
        {"jsonrpc": "2.0", "id": 4, "method": "textDocument/definition",
         "params": {"textDocument": {"uri": uri}, "position": {"line": 5, "character": 17}}},
    ])
    expect("LSP: no diagnostics on the importing file", diagnostics == [], str(diagnostics))
    hover = json.dumps(replies.get(2, {}).get("result"))
    expect("LSP: hover on demo::DEMO_ANSWER shows the binding", "DEMO_ANSWER" in hover, hover)
    # R6a.9e slice 2 (D790): the C-import marker names the header; go-to-def opens the
    # generated module in the project cache.
    expect("LSP: hover marks a C import from its header",
           "C import from `demo.h`" in hover, hover)
    definition = json.dumps(replies.get(4, {}).get("result"))
    generated = (root / ".crux" / "c-import" / "c" / "demo.cx").resolve().as_uri()
    expect("LSP: go-to-definition opens the generated module",
           generated.lower() in definition.lower(), definition)
    completion = json.dumps(replies.get(3, {}).get("result"))
    expect("LSP: completion after demo:: lists bound items",
           "DEMO_BONUS" in completion and "demo_point" in completion, completion[:2000])


def lsp_cold_case(crux, work):
    """Spec Step 9e: a cold cache in the LSP is one PKG0002 "run crux build" project-context
    note (the file is analyzed standalone) and libclang is never loaded or named."""
    root = project(work, "coldlsp")
    uri = (root / "src" / "main.cx").resolve().as_uri()
    # A request makes the server finish analyzing (and publishing diagnostics) before shutdown.
    _, diagnostics = lsp_session(crux, root, [
        {"jsonrpc": "2.0", "id": 2, "method": "textDocument/hover",
         "params": {"textDocument": {"uri": uri}, "position": {"line": 5, "character": 17}}},
    ], env=no_libclang(work))
    notes = [d for d in diagnostics if d.get("code") == "project-context"]
    expect("LSP cold cache: one PKG0002 'run crux build' project-context note",
           len(notes) == 1 and "PKG0002" in notes[0]["message"]
           and "run crux build" in notes[0]["message"], str(diagnostics))
    expect("LSP cold cache: libclang never named, nothing generated",
           "libclang" not in json.dumps(diagnostics)
           and not (root / ".crux" / "c-import" / "c" / "demo.cx").exists(), str(diagnostics))


REJECTS = [
    ("`..` path", '[c-import.demo]\nheader = "../demo.h"\n', "without '..'"),
    ("absolute path", '[c-import.demo]\nheader = "C:/demo.h"\n' if os.name == "nt"
     else '[c-import.demo]\nheader = "/tmp/demo.h"\n', "without '..'"),
    ("bad table name", '[c-import."bad-name"]\nheader = "c/demo.h"\n', "ASCII identifiers"),
    ("reserved-word name", '[c-import.fn]\nheader = "c/demo.h"\n', "reserved words"),
    ("device name", '[c-import.NUL]\nheader = "c/demo.h"\n', "device names"),
    ("module case clash", '[c-import.demo]\nheader = "c/demo.h"\nmodule = "c::Two"\n'
     '[c-import.other]\nheader = "c/demo.h"\nmodule = "c::two"\n', "ignoring ASCII case"),
    ("module root std", '[c-import.demo]\nheader = "c/demo.h"\nmodule = "std::demo"\n',
     "reserved root"),
    ("one-segment module", '[c-import.demo]\nheader = "c/demo.h"\nmodule = "demo"\n',
     "at least two identifiers"),
    ("module path escape", '[c-import.demo]\nheader = "c/demo.h"\nmodule = "c::..::x"\n',
     "at least two identifiers"),
    ("define name", '[c-import.demo]\nheader = "c/demo.h"\ndefine = ["1X=2"]\n',
     "define entries"),
    ("define bytes", '[c-import.demo]\nheader = "c/demo.h"\ndefine = ["X=' + "1" * 1100 + '"]\n',
     "define entries"),
    ("define control char", '[c-import.demo]\nheader = "c/demo.h"\ndefine = ["X=\\u001b[2J"]\n',
     "define entries"),
    ("include count", '[c-import.demo]\nheader = "c/demo.h"\ninclude = [' +
     ", ".join(['"c/inc"'] * 65) + ']\n', "at most 64 entries"),
    ("table count", "".join(f'[c-import.d{i}]\nheader = "c/demo.h"\n' for i in range(65)),
     "at most 64 tables"),
    ("total bytes", '[c-import.demo]\nheader = "c/demo.h"\ndefine = [' +
     ", ".join([f'"X{i}=' + "1" * 1000 + '"' for i in range(70)]) + ']\n', "bytes together"),
    ("unknown key", '[c-import.demo]\nheader = "c/demo.h"\nscript = "x"\n', "supports only"),
    ("missing header", '[c-import.demo]\ninclude = ["c/inc"]\n', "requires a header"),
    # Slice 3 (D793): env-rooted include roots.
    ("env root name", '[c-import.demo]\nheader = "c/demo.h"\ninclude = ["${1X}/inc"]\n',
     "environment roots"),
    ("env root text after }", '[c-import.demo]\nheader = "c/demo.h"\n'
     'include = ["${CIMP_SDK}inc"]\n', "environment roots"),
    ("env sub-path ..", '[c-import.demo]\nheader = "c/demo.h"\n'
     'system_include = ["${CIMP_SDK}/../x"]\n', "without '..'"),
    ("env relative value", '[c-import.demo]\nheader = "c/demo.h"\ninclude = ["${CIMP_REL}"]\n',
     "absolute path"),
    ("clang_builtins type", '[c-import.demo]\nheader = "c/demo.h"\nclang_builtins = "yes"\n',
     "true or false"),
    # CI.3 (D-CI3-1)
    ("dylib_table name", '[c-import.demo]\nheader = "c/demo.h"\ndylib_table = "a-b"\n',
     "dylib_table must be an ASCII identifier"),
    ("dylib_table length", '[c-import.demo]\nheader = "c/demo.h"\ndylib_table = "' + "x" * 256
     + '"\n', "dylib_table must be an ASCII identifier"),
]


def reject_cases(crux, work):
    base = '[package]\nname = "cimp"\nversion = "0.1.0"\n\n'
    for name, table, message in REJECTS:
        root = project(work, "reject", manifest=base + table)
        result = crux_run(crux, "check", root)
        output = result.stdout + result.stderr
        expect(f"reject {name}: PKG0001 '{message}'",
               result.returncode != 0 and "PKG0001" in output and message in output, output)
    # D-C288: a dependency package may not declare [c-import] (only the root builds them).
    root = project(work, "depimport", manifest=base + '[dependencies]\nlib = { path = "lib" }\n')
    (root / "lib" / "src").mkdir(parents=True)
    (root / "lib" / "c").mkdir()
    (root / "lib" / "crux.toml").write_text(
        '[package]\nname = "lib"\nversion = "0.1.0"\n\n[c-import.x]\nheader = "c/x.h"\n',
        encoding="utf-8")
    (root / "lib" / "c" / "x.h").write_text("#define X 1\n", encoding="utf-8")
    (root / "lib" / "src" / "lib.cx").write_text("module lib;\n", encoding="utf-8")
    result = crux_run(crux, "check", root)
    output = result.stdout + result.stderr
    expect("reject [c-import] in a dependency: PKG0001 'only in the root package'",
           result.returncode != 0 and "PKG0001" in output
           and "only in the root package" in output, output)
    # A directory link inside the package that points outside it.
    outside = work / "outside-inc"
    outside.mkdir(exist_ok=True)
    (outside / "extra.h").write_text(EXTRA, encoding="utf-8")
    root = project(work, "linked", manifest=base + '[c-import.demo]\nheader = "c/demo.h"\n'
                   'include = ["c/out"]\n')
    if link_dir(root / "c" / "out", outside):
        result = crux_run(crux, "check", root)
        output = result.stdout + result.stderr
        expect("reject link leaving the root: PKG0001 'resolves outside'",
               result.returncode != 0 and "resolves outside the package root" in output, output)
    else:
        print("skip link leaving the root (no junction / symlink support)")
    # HX1.7 (L1604): `c/inc` passes the manifest check, then (CRUX_INTERNAL_C_IMPORT_RACE seam,
    # just before bind-c) a link to a directory outside takes its name: bind-c's --confine
    # re-check refuses it and nothing is generated.
    root = project(work, "race")
    if link_dir(root / "c" / "swap", outside):
        env = dict(os.environ)
        env["CRUX_INTERNAL_C_IMPORT_RACE"] = str(root / "c" / "inc") + "|" + str(root / "c" / "swap")
        result = crux_run(crux, "build", root, env)
        output = result.stdout + result.stderr
        expect("include swapped for a link after the manifest check: bind-c --confine refusal",
               result.returncode != 0 and "resolves outside the --confine directories" in output
               and not (root / ".crux" / "c-import" / "c" / "demo.cx").exists(), output)
    else:
        print("skip include swap race (no junction / symlink support)")
    # bind-c's own inclusion-root check: the header includes a file outside every root.
    root = project(work, "escape", manifest=base + '[c-import.demo]\nheader = "c/demo.h"\n',
                   header='#include "../../outside-inc/extra.h"\n#define DEMO_ANSWER 42\n')
    result = crux_run(crux, "build", root)
    output = result.stdout + result.stderr
    expect("header #include outside the roots: bind-c refusal, nothing generated",
           result.returncode != 0 and "outside the declared include roots" in output
           and not (root / ".crux" / "c-import" / "c" / "demo.cx").exists(), output)
    # A linked `.crux/c-import` cache directory is refused before anything is written there.
    root = project(work, "cachelink")
    (root / ".crux").mkdir()
    redirected = work / "redirected-cache"
    redirected.mkdir(exist_ok=True)
    if link_dir(root / ".crux" / "c-import", redirected):
        result = crux_run(crux, "build", root)
        output = result.stdout + result.stderr
        expect("linked c-import cache directory refused, nothing written through it",
               result.returncode != 0 and not any(redirected.iterdir()), output)
    else:
        print("skip linked cache directory (no junction / symlink support)")


def crlf(path):
    """Rewrite `path` with CRLF line ends (a Windows core.autocrlf checkout), bytes exact."""
    data = path.read_bytes().replace(b"\r\n", b"\n").replace(b"\n", b"\r\n")
    path.write_bytes(data)


def lock_text(root):
    return (root / "crux.lock").read_text(encoding="utf-8")


def set_lock(root, text):
    (root / "crux.lock").write_text(text, encoding="utf-8")


def locked_build(crux, root, env=None):
    return subprocess.run([str(crux), "build", "--locked", "--manifest-path",
                           str(root / "crux.toml")], capture_output=True, text=True, timeout=300,
                          env=env)


def lock_cases(crux, work):
    """D791: crux.lock [[c_import]] rows + --locked drift; hostile rows refused (PKG0007)."""
    root = project(work, "locked")
    built = crux_run(crux, "build", root)
    text = lock_text(root) if (root / "crux.lock").is_file() else ""
    expect("build records a [[c_import]] row (name, target, generator, headers, output)",
           built.returncode == 0 and "[[c_import]]" in text and "name = 'demo'" in text
           and "headers = '" in text and "output = '" in text, built.stderr + text)
    again = locked_build(crux, root)
    expect("--locked build with an unchanged header passes", again.returncode == 0,
           again.stdout + again.stderr)
    crlf(root / "c" / "demo.h")
    crlf(root / "c" / "inc" / "extra.h")
    folded = locked_build(crux, root)
    expect("--locked build with the headers checked out as CRLF passes (same row as LF)",
           folded.returncode == 0 and lock_text(root) == text, folded.stdout + folded.stderr)
    (root / "c" / "inc" / "extra.h").write_text(EXTRA + "#define DEMO_MORE 9\n", encoding="utf-8")
    drift = locked_build(crux, root)
    output = drift.stdout + drift.stderr
    expect("--locked after a header edit -> PKG0007 drifted (headers), lock unchanged",
           drift.returncode != 0 and "PKG0007" in output and "drifted from crux.lock (headers)"
           in output and lock_text(root) == text, output)
    updated = crux_run(crux, "build", root)
    new_text = lock_text(root)
    expect("build without --locked updates the row; --locked passes again",
           updated.returncode == 0 and new_text != text and locked_build(crux, root).returncode
           == 0, updated.stdout + updated.stderr)
    rows = new_text[new_text.index("[[c_import]]"):new_text.index("[[packages]]")]
    without = new_text.replace(rows, "")
    set_lock(root, without)
    missing = locked_build(crux, root)
    expect("--locked with no row for the table -> PKG0007 'has no crux.lock row'",
           missing.returncode != 0 and "has no crux.lock row" in missing.stdout + missing.stderr,
           missing.stdout + missing.stderr)
    hostile = [
        ("bad digest", rows.replace("headers = '", "headers = 'ZZ", 1), "64 lower-case hex"),
        ("extra key", rows + "script = 'x'\n", "must be a table of"),
        ("bad name", rows.replace("name = 'demo'", "name = 'fn'"), "table name"),
        ("bad target", rows.replace("target = '", "target = '\\u001b[2J", 1), "target name"),
        ("negative generator", re.sub(r"generator = \d+", "generator = -1", rows),
         "positive integer"),
        ("repeated row", rows + rows, "repeats a name and target"),
        ("too many rows", "".join(rows.replace("name = 'demo'", f"name = 'd{i}'")
                                  for i in range(1025)), "at most 1024"),
        ("not an array", "c_import = 3\n", "array of tables"),
    ]
    for name, body, message in hostile:
        if body.startswith("c_import"):
            text = body + without
        else:
            text = without.replace("[[packages]]", body + "[[packages]]", 1)
        set_lock(root, text)
        result = crux_run(crux, "build", root)
        output = result.stdout + result.stderr
        expect(f"hostile lock row ({name}) -> PKG0007 '{message}', not echoed",
               result.returncode != 0 and "PKG0007" in output and message in output
               and "\x1b" not in output, output)
    set_lock(root, new_text)


def vendor_case(crux, work):
    """D792: crux bind-c --vendor commits outputs; later builds / checks need no libclang."""
    root = project(work, "vendored")
    vendored = subprocess.run([str(crux), "bind-c", "--vendor", "--manifest-path",
                               str(root / "crux.toml")], capture_output=True, text=True,
                              timeout=300)
    target = root / "vendor" / "c-import" / "c" / "demo.cx"
    expect("crux bind-c --vendor writes vendor/c-import/c/demo.cx + its manifest",
           vendored.returncode == 0 and target.is_file()
           and (target.parent / "demo.bind-c.toml").is_file(),
           vendored.stdout + vendored.stderr)
    shutil.rmtree(root / ".crux", ignore_errors=True)
    ran = crux_run(crux, "run", root, no_libclang(work))
    expect("vendored project runs with libclang unavailable, nothing generated in .crux",
           ran.returncode == 0 and not (root / ".crux" / "c-import" / "c" / "demo.cx").exists(),
           ran.stdout + ran.stderr)
    checked = locked_build(crux, root, no_libclang(work))
    expect("vendored project: --locked build passes without libclang", checked.returncode == 0,
           checked.stdout + checked.stderr)
    crlf(target)
    folded = locked_build(crux, root, no_libclang(work))
    expect("vendored output checked out as CRLF: --locked build still passes",
           folded.returncode == 0, folded.stdout + folded.stderr)
    target.write_text(target.read_text(encoding="utf-8") + "\n// edited\n", encoding="utf-8")
    drift = locked_build(crux, root, no_libclang(work))
    expect("hand-edited vendored output -> --locked PKG0007 drifted (output)",
           drift.returncode != 0 and "drifted from crux.lock (output)" in drift.stdout
           + drift.stderr, drift.stdout + drift.stderr)
    target.unlink()
    gone = crux_run(crux, "check", root, no_libclang(work))
    expect("vendored root with a table file missing -> PKG0002 'run crux bind-c --vendor'",
           gone.returncode != 0 and "run crux bind-c --vendor" in gone.stdout + gone.stderr,
           gone.stdout + gone.stderr)


VENDOR_HEADER = HEADER + "int demo_area(int w, int h);\n"

VENDOR_EDITS = [
    ("field added", lambda h: h.replace("int x; int y;", "int x; int y; int z;"), "demo.h"),
    ("signature changed", lambda h: h.replace("int demo_area(int w, int h);",
                                              "long demo_area(int w, int h, int d);"), "demo.h"),
    ("comment only", lambda h: h + "/* a note */\n", "demo.h"),
    ("included header", lambda h: h + "#define DEMO_MORE 9\n", "extra.h"),
]


def vendor_drift_cases(crux, work):
    """CI.1: a header edited after `crux bind-c --vendor` is drift: `--locked` build (incremental
    or not) and check fail PKG0007 (headers) naming bind-c --vendor, the lock untouched; a plain
    build warns and keeps the vendored output; re-vendoring clears it. Same rule as the
    non-vendored case: any byte change counts, a comment too."""
    root = project(work, "vdrift", header=VENDOR_HEADER)
    vendored = subprocess.run([str(crux), "bind-c", "--vendor", "--manifest-path",
                               str(root / "crux.toml")], capture_output=True, text=True,
                              timeout=300)
    expect("vendor drift: bind-c --vendor records the lock row", vendored.returncode == 0
           and "[[c_import]]" in lock_text(root), vendored.stdout + vendored.stderr)
    text = lock_text(root)
    files = {"demo.h": root / "c" / "demo.h", "extra.h": root / "c" / "inc" / "extra.h"}
    commands = [["build", "--locked"], ["build", "--locked", "--no-incremental"],
                ["check", "--locked"]]
    for label, edit, which in VENDOR_EDITS:
        path = files[which]
        original = path.read_text(encoding="utf-8")
        path.write_text(edit(original), encoding="utf-8", newline="\n")
        for command in commands:
            result = subprocess.run([str(crux), *command, "--manifest-path",
                                     str(root / "crux.toml")], capture_output=True, text=True,
                                    timeout=300, env=no_libclang(work))
            output = result.stdout + result.stderr
            expect(f"vendored + {label}: {' '.join(command)} -> PKG0007 drifted (headers), "
                   "re-vendor hint, lock unchanged",
                   result.returncode != 0 and "PKG0007" in output
                   and "[c-import.demo] drifted from crux.lock (headers)" in output
                   and "bind-c --vendor" in output and lock_text(root) == text, output)
        path.write_text(original, encoding="utf-8", newline="\n")
    clean = locked_build(crux, root, no_libclang(work))
    expect("vendored + header restored: --locked build passes", clean.returncode == 0,
           clean.stdout + clean.stderr)
    header = files["demo.h"]
    header.write_text(VENDOR_EDITS[0][1](VENDOR_HEADER), encoding="utf-8", newline="\n")
    plain = crux_run(crux, "build", root, no_libclang(work))
    expect("vendored + header edit, build without --locked: warns, keeps vendored output, "
           "lock unchanged",
           plain.returncode == 0 and "changed since it was vendored" in plain.stderr
           and lock_text(root) == text, plain.stdout + plain.stderr)
    again = subprocess.run([str(crux), "bind-c", "--vendor", "--manifest-path",
                            str(root / "crux.toml")], capture_output=True, text=True, timeout=300)
    expect("re-run bind-c --vendor after the edit: lock row updated", again.returncode == 0
           and lock_text(root) != text, again.stdout + again.stderr)
    # The re-vendored struct has the new field `z`: the program must now name it.
    main = root / "src" / "main.cx"
    main.write_text(main.read_text(encoding="utf-8").replace("{ x: 1, y: 2 }",
                                                             "{ x: 1, y: 2, z: 0 }"),
                    encoding="utf-8")
    for command in commands:
        result = subprocess.run([str(crux), *command, "--manifest-path", str(root / "crux.toml")],
                                capture_output=True, text=True, timeout=300,
                                env=no_libclang(work))
        expect(f"re-vendored: {' '.join(command)} passes", result.returncode == 0,
               result.stdout + result.stderr)


VENDOR_OPTION_EDITS = [
    ("define changed", lambda m: m.replace('"DEMO_EXTRA=7"', '"DEMO_EXTRA=8"')),
    ("define added", lambda m: m.replace('"DEMO_EXTRA=7"', '"DEMO_EXTRA=7", "DEMO_NEW=1"')),
    ("header renamed (same bytes)", lambda m: m.replace('"c/demo.h"', '"c/same.h"')),
    ("clang_builtins added", lambda m: m + "clang_builtins = true\n"),
    ("dylib_table added", lambda m: m + 'dylib_table = "DemoApi"\n'),
]


def vendor_options_cases(crux, work):
    """CI.1 (D-CI1-2): a `[c-import]` config edit after `crux bind-c --vendor` (a define, the
    header file, clang_builtins) changes what bind-c would bind without touching a header byte:
    `--locked` build and check fail PKG0007 (options) naming bind-c --vendor, the lock untouched;
    a plain build warns. The options digest spells paths relative to the package root: a copy of
    the vendored package elsewhere still passes `--locked`."""
    root = project(work, "vopts")
    shutil.copyfile(root / "c" / "demo.h", root / "c" / "same.h")
    vendored = subprocess.run([str(crux), "bind-c", "--vendor", "--manifest-path",
                               str(root / "crux.toml")], capture_output=True, text=True,
                              timeout=300)
    expect("vendor options: bind-c --vendor records the lock row and an options digest",
           vendored.returncode == 0 and "[[c_import]]" in lock_text(root)
           and re.search(r'^options = "[0-9a-f]{64}"$',
                         (root / "vendor" / "c-import" / "c" / "demo.bind-c.toml").read_text(
                             encoding="utf-8"), re.M) is not None,
           vendored.stdout + vendored.stderr)
    text = lock_text(root)
    manifest = root / "crux.toml"
    commands = [["build", "--locked"], ["check", "--locked"]]
    for label, edit in VENDOR_OPTION_EDITS:
        manifest.write_text(edit(MANIFEST), encoding="utf-8")
        for command in commands:
            result = subprocess.run([str(crux), *command, "--manifest-path", str(manifest)],
                                    capture_output=True, text=True, timeout=300,
                                    env=no_libclang(work))
            output = result.stdout + result.stderr
            expect(f"vendored + {label}: {' '.join(command)} -> PKG0007 drifted (options), "
                   "re-vendor hint, lock unchanged",
                   result.returncode != 0 and "PKG0007" in output
                   and "[c-import.demo] drifted from crux.lock (options)" in output
                   and "bind-c --vendor" in output and lock_text(root) == text, output)
    manifest.write_text(VENDOR_OPTION_EDITS[0][1](MANIFEST), encoding="utf-8")
    plain = crux_run(crux, "build", root, no_libclang(work))
    expect("vendored + define edit, build without --locked: warns, lock unchanged",
           plain.returncode == 0 and "options changed since it was vendored" in plain.stderr
           and lock_text(root) == text, plain.stdout + plain.stderr)
    manifest.write_text(MANIFEST, encoding="utf-8")
    clean = locked_build(crux, root, no_libclang(work))
    expect("vendored + options restored: --locked build passes", clean.returncode == 0,
           clean.stdout + clean.stderr)
    moved = work / "vopts-moved"
    shutil.rmtree(moved, ignore_errors=True)
    shutil.copytree(root, moved, ignore=shutil.ignore_patterns(".crux"))
    for command in commands:
        result = subprocess.run([str(crux), *command, "--manifest-path", str(moved / "crux.toml")],
                                capture_output=True, text=True, timeout=300,
                                env=no_libclang(work))
        expect(f"vendored package copied elsewhere: {' '.join(command)} passes",
               result.returncode == 0, result.stdout + result.stderr)


def vendor_duplicate_inputs_case(crux, work):
    """CI.1: a committed vendored manifest is untrusted. One listing the same 1 MiB header
    100k times (~100 GiB of reads if each were re-read) is read once: `check --locked` finishes
    quickly and, the duplicates counted once, still matches the lock."""
    big = HEADER + "/*" + "x" * (1024 * 1024) + "*/\n"
    root = project(work, "vdup", header=big)
    vendored = subprocess.run([str(crux), "bind-c", "--vendor", "--manifest-path",
                               str(root / "crux.toml")], capture_output=True, text=True,
                              timeout=300)
    expect("duplicate inputs: bind-c --vendor", vendored.returncode == 0,
           vendored.stdout + vendored.stderr)
    manifest = root / "vendor" / "c-import" / "c" / "demo.bind-c.toml"
    text = manifest.read_text(encoding="utf-8")
    entry = re.search(r'\n\[\[input\]\]\nroot = 0\npath = "demo\.h"\ndigest = "[0-9a-f]{64}"\n',
                      text)
    if not expect("duplicate inputs: vendored manifest lists demo.h", entry is not None, text):
        return
    manifest.write_text(text + entry.group(0) * 100_000, encoding="utf-8", newline="\n")
    try:
        result = subprocess.run([str(crux), "check", "--locked", "--manifest-path",
                                 str(root / "crux.toml")], capture_output=True, text=True,
                                timeout=60, env=no_libclang(work))
        expect("duplicate inputs: check --locked reads each header once and passes",
               result.returncode == 0, result.stdout + result.stderr)
    except subprocess.TimeoutExpired:
        expect("duplicate inputs: check --locked reads each header once and passes", False,
               "timed out after 60 s")


def check_locked_case(crux, work):
    """CI.1: `crux check --locked` checks the [[c_import]] rows against the cache too (no
    generation): a header edit after the last build is PKG0007 (headers)."""
    root = project(work, "checklocked")
    built = crux_run(crux, "build", root)
    expect("check --locked: build records the row", built.returncode == 0,
           built.stdout + built.stderr)
    passed = subprocess.run([str(crux), "check", "--locked", "--manifest-path",
                             str(root / "crux.toml")], capture_output=True, text=True,
                            timeout=300, env=no_libclang(work))
    expect("check --locked with unchanged headers passes", passed.returncode == 0,
           passed.stdout + passed.stderr)
    (root / "c" / "demo.h").write_text(HEADER + "/* a note */\n", encoding="utf-8", newline="\n")
    drift = subprocess.run([str(crux), "check", "--locked", "--manifest-path",
                            str(root / "crux.toml")], capture_output=True, text=True,
                           timeout=300, env=no_libclang(work))
    output = drift.stdout + drift.stderr
    expect("check --locked after a header edit -> PKG0007 drifted (headers), libclang unused",
           drift.returncode != 0 and "drifted from crux.lock (headers)" in output
           and "libclang" not in output, output)
    (root / "c" / "demo.h").write_text(HEADER, encoding="utf-8", newline="\n")
    manifest = root / "crux.toml"
    manifest.write_text(VENDOR_OPTION_EDITS[0][1](MANIFEST), encoding="utf-8")
    text = lock_text(root)
    stale = subprocess.run([str(crux), "check", "--locked", "--manifest-path", str(manifest)],
                           capture_output=True, text=True, timeout=300, env=no_libclang(work))
    output = stale.stdout + stale.stderr
    expect("check --locked after a define edit not yet built -> PKG0007 drifted (options), "
           "'run crux build', lock unchanged",
           stale.returncode != 0 and "[c-import.demo] drifted from crux.lock (options)" in output
           and "since the last build; run crux build" in output and lock_text(root) == text,
           output)
    rebuilt = crux_run(crux, "build", root)
    after = subprocess.run([str(crux), "check", "--locked", "--manifest-path", str(manifest)],
                           capture_output=True, text=True, timeout=300, env=no_libclang(work))
    expect("define edit built: check --locked passes", rebuilt.returncode == 0
           and after.returncode == 0, rebuilt.stdout + rebuilt.stderr + after.stdout + after.stderr)


def vendor_env_options_case(crux, work):
    """Review fix: an env-rooted include is digested by its sub path under the `${NAME}` root,
    so switching `${CIMP_VSDK}/inc` to `${CIMP_VSDK}/inc2` after vendoring is drift (options)."""
    sdk = work / "vendor-sdk"
    for sub in ("inc", "inc2"):
        (sdk / sub).mkdir(parents=True, exist_ok=True)
        (sdk / sub / "extra.h").write_text(EXTRA, encoding="utf-8", newline="\n")
    manifest_text = MANIFEST.replace('include = ["c/inc"]', 'include = ["${CIMP_VSDK}/inc"]')
    root = project(work, "venvopts", manifest=manifest_text)
    (root / "c" / "inc" / "extra.h").unlink()
    env = dict(no_libclang(work), CIMP_VSDK=str(sdk))
    vendored = subprocess.run([str(crux), "bind-c", "--vendor", "--manifest-path",
                               str(root / "crux.toml")], capture_output=True, text=True,
                              timeout=300, env=dict(os.environ, CIMP_VSDK=str(sdk)))
    passed = locked_build(crux, root, env)
    expect("vendored ${NAME}/sub include: bind-c --vendor, --locked build passes",
           vendored.returncode == 0 and passed.returncode == 0,
           vendored.stdout + vendored.stderr + passed.stdout + passed.stderr)
    text = lock_text(root)
    (root / "crux.toml").write_text(manifest_text.replace("/inc\"", "/inc2\""), encoding="utf-8")
    for command in (["build", "--locked"], ["check", "--locked"]):
        result = subprocess.run([str(crux), *command, "--manifest-path", str(root / "crux.toml")],
                                capture_output=True, text=True, timeout=300, env=env)
        output = result.stdout + result.stderr
        expect(f"vendored ${{NAME}}/sub switched to another sub: {' '.join(command)} -> PKG0007 "
               "drifted (options), lock unchanged",
               result.returncode != 0 and "[c-import.demo] drifted from crux.lock (options)"
               in output and lock_text(root) == text, output)


def vendor_no_options_case(crux, work):
    """Review fix: a vendored manifest without an options digest (vendored before CI.1) warns
    on a plain build that its options are unchecked; `--locked` still passes on its headers."""
    root = project(work, "vnoopts")
    vendored = subprocess.run([str(crux), "bind-c", "--vendor", "--manifest-path",
                               str(root / "crux.toml")], capture_output=True, text=True,
                              timeout=300)
    manifest = root / "vendor" / "c-import" / "c" / "demo.bind-c.toml"
    text = manifest.read_text(encoding="utf-8") if manifest.is_file() else ""
    stripped = re.sub(r'^options = "[0-9a-f]{64}"\n', "", text, flags=re.M)
    expect("no options: vendored manifest had an options line", vendored.returncode == 0
           and stripped != text, vendored.stdout + vendored.stderr + text)
    manifest.write_text(stripped, encoding="utf-8", newline="\n")
    plain = crux_run(crux, "build", root, no_libclang(work))
    expect("no options: plain build warns once, re-vendor hint",
           plain.returncode == 0
           and plain.stderr.count("was vendored before the options check") == 1
           and "bind-c --vendor" in plain.stderr, plain.stdout + plain.stderr)
    locked = locked_build(crux, root, no_libclang(work))
    expect("no options: --locked build passes (headers only)", locked.returncode == 0,
           locked.stdout + locked.stderr)


def env_root_cases(crux, work):
    """D793: `${NAME}/sub` include roots outside the package; D795 clang builtins."""
    sdk = work / "fake-sdk"
    (sdk / "inc").mkdir(parents=True, exist_ok=True)
    (sdk / "inc" / "extra.h").write_text(EXTRA, encoding="utf-8")
    manifest = MANIFEST.replace('include = ["c/inc"]', 'include = ["${CIMP_SDK}/inc"]')
    root = project(work, "envroot", manifest=manifest)
    (root / "c" / "inc" / "extra.h").unlink()
    env = dict(os.environ, CIMP_SDK=str(sdk))
    ran = crux_run(crux, "run", root, env)
    expect("include = [\"${CIMP_SDK}/inc\"] resolves outside the package, program exit 0",
           ran.returncode == 0, ran.stdout + ran.stderr)
    unset = dict(os.environ)
    unset.pop("CIMP_SDK", None)
    missing = crux_run(crux, "check", root, unset)
    expect("unset environment root -> PKG0002 'is not set', no value echoed",
           missing.returncode != 0 and "PKG0002" in missing.stdout + missing.stderr
           and "CIMP_SDK is not set" in missing.stdout + missing.stderr,
           missing.stdout + missing.stderr)
    outside = work / "outside-sdk"
    outside.mkdir(exist_ok=True)
    if link_dir(sdk / "escape", outside):
        manifest = MANIFEST.replace('include = ["c/inc"]', 'include = ["${CIMP_SDK}/escape"]')
        root = project(work, "envescape", manifest=manifest)
        result = crux_run(crux, "check", root, env)
        expect("link under the env root leaving it -> PKG0001 'resolves outside CIMP_SDK'",
               result.returncode != 0 and "resolves outside CIMP_SDK" in result.stdout
               + result.stderr, result.stdout + result.stderr)
    # HX1.7 (L1604): `${CIMP_RACE_SDK}/inc` passes the manifest check, then (race seam, just
    # before bind-c) a link to a directory outside the SDK takes its name: the --confine
    # re-check against the canonical ${NAME} value refuses it, nothing is generated.
    race_sdk = work / "race-sdk"
    (race_sdk / "inc").mkdir(parents=True, exist_ok=True)
    (race_sdk / "inc" / "extra.h").write_text(EXTRA, encoding="utf-8")
    if link_dir(race_sdk / "swap", outside):
        manifest = MANIFEST.replace('include = ["c/inc"]', 'include = ["${CIMP_RACE_SDK}/inc"]')
        root = project(work, "envrace", manifest=manifest)
        (root / "c" / "inc" / "extra.h").unlink()
        racing = dict(os.environ, CIMP_RACE_SDK=str(race_sdk),
                      CRUX_INTERNAL_C_IMPORT_RACE=str(race_sdk / "inc") + "|" + str(race_sdk / "swap"))
        result = crux_run(crux, "build", root, racing)
        output = result.stdout + result.stderr
        expect("env-rooted include swapped for a link after the manifest check: --confine refusal",
               result.returncode != 0 and "resolves outside the --confine directories" in output
               and not (root / ".crux" / "c-import" / "c" / "demo.cx").exists(), output)
    else:
        print("skip env-rooted include swap race (no junction / symlink support)")
    builtins = MANIFEST + "clang_builtins = true\n"
    header = HEADER + "#include <stddef.h>\ntypedef struct demo_span { size_t len; } demo_span;\n"
    main = MAIN.replace("    return 0;\n}", "    let s = demo::demo_span { len: 3 };\n"
                        "    if (s.len != 3) {\n        return 4;\n    }\n    return 0;\n}")
    root = project(work, "builtins", manifest=builtins, header=header, main=main)
    ran = crux_run(crux, "run", root)
    expect("clang_builtins = true -> <stddef.h> resolves, size_t field bound, exit 0",
           ran.returncode == 0, ran.stdout + ran.stderr)


def dylib_table_case(crux, work):
    # CI.3 (D-CI3-1): `dylib_table` passes --dylib-table: the module gains the table type.
    manifest = MANIFEST + 'dylib_table = "DemoApi"\n'
    header = HEADER + "int demo_twice(int x);\n"
    main = MAIN.replace("    return 0;\n}", "    let t: demo::DemoApi*? = null;\n"
                        "    if (t != null) {\n        return 5;\n    }\n    return 0;\n}")
    root = project(work, "dylibtable", manifest=manifest, header=header, main=main)
    ran = crux_run(crux, "run", root)
    output = root / ".crux" / "c-import" / "c" / "demo.cx"
    text = output.read_text(encoding="utf-8") if output.is_file() else ""
    expect("dylib_table = \"DemoApi\" -> the module declares the table, exit 0",
           ran.returncode == 0 and "pub reflect c struct DemoApi {\n"
           "    pub demo_twice: extern C fn(c_int): c_int;\n}" in text,
           ran.stdout + ran.stderr + text[-1500:])


def main():
    crux, work = (Path(arg).resolve() for arg in sys.argv[1:3])
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    os.environ["CIMP_SDK"] = str(work)
    os.environ["CIMP_REL"] = "relative/dir"
    root = build_cases(crux, work)
    lock_cases(crux, work)
    vendor_case(crux, work)
    vendor_drift_cases(crux, work)
    vendor_options_cases(crux, work)
    vendor_duplicate_inputs_case(crux, work)
    check_locked_case(crux, work)
    vendor_env_options_case(crux, work)
    vendor_no_options_case(crux, work)
    env_root_cases(crux, work)
    dylib_table_case(crux, work)
    lsp_case(crux, root)
    lsp_cold_case(crux, work)
    module_case(crux, work)
    reject_cases(crux, work)
    if failures:
        print(f"{len(failures)} failure(s)")
        return 1
    print("all c-import cases pass")
    return 0


if __name__ == "__main__":
    sys.exit(main())
