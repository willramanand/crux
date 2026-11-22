"""ctest vendor-cruxc-link (vendored-c.md step 6 slice 2, D-C35): cruxc adds vendored archives to
the link line only for programs whose modules carry `links` metadata, writes the notices file
beside the output, and leaves every other program's link line untouched.

Usage: python -I tests/vendor/test_vendor_cruxc_link.py <cruxc> <work_dir>

No std module binds vendored C yet (extern C = M3), so the module is a local fixture whose
metadata comes from the test-only CRUX_INTERNAL_VENDOR_LINKS, against a fake installed vendor root
(CRUX_INTERNAL_VENDOR_ROOT) holding real archives built here with clang + llvm-ar. The program
does not call them, so the run check is its exit code, not a vendored result (debt VC6).
"""
import json
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent
sys.path.insert(0, str(REPO / "scripts"))
import vendor_c  # noqa: E402

failures = []
EXE = ".exe" if os.name == "nt" else ""


def expect(name, condition, detail=""):
    print(("ok   " if condition else "FAIL ") + name)
    if not condition:
        failures.append(name)
        if detail:
            print(detail)
    return condition


def fake_lib(root, work, name, deps, clang, ar):
    """<root>/<name>/ with one real archive (one C function), ARCHIVES, DEPS, NOTICE.txt."""
    folder = root / name
    folder.mkdir(parents=True)
    source = work / f"{name}.c"
    symbol = "crux_fixture_" + name.replace("-", "_")
    source.write_text(f"int {symbol}(void) {{ return 7; }}\n", encoding="utf-8")
    obj = work / f"{name}.o"
    subprocess.run([clang, "-c", str(source), "-o", str(obj)], check=True)
    archive = f"{name}-1.0.a"
    subprocess.run([ar, "rcs", str(folder / archive), str(obj)], check=True)
    (folder / "ARCHIVES").write_text(archive + "\n", encoding="utf-8")
    (folder / "DEPS").write_text("".join(dep + "\n" for dep in deps), encoding="utf-8")
    (folder / "NOTICE.txt").write_text(f"{name} license text\n", encoding="utf-8")


def build(cruxc, work, label, entry, env_extra):
    """cruxc build into a fresh cache; returns (run, exe, link line as a list)."""
    exe = work / "out" / (label + EXE)
    line_file = work / f"{label}.link"
    env = dict(os.environ)
    for key in ("CRUX_INTERNAL_VENDOR_LINKS", "CRUX_INTERNAL_VENDOR_ROOT"):
        env.pop(key, None)
    env.update(env_extra)
    env["CRUX_INTERNAL_LINK_LINE"] = str(line_file)
    line_file.unlink(missing_ok=True)  # a cache hit links nothing -> empty line
    timing = work / f"{label}.timings.json"
    timing.unlink(missing_ok=True)
    run = subprocess.run([str(cruxc), "build", str(entry), "-o", str(exe), "--cache-root",
                          str(work / ("cache-" + label)), "--timings", str(timing)],
                         capture_output=True, text=True, timeout=300, cwd=work, env=env)
    line = line_file.read_text(encoding="utf-8").splitlines() if line_file.is_file() else []
    return run, exe, line


def took_noop(work, label):
    """The last build of `label` took the D42 input-manifest no-op (input_manifest phase only)."""
    timing = work / f"{label}.timings.json"
    return timing.is_file() and set(json.loads(timing.read_text())["milliseconds"]) == {"input_manifest"}


def normalized(line, label):
    """Link line with the per-build staging / cache paths and the output name made neutral."""
    text = "\n".join(line)
    text = re.sub(r"[^\s\"]*cache-[A-Za-z0-9_-]+", "<cache>", text)
    text = re.sub(r"[^\s\"]*crux-staged-[A-Za-z0-9_.-]+", "<staged>", text)
    # The cache slot is keyed by the output path (objects are content-addressed and must match).
    text = re.sub(r"cache([\\/])[0-9a-f]{64}", r"cache\1<slot>", text)
    return text.replace(label, "<label>")


def main():
    cruxc, work = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve()
    shutil.rmtree(work, ignore_errors=True)
    (work / "src").mkdir(parents=True)
    (work / "out").mkdir()
    clang = vendor_c.find_tool(None, ["clang"])
    ar = vendor_c.find_tool(None, ["llvm-ar"])
    root = work / "vendor"
    fake_lib(root, work, "fix-dep", [], clang, ar)
    fake_lib(root, work, "fix-top", ["fix-dep"], clang, ar)
    fake_lib(root, work, "fix-unused", [], clang, ar)
    src = work / "src"
    (src / "probe.cx").write_text("module probe; pub fn answer(): i32 { return 42; }\n", encoding="utf-8")
    (src / "uses.cx").write_text("module app; import probe; fn main(): i32 { return probe::answer(); }\n",
                                 encoding="utf-8")
    (src / "plain.cx").write_text("module app; fn main(): i32 { return 42; }\n", encoding="utf-8")
    env = {"CRUX_INTERNAL_VENDOR_ROOT": str(root),
           "CRUX_INTERNAL_VENDOR_LINKS": "probe=fix-top,fix-dep;absent=fix-unused"}

    # Used: closure once, user before dep; the unused module's lib absent; notices beside output.
    run, exe, line = build(cruxc, work, "uses", src / "uses.cx", env)
    if expect("vendored program builds", run.returncode == 0, run.stdout + run.stderr):
        archives = [arg for arg in line if arg.endswith("-1.0.a")]
        expect("archives once, user before dep",
               [Path(arg).name for arg in archives] == ["fix-top-1.0.a", "fix-dep-1.0.a"], f"{line}")
        expect("unused module's lib absent", not any("fix-unused" in arg for arg in line), f"{line}")
        expect("vendored program runs", subprocess.run([str(exe)]).returncode == 42)
        notices = work / "out" / ("uses" + EXE + ".THIRD_PARTY_NOTICES.txt")
        text = notices.read_text(encoding="utf-8") if notices.is_file() else ""
        expect("notices beside output", "==== fix-top ====" in text and "==== fix-dep ====" in text
               and text.index("fix-top") < text.index("==== fix-dep") and "fix-unused" not in text, text)
        # Unchanged rebuild is a hit (no link); a deleted notices file is not (D-C36).
        run, exe, line = build(cruxc, work, "uses", src / "uses.cx", env)
        expect("unchanged rebuild hits", run.returncode == 0 and line == [], run.stdout + run.stderr)
        # D-C38: the input manifest vouches for the vendored files, so unchanged = no-op.
        expect("unchanged vendored rebuild takes the no-op", took_noop(work, "uses"),
               run.stdout + run.stderr)
        # A changed vendored install file is not a no-op (the slow path decides).
        notice = root / "fix-dep" / "NOTICE.txt"
        notice.write_text("fix-dep license text v2\n", encoding="utf-8")
        run, exe, line = build(cruxc, work, "uses", src / "uses.cx", env)
        expect("changed vendored file misses the no-op", run.returncode == 0
               and not took_noop(work, "uses"), run.stdout + run.stderr)
        # 6c review: the vendored install files join the link identity, so a changed NOTICE.txt
        # (Crux objects unchanged) relinks and rewrites the notices instead of a CGU hit.
        text = notices.read_text(encoding="utf-8") if notices.is_file() else ""
        expect("changed vendored file relinks + rewrites notices",
               line != [] and "fix-dep license text v2" in text, f"{line}\n{text}")
        run, exe, line = build(cruxc, work, "uses", src / "uses.cx", env)
        expect("rebuilt vendored program takes the no-op", run.returncode == 0 and took_noop(work, "uses"),
               run.stdout + run.stderr)
        notices.unlink()
        run, exe, line = build(cruxc, work, "uses", src / "uses.cx", env)
        expect("deleted notices relinks and rewrites them",
               run.returncode == 0 and line != [] and notices.is_file(), run.stdout + run.stderr)
        # Changed vendored metadata relinks (D-C37: overrides in the link identity).
        run, exe, line = build(cruxc, work, "uses", src / "uses.cx",
                               {**env, "CRUX_INTERNAL_VENDOR_LINKS": "probe=fix-dep"})
        expect("changed vendored metadata relinks",
               run.returncode == 0 and [Path(a).name for a in line if a.endswith("-1.0.a")]
               == ["fix-dep-1.0.a"], f"{line}\n{run.stdout}{run.stderr}")
        run, exe, line = build(cruxc, work, "uses", src / "uses.cx", env)
        expect("restored metadata relinks", run.returncode == 0 and line != [], f"{line}")

    # Not vendored: no archive, no notices, and the same line as with no vendored metadata at all.
    run, exe, line = build(cruxc, work, "plain", src / "plain.cx", env)
    expect("plain program builds", run.returncode == 0, run.stdout + run.stderr)
    expect("plain: no vendored archive", line and not any(arg.endswith("-1.0.a") for arg in line), f"{line}")
    expect("plain: no notices", not (work / "out" / ("plain" + EXE + ".THIRD_PARTY_NOTICES.txt")).exists())
    run, exe, bare = build(cruxc, work, "bare", src / "plain.cx", {})
    expect("bare program builds", run.returncode == 0, run.stdout + run.stderr)
    expect("plain line byte-identical to a build without vendored metadata",
           normalized(line, "plain") == normalized(bare, "bare"),
           normalized(line, "plain") + "\n---\n" + normalized(bare, "bare"))

    # Rebuilding the vendored output without vendored code retires its notices.
    run, exe, line = build(cruxc, work, "uses", src / "plain.cx", env)
    expect("rebuild without vendored code retires notices",
           run.returncode == 0 and not (work / "out" / ("uses" + EXE + ".THIRD_PARTY_NOTICES.txt")).exists(),
           run.stdout + run.stderr)

    # Metadata naming a library that is not installed is a link error, not a silent drop.
    run, exe, line = build(cruxc, work, "missing", src / "uses.cx",
                           {**env, "CRUX_INTERNAL_VENDOR_LINKS": "probe=not-installed"})
    expect("missing vendored lib refused", run.returncode != 0 and "E9002" in run.stdout + run.stderr
           and "not-installed" in run.stdout + run.stderr, run.stdout + run.stderr)

    if failures:
        print(f"test_vendor_cruxc_link: {len(failures)} failed")
        return 1
    shutil.rmtree(work, ignore_errors=True)
    print("test_vendor_cruxc_link: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
