"""Vendored C library pipeline (docs/architecture/vendored-c.md, R6a lane C).

  vendor_c.py fetch <lib> [--cache DIR] [--url URL] [--offline]
  vendor_c.py build <lib> --out DIR [--cache DIR] [--target TRIPLE] [--clang PATH] [--ar PATH]
  vendor_c.py --check <lib>|<libdir> [--cache DIR]

<lib> names third_party/vendor/<lib>/ (MANIFEST + recipe.toml + license text).

fetch: the only command that touches the network. Downloads MANIFEST `url` (size-capped by
  `max_bytes`), verifies sha256 BEFORE anything is extracted, then moves it into the
  content-addressed cache as <cache>/sha256/<hex>.tar.gz. A cache hit is re-hashed and needs no
  network; --offline refuses to download at all. --url overrides the URL (tests: file:// mirrors).
build: never fetches. Re-verifies the cached tarball, extracts it with path-traversal checks
  (absolute names, drive letters, `..`, links, devices, files outside `archive_root` are refused;
  member count + total size capped), writes the recipe's generated headers, compiles each source
  with clang (C only, --target, -ffile-prefix-map, sections, sorted inputs) and archives with
  `llvm-ar rcsD` into <out>/<lib>-<version>.a; public headers land in <out>/include.
--check: MANIFEST fields well formed, license file present + hashed, recipe parses; a cached
  tarball (if any) matches its sha256. rc 1 on any failure.

Cache: --cache, else $CRUX_VENDOR_CACHE, else ~/.cache/crux/vendor (D-C11).
Exit codes: 0 ok, 1 refused / failed (message on stderr).
"""
import hashlib
import os
import re
import shutil
import stat
import subprocess
import sys
import tarfile
import tempfile
import tomllib
import urllib.request
from pathlib import Path, PurePosixPath

REPO = Path(__file__).resolve().parent.parent
VENDOR = REPO / "third_party" / "vendor"
REQUIRED = ("name", "version", "url", "sha256", "max_bytes", "archive_root", "license", "license_file",
            "license_sha256")
MAX_MEMBERS = 20000
MAX_UNPACKED = 512 * 1024 * 1024
CHUNK = 1 << 16


class Refused(Exception):
    pass


def lib_dir(name):
    path = Path(name)
    if path.is_dir() and (path / "MANIFEST").is_file():
        return path.resolve()
    if not re.fullmatch(r"[a-z0-9][a-z0-9_-]*", name):
        raise Refused(f"invalid library name: {name!r}")
    return VENDOR / name


def read_manifest(directory):
    path = directory / "MANIFEST"
    if not path.is_file():
        raise Refused(f"missing MANIFEST: {path}")
    fields = {}
    for number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        if not line.strip() or line.startswith("#"):
            continue
        key, sep, value = line.partition("=")
        if not sep:
            raise Refused(f"{path}:{number}: expected key = value")
        key, value = key.strip(), value.strip()
        if key in fields:
            raise Refused(f"{path}:{number}: duplicate key {key}")
        fields[key] = value
    missing = [key for key in REQUIRED if key not in fields]
    if missing:
        raise Refused(f"{path}: missing {', '.join(missing)}")
    for key in ("sha256", "license_sha256"):
        if not re.fullmatch(r"[0-9a-f]{64}", fields[key]):
            raise Refused(f"{path}: {key} must be 64 lowercase hex digits")
    if not fields["url"].startswith("https://"):
        raise Refused(f"{path}: url must be https")
    if not fields["max_bytes"].isdigit() or not 0 < int(fields["max_bytes"]) <= 1 << 30:
        raise Refused(f"{path}: max_bytes must be 1..2^30")
    if not re.fullmatch(r"[A-Za-z0-9._-]+", fields["archive_root"]):
        raise Refused(f"{path}: archive_root must be one plain directory name")
    if fields["name"] != directory.name:
        raise Refused(f"{path}: name {fields['name']} != directory {directory.name}")
    return fields


def read_recipe(directory):
    path = directory / "recipe.toml"
    try:
        recipe = tomllib.loads(path.read_text(encoding="utf-8"))
    except (OSError, tomllib.TOMLDecodeError) as error:
        raise Refused(f"{path}: {error}")
    sources = recipe.get("sources")
    if not isinstance(sources, list) or not sources or not all(isinstance(s, str) for s in sources):
        raise Refused(f"{path}: sources must be a non-empty string list")
    for rel in sources + [g.get("output", "") for g in recipe.get("generate", [])]:
        if not safe_relative(rel):
            raise Refused(f"{path}: unsafe path {rel!r}")
    return recipe


def safe_relative(rel):
    if not rel or "\\" in rel or ":" in rel:
        return False
    parts = PurePosixPath(rel).parts
    return not PurePosixPath(rel).is_absolute() and ".." not in parts and "." not in parts


def cache_root(argument):
    if argument:
        return Path(argument)
    if os.environ.get("CRUX_VENDOR_CACHE"):
        return Path(os.environ["CRUX_VENDOR_CACHE"])
    return Path.home() / ".cache" / "crux" / "vendor"


def cached_tarball(cache, manifest):
    return cache / "sha256" / f"{manifest['sha256']}.tar.gz"


def sha256_file(path):
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for block in iter(lambda: handle.read(CHUNK), b""):
            digest.update(block)
    return digest.hexdigest()


def verified_cache_hit(path, manifest):
    if not path.is_file():
        return False
    actual = sha256_file(path)
    if actual != manifest["sha256"]:
        raise Refused(f"cached tarball {path} sha256 mismatch: {actual} != {manifest['sha256']} "
                      "(delete it and fetch again)")
    return True


def fetch(name, cache_arg=None, url=None, offline=False):
    directory = lib_dir(name)
    manifest = read_manifest(directory)
    cache = cache_root(cache_arg)
    target = cached_tarball(cache, manifest)
    if verified_cache_hit(target, manifest):
        print(f"vendor_c: {manifest['name']} {manifest['version']} cached {target}")
        return target
    if offline:
        raise Refused(f"{manifest['name']} {manifest['version']} not in cache {cache} and --offline given")
    source = url or manifest["url"]
    if not source.startswith(("https://", "file:")):
        raise Refused(f"refusing non-https url {source}")
    limit = int(manifest["max_bytes"])
    target.parent.mkdir(parents=True, exist_ok=True)
    handle, temp_name = tempfile.mkstemp(prefix="fetch-", suffix=".part", dir=target.parent)
    temp = Path(temp_name)
    try:
        digest, size = hashlib.sha256(), 0
        with os.fdopen(handle, "wb") as out:
            request = urllib.request.Request(source, headers={"User-Agent": "crux-vendor-c"})
            with urllib.request.urlopen(request, timeout=60) as response:
                while True:
                    block = response.read(CHUNK)
                    if not block:
                        break
                    size += len(block)
                    if size > limit:
                        raise Refused(f"download exceeds max_bytes {limit}: {source}")
                    digest.update(block)
                    out.write(block)
        actual = digest.hexdigest()
        if actual != manifest["sha256"]:
            raise Refused(f"sha256 mismatch for {source}: got {actual}, MANIFEST pins {manifest['sha256']}")
        os.replace(temp, target)
    except OSError as error:
        raise Refused(f"fetch failed for {source}: {error}")
    finally:
        if temp.exists():
            temp.unlink()
    print(f"vendor_c: fetched {manifest['name']} {manifest['version']} ({size} bytes) -> {target}")
    return target


def safe_extract(tarball, dest, archive_root):
    """Extract only regular files + directories under archive_root/ into dest (root stripped)."""
    dest = Path(dest).resolve()
    dest.mkdir(parents=True, exist_ok=True)
    total = 0
    with tarfile.open(tarball, "r:gz") as archive:
        members = []
        for count, member in enumerate(archive, 1):
            if count > MAX_MEMBERS:
                raise Refused(f"archive has more than {MAX_MEMBERS} members")
            name = member.name
            if member.type == tarfile.XGLTYPE or member.name == "pax_global_header":
                continue
            if not (member.isfile() or member.isdir()):
                raise Refused(f"archive member {name!r} is not a regular file or directory")
            if name.startswith(("/", "\\")) or "\\" in name or re.match(r"^[A-Za-z]:", name) or "\0" in name:
                raise Refused(f"archive member {name!r} has an absolute or non-portable path")
            parts = PurePosixPath(name).parts
            if ".." in parts:
                raise Refused(f"archive member {name!r} escapes the extraction directory")
            if not parts or parts[0] != archive_root:
                raise Refused(f"archive member {name!r} is outside {archive_root}/")
            rel = PurePosixPath(*parts[1:]) if len(parts) > 1 else None
            if rel is None:
                continue
            path = (dest / rel).resolve()
            if dest not in path.parents:
                raise Refused(f"archive member {name!r} escapes the extraction directory")
            total += member.size
            if total > MAX_UNPACKED:
                raise Refused(f"archive unpacks to more than {MAX_UNPACKED} bytes")
            members.append((member, path))
        for member, path in members:
            if member.isdir():
                path.mkdir(parents=True, exist_ok=True)
                continue
            path.parent.mkdir(parents=True, exist_ok=True)
            source = archive.extractfile(member)
            with source, open(path, "wb") as out:
                shutil.copyfileobj(source, out, CHUNK)
            os.chmod(path, stat.S_IRUSR | stat.S_IWUSR | stat.S_IRGRP | stat.S_IROTH)
    return dest


def msvc_environment():
    """On Windows without a Visual Studio developer environment, load vcvars64 (like build.ps1)."""
    env = dict(os.environ)
    if os.name != "nt" or env.get("INCLUDE"):
        return env
    vswhere = Path(env.get("ProgramFiles(x86)", r"C:\Program Files (x86)")) / \
        "Microsoft Visual Studio" / "Installer" / "vswhere.exe"
    if not vswhere.is_file():
        raise Refused("Windows build needs Visual Studio C++ Build Tools + Windows SDK (vswhere not found)")
    install = subprocess.run([str(vswhere), "-latest", "-products", "*", "-requires",
                              "Microsoft.VisualStudio.Component.VC.Tools.x86.x64", "-property",
                              "installationPath"], capture_output=True, text=True).stdout.strip()
    vcvars = Path(install) / "VC" / "Auxiliary" / "Build" / "vcvars64.bat"
    if not vcvars.is_file():
        raise Refused("Visual Studio C++ x64 tools not found")
    run = subprocess.run(f'"{vcvars}" >nul && set', shell=True, capture_output=True, text=True)
    if run.returncode != 0:
        raise Refused("vcvars64.bat failed")
    for line in run.stdout.splitlines():
        key, sep, value = line.partition("=")
        if sep:
            env[key] = value
    return env


def find_tool(explicit, names):
    if explicit:
        return explicit
    configured = os.environ.get({"clang": "CRUX_CLANG", "llvm-ar": "CRUX_LLVM_AR"}.get(names[0], ""))
    if configured:
        return configured
    hints = [Path(r"C:\Program Files\LLVM\bin")] if os.name == "nt" else []
    for name in names:
        found = shutil.which(name)
        if found:
            return found
        for hint in hints:
            candidate = hint / (name + ".exe")
            if candidate.is_file():
                return str(candidate)
    raise Refused(f"tool not found: {names[0]}")


def generate(recipe, src):
    for entry in recipe.get("generate", []):
        text = (src / entry["input"]).read_text(encoding="utf-8")
        for old, new in entry.get("replace", {}).items():
            text = text.replace(old, new)
        (src / entry["output"]).write_text(text, encoding="utf-8", newline="\n")


def build(name, out, cache_arg=None, target=None, clang=None, ar=None):
    directory = lib_dir(name)
    manifest = read_manifest(directory)
    recipe = read_recipe(directory)
    tarball = cached_tarball(cache_root(cache_arg), manifest)
    if not verified_cache_hit(tarball, manifest):
        raise Refused(f"{manifest['name']} {manifest['version']} not in cache; run `vendor_c.py fetch "
                      f"{manifest['name']}` first (build never downloads)")
    clang = find_tool(clang, ["clang"])
    ar = find_tool(ar, ["llvm-ar"])
    env = msvc_environment()
    if not target:
        target = subprocess.run([clang, "-dumpmachine"], capture_output=True, text=True, env=env).stdout.strip()
    out = Path(out).resolve()
    src = out / "src"
    if src.exists():
        shutil.rmtree(src)
    safe_extract(tarball, src, manifest["archive_root"])
    license_path = src / manifest["license_file"]
    if not license_path.is_file() or sha256_file(license_path) != manifest["license_sha256"]:
        raise Refused(f"upstream {manifest['license_file']} differs from the MANIFEST license_sha256")
    generate(recipe, src)
    windows = "windows" in target
    defines = list(recipe.get("defines", [])) + list(recipe.get("defines_windows" if windows else "defines_unix", []))
    objects = out / "obj"
    if objects.exists():
        shutil.rmtree(objects)
    objects.mkdir(parents=True)
    prefix_map = f"-ffile-prefix-map={src}=/crux-vendor/{manifest['name']}-{manifest['version']}"
    built = []
    for rel in sorted(recipe["sources"]):
        obj = objects / (rel.replace("/", "__")[:-2] + ".o")
        command = [clang, f"--target={target}", "-x", "c", f"-std={recipe.get('std', 'c11')}", "-O2",
                   "-ffunction-sections", "-fdata-sections", "-fno-exceptions", prefix_map, "-I", str(src),
                   *[f"-D{d}" for d in defines], *recipe.get("flags", []), "-c", str(src / rel), "-o", str(obj)]
        # COFF objects carry a build timestamp unless incremental-linker compatibility is off.
        command.insert(-4, "-mno-incremental-linker-compatible" if windows else "-fPIC")
        run = subprocess.run(command, capture_output=True, text=True, env=env)
        if run.returncode != 0:
            raise Refused(f"compile failed: {rel}\n{run.stderr[-4000:]}")
        built.append(str(obj))
    archive = out / f"{manifest['name']}-{manifest['version']}.a"
    if archive.exists():
        archive.unlink()
    run = subprocess.run([ar, "rcsD", str(archive), *built], capture_output=True, text=True)
    if run.returncode != 0:
        raise Refused(f"llvm-ar failed: {run.stderr}")
    include = out / "include"
    include.mkdir(exist_ok=True)
    for header in recipe.get("public_headers", []):
        shutil.copyfile(src / header, include / PurePosixPath(header).name)
    shutil.copyfile(license_path, out / f"{manifest['name']}.notice")
    print(f"vendor_c: built {archive} ({len(built)} objects, {target})")
    return archive


def check(name, cache_arg=None):
    directory = lib_dir(name)
    manifest = read_manifest(directory)
    read_recipe(directory)
    license_copy = directory / Path(manifest["license_file"]).name
    if not license_copy.is_file():
        raise Refused(f"missing committed license text {license_copy}")
    if sha256_file(license_copy) != manifest["license_sha256"]:
        raise Refused(f"{license_copy} does not match MANIFEST license_sha256")
    verified_cache_hit(cached_tarball(cache_root(cache_arg), manifest), manifest)
    print(f"vendor_c: {manifest['name']} {manifest['version']} ok ({manifest['license']})")


def option(args, flag, default=None):
    if flag in args:
        index = args.index(flag)
        if index + 1 >= len(args):
            raise Refused(f"{flag} needs a value")
        value = args[index + 1]
        del args[index:index + 2]
        return value
    return default


def main(argv):
    args = list(argv)
    try:
        cache = option(args, "--cache")
        if args[:1] == ["--check"] and len(args) == 2:
            check(args[1], cache)
        elif args[:1] == ["fetch"]:
            url = option(args, "--url")
            offline = "--offline" in args
            args = [a for a in args if a != "--offline"]
            if len(args) != 2:
                raise Refused("usage: fetch <lib> [--cache DIR] [--url URL] [--offline]")
            fetch(args[1], cache, url, offline)
        elif args[:1] == ["build"]:
            out = option(args, "--out")
            target = option(args, "--target")
            clang = option(args, "--clang")
            ar = option(args, "--ar")
            if len(args) != 2 or not out:
                raise Refused("usage: build <lib> --out DIR [--cache DIR] [--target T] [--clang P] [--ar P]")
            build(args[1], out, cache, target, clang, ar)
        else:
            print(__doc__)
            return 2
    except Refused as error:
        print(f"vendor_c: error: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
