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

Usage: python -I tests/bind_c/test_c_import.py <crux> <work_dir>
"""
import json
import os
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
    (root / "c" / "demo.h").write_text(header, encoding="utf-8")
    (root / "c" / "inc" / "extra.h").write_text(EXTRA, encoding="utf-8")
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


def main():
    crux, work = (Path(arg).resolve() for arg in sys.argv[1:3])
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    root = build_cases(crux, work)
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
