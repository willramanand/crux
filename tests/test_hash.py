"""BLAKE3 + cache secret + deep interface hash (fast-builds P1c 14a, D39).

  test_hash.py <crux-hash-tests> <source root> <work dir>

1. third_party/blake3 matches its MANIFEST (sha256 per file, nothing unlisted, source tag line).
2. crux-hash-tests vectors / stream / secret (see tests/hash.cpp).
3. A key location reached through a link is refused and the link target stays untouched:
   directory junction (Windows) / symlink, and a symlinked key file (when the OS allows it).
4. Deep interface hash on the generated 10k project: `--edit layout` changes the edited module's
   deep hash and that of every module importing it, directly or through a chain of 2+ imports, and
   no other; `--edit body` changes none; `--edit none` restores the base hashes.
"""
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

TOOL = Path(sys.argv[1]).resolve()
ROOT = Path(sys.argv[2]).resolve()
WORK = Path(sys.argv[3]).resolve()
VENDOR = ROOT / "third_party" / "blake3"
failures = []


def check(condition, message):
    if not condition:
        failures.append(message)
        print("FAIL:", message)


def run(*args):
    result = subprocess.run([str(TOOL), *map(str, args)], capture_output=True, text=True, timeout=600)
    return result.returncode, result.stdout + result.stderr


def manifest():
    lines = (VENDOR / "MANIFEST").read_text(encoding="utf-8").splitlines()
    listed = {}
    source = [line for line in lines if line.startswith("source ")]
    check(len(source) == 1 and source[0].split()[2].startswith("1."), "MANIFEST: one `source` line, 1.x tag")
    for line in lines:
        if line.startswith("source "):
            continue
        digest, name = line.split("  ", 1)
        listed[name] = digest
    for name, digest in listed.items():
        path = VENDOR / name
        check(path.is_file() and hashlib.sha256(path.read_bytes()).hexdigest() == digest, f"MANIFEST: {name} hash")
    present = {p.name for p in VENDOR.iterdir() if p.name != "MANIFEST"}
    check(present == set(listed), f"MANIFEST: unlisted / missing files {sorted(present ^ set(listed))}")
    print(f"ok manifest {len(listed)} files")


def plant_dir_link(link, target):
    """Junction on Windows (no privilege needed), symlink elsewhere."""
    if os.name == "nt":
        subprocess.run(["cmd", "/d", "/c", "mklink", "/J", str(link), str(target)], check=True, capture_output=True)
    else:
        os.symlink(target, link, target_is_directory=True)


def remove_link(link):
    # A junction is removed as a directory entry, never through its target.
    if os.name == "nt" and not link.is_symlink():
        os.rmdir(link)
    else:
        link.unlink()


def links():
    base = WORK / "links"
    shutil.rmtree(base, ignore_errors=True)
    base.mkdir(parents=True)
    # Directory link on the chain: <base>/linked -> <base>/real; key <base>/linked/cache-key.
    real = base / "real"
    real.mkdir()
    linked = base / "linked"
    plant_dir_link(linked, real)
    code, out = run("refused", linked / "cache-key")
    check(code == 0, f"directory link must be refused: {out.strip()}")
    check(not any(real.iterdir()), "nothing may be created through the directory link")
    remove_link(linked)
    # Symlinked key file -> a 32-byte victim elsewhere.
    victim = base / "victim"
    victim.write_bytes(b"v" * 32)
    keydir = base / "keydir"
    keydir.mkdir()
    try:
        os.symlink(victim, keydir / "cache-key")
    except OSError as error:
        if os.name != "nt":
            raise
        print(f"note: file symlink case skipped (no symlink privilege: {error})")
    else:
        code, out = run("refused", keydir / "cache-key")
        check(code == 0, f"symlinked key file must be refused: {out.strip()}")
        check(victim.read_bytes() == b"v" * 32, "the symlink target must stay untouched")
    print("ok links")


def deep_hashes(project, edit):
    subprocess.run([sys.executable, "-I", str(ROOT / "scripts" / "gen_project.py"), "--size", "10k", "--seed", "1",
                    "--out", str(project), "--edit", edit], check=True, capture_output=True, timeout=600)
    code, out = run("deep", project / "crux" / "app" / "src" / "main.cx")
    check(code == 0, f"deep ({edit}): {out.strip()[-500:]}")
    hashes, imports = {}, {}
    for line in out.splitlines():
        if line.startswith("ok "):
            print(line)
            continue
        parts = line.split(" ")
        name, digest = parts[0], parts[1]
        hashes[name] = digest
        imports[name] = set(filter(None, parts[2].split(","))) if len(parts) > 2 else set()
    target = json.loads((project / "project.json").read_text(encoding="utf-8"))["edit_target"]
    return hashes, imports, target


def deep():
    project = WORK / "gen"
    shutil.rmtree(project, ignore_errors=True)
    base, imports, _ = deep_hashes(project, "none")
    check(len(base) == 21 and all(len(h) == 64 for h in base.values()), "deep: main + 20 modules, 64 hex each")
    layout, _, target = deep_hashes(project, "layout")
    edited = target["module"]
    # Transitive importers of the edited module, with their shortest import distance.
    distance = {edited: 0}
    frontier = [edited]
    while frontier:
        following = []
        for module in frontier:
            for importer, imported in imports.items():
                if module in imported and importer not in distance:
                    distance[importer] = distance[module] + 1
                    following.append(importer)
        frontier = following
    changed = {name for name in base if layout.get(name) != base[name]}
    check(changed == set(distance), f"layout: changed {sorted(changed)} != {edited} + importers {sorted(distance)}")
    check(any(d >= 2 for d in distance.values()), "layout: no importer two imports away (deep, not shallow)")
    check(len(changed) < len(base), "layout: modules that do not import the edited one must keep their hash")
    body, _, _ = deep_hashes(project, "body")
    check(body == base, "body: a private body edit must change no deep hash")
    restored, _, _ = deep_hashes(project, "none")
    check(restored == base, "none: restoring the base must restore every deep hash")
    far = max(distance.values())
    print(f"ok deep: layout of {edited} changed {len(changed)}/{len(base)} (max import distance {far}); body 0")


def main():
    shutil.rmtree(WORK, ignore_errors=True)
    WORK.mkdir(parents=True)
    manifest()
    # POSIX: the secret checks file modes (0600 / 0700), which a build tree on a WSL /mnt drive
    # (drvfs) does not keep: run them in the system temp directory, a native file system.
    secret_root = Path(tempfile.mkdtemp(prefix="crux-hash-")) if os.name != "nt" else WORK
    try:
        for mode, argument in (("vectors", VENDOR / "test_vectors.json"), ("stream", WORK / "stream"),
                               ("secret", secret_root / "secret"), ("manifest", WORK / "manifest"),
                               ("pool", WORK), ("jobserver-leak", secret_root / "jobserver"),
                               ("jobserver", secret_root / "jobserver"), ("workers", WORK),
                               ("stat-index", WORK / "stat-index"), ("stdlib-cache", WORK / "stdlib-cache"),
                               ("std-snapshot", WORK / "std-snapshot"),
                               ("std-snapshot-async", WORK / "std-snapshot-async"),
                               ("daemon", WORK / "daemon")):
            code, out = run(mode, argument)
            print(out.strip())
            check(code == 0, f"{mode} failed")
        # Dynamic non-starving jobserver: holder holds all 3 slots (CRUX_MAX_GLOBAL_JOBS=3) until
        # stdin closes. While slots are held, jobserver-dynamic must make forward progress on 1
        # thread; once holder exits and `release` is signaled, remaining tasks must scale up.
        import time
        dyn_dir = secret_root / "jobserver-dyn"
        sig_dir = secret_root / "jobserver-sig"
        shutil.rmtree(dyn_dir, ignore_errors=True)
        shutil.rmtree(sig_dir, ignore_errors=True)
        env_dyn = os.environ.copy()
        env_dyn["CRUX_INTERNAL_JOBSERVER_DIR"] = str(dyn_dir)
        env_dyn["CRUX_MAX_GLOBAL_JOBS"] = "3"
        holder = subprocess.Popen(
            [str(TOOL), "jobserver-hold", str(dyn_dir)],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            env=env_dyn,
        )
        dyn = None
        try:
            held_line = holder.stdout.readline().strip()
            check(held_line == "held", f"jobserver-hold failed to signal ready: {held_line!r}")
            dyn = subprocess.Popen(
                [str(TOOL), "jobserver-dynamic", str(sig_dir)],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                env=env_dyn,
            )
            deadline = time.monotonic() + 10.0
            while not (sig_dir / "snapped").exists():
                if time.monotonic() >= deadline or dyn.poll() is not None:
                    break
                time.sleep(0.005)
            check((sig_dir / "snapped").exists(), "jobserver-dynamic failed to snapshot before release")
            holder.stdin.close()
            holder.wait(timeout=10)
            check(holder.returncode == 0, "jobserver-hold exited non-zero")
            (sig_dir / "release").write_text("go\n", encoding="utf-8")
            dyn_out, dyn_err = dyn.communicate(timeout=30)
            print(dyn_out.strip())
            check(dyn.returncode == 0, f"jobserver-dynamic failed: {dyn_out} {dyn_err}")
        finally:
            if holder.poll() is None:
                try:
                    holder.stdin.close()
                except Exception:
                    pass
                holder.kill()
                holder.wait(timeout=5)
            if dyn is not None and dyn.poll() is None:
                dyn.kill()
                dyn.wait(timeout=5)
    finally:
        if secret_root != WORK:
            shutil.rmtree(secret_root, ignore_errors=True)
    links()
    deep()
    code, out = run("fast-x64", WORK)
    check(code == 0, f"fast-x64: {out.strip()}")
    if out.strip():
        print(out.strip())
    if failures:
        print(f"{len(failures)} failure(s)")
        return 1
    shutil.rmtree(WORK, ignore_errors=True)
    print("hash: all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
