"""Vendored C library pipeline (docs/architecture/vendored-c.md, R6a lane C).

  vendor_c.py fetch <lib> [--cache DIR] [--url URL] [--offline]
  vendor_c.py build <lib> --out DIR [--cache DIR] [--target TRIPLE] [--clang PATH] [--ar PATH]
  vendor_c.py --check <lib>|<libdir> [--cache DIR]
  vendor_c.py --check-symbols <archive> [--prefix P]
  vendor_c.py stage <lib> --built DIR --into VENDOR_ROOT   (toolchain layout, step 6)

<lib> names third_party/vendor/<lib>/ (MANIFEST + recipe.toml + license text).

fetch: the only command that touches the network. Downloads MANIFEST `url` (size-capped by
  `max_bytes`), verifies sha256 BEFORE anything is extracted, then moves it into the
  content-addressed cache as <cache>/sha256/<hex>.tar.gz. A cache hit is re-hashed and needs no
  network; --offline refuses to download at all. --url overrides the URL (tests: file:// mirrors).
build: never fetches. Re-verifies the cached tarball, extracts it with path-traversal checks
  (absolute names, drive letters, `..`, links, devices, files outside `archive_root` are refused;
  member count + total size capped), writes the recipe's generated headers, compiles each source
  with clang (C only, --target, -ffile-prefix-map, sections, sorted inputs) and archives with
  `llvm-ar rcsD` into <out>/<lib>-<version>.a; public headers land in <out>/include. Two passes
  (D-C4): pass 1 lists the defined globals (llvm-nm), pass 2 force-includes the generated
  crux_<lib>_prefix.h (`#define sym crux_<lib>_<major>_<minor>_sym`); installed public headers
  include it first. The renamed archive must pass --check-symbols or the build fails.
--check-symbols: every defined global prefixed (MSVC COMDAT constants exempt), no C++ symbol, every
  other undefined reference allow-listed (C runtime / OS). Prefix from the archive's MANIFEST.
--check: MANIFEST fields well formed, license file present + hashed, recipe parses; a cached
  tarball (if any) matches its sha256. rc 1 on any failure.

Cache: --cache, else $CRUX_VENDOR_CACHE, else ~/.cache/crux/vendor (D-C11).
Exit codes: 0 ok, 1 refused / failed (message on stderr).
"""
import concurrent.futures
import hashlib
import http.client
import os
import re
import shlex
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
WINDOWS_RESERVED = re.compile(r"^(CON|PRN|AUX|NUL|COM[0-9]|LPT[0-9])$", re.IGNORECASE)
ALLOWED_SOURCE_FLAGS = frozenset({"-msse2", "-msse4.1", "-mavx2", "-mavx512f", "-mavx512vl"})
KNOWN_RECIPE_KEYS = frozenset({
    "allowed_undefined",
    "allowed_undefined_coff",
    "allowed_undefined_elf",
    "archive",
    "asm_unix_aarch64",
    "asm_unix_x86_64",
    "asm_windows_aarch64",
    "asm_windows_x86_64",
    "defines",
    "defines_linux",
    "defines_unix",
    "defines_windows",
    "deps",
    "extract_paths",
    "flags",
    "generate",
    "include_dirs",
    "noasm_defines",
    "prefix_mode",
    "public_headers",
    "public_root",
    "public_symbol_patterns",
    "source_flags",
    "sources",
    "std",
})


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
    unknown_keys = sorted(set(recipe) - KNOWN_RECIPE_KEYS)
    if unknown_keys:
        raise Refused(f"{path}: unknown recipe key(s): {', '.join(unknown_keys)}")
    deps = recipe.get("deps", [])
    if not isinstance(deps, list) or not all(isinstance(dep, str) and re.fullmatch(r"[a-z0-9][a-z0-9_-]*", dep)
                                             for dep in deps):
        raise Refused(f"{path}: deps must be a list of library names")
    extra = recipe.get("archive", [])
    for entry in extra:
        # Extra archives built from the same tree + rename (AWS-LC libssl, D-C24).
        if not re.fullmatch(r"[a-z][a-z0-9]*", str(entry.get("name", ""))) or not entry.get("sources") \
                or not all(isinstance(s, str) for s in entry["sources"]):
            raise Refused(f"{path}: [[archive]] needs a lowercase name and a non-empty sources list")
    for key in ("allowed_undefined", "allowed_undefined_coff", "allowed_undefined_elf"):
        names = recipe.get(key, [])
        if not isinstance(names, list) or not all(isinstance(n, str) and re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", n)
                                                  for n in names):
            raise Refused(f"{path}: {key} must be a list of C identifiers")
    extract_paths = recipe.get("extract_paths")
    if extract_paths is not None:
        if not isinstance(extract_paths, list) or not extract_paths \
                or not all(isinstance(p, str) and not p.endswith("/") and safe_relative(p) for p in extract_paths):
            raise Refused(f"{path}: extract_paths must be a non-empty list of safe relative paths")
    source_flags = recipe.get("source_flags")
    if source_flags is not None:
        if not isinstance(source_flags, dict):
            raise Refused(f"{path}: source_flags must be a table mapping relative source paths to ISA flag lists")
        for srel, sflags in source_flags.items():
            if not isinstance(srel, str) or not safe_relative(srel):
                raise Refused(f"{path}: unsafe source_flags path {srel!r}")
            if not isinstance(sflags, list) or not sflags or not all(
                    isinstance(f, str) and f in ALLOWED_SOURCE_FLAGS for f in sflags):
                raise Refused(
                    f"{path}: source_flags[{srel!r}] may only use allow-listed ISA flags "
                    f"({', '.join(sorted(ALLOWED_SOURCE_FLAGS))})"
                )
    for rel in sources + [s for entry in extra for s in entry["sources"]] \
            + [g.get("output", "") for g in recipe.get("generate", [])]:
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
    except (OSError, http.client.HTTPException, ValueError) as error:
        # URLError / RemoteDisconnected are OSErrors; IncompleteRead is an HTTPException.
        raise Refused(f"fetch failed for {source}: {error}")
    finally:
        if temp.exists():
            temp.unlink()
    print(f"vendor_c: fetched {manifest['name']} {manifest['version']} ({size} bytes) -> {target}")
    return target


def safe_extract(tarball, dest, archive_root, only_paths=None):
    """Extract only regular files + directories under archive_root/ into dest (root stripped).
    When `only_paths` is set, only members matching or under those relative paths are unpacked
    (while every member still undergoes path-traversal checks, and symlinks/devices inside
    selected paths are still refused)."""
    dest = Path(dest).resolve()
    dest.mkdir(parents=True, exist_ok=True)
    total = 0
    kinds, seen_files = {}, set()
    with tarfile.open(tarball, "r:gz") as archive:
        members = []
        for count, member in enumerate(archive, 1):
            if count > MAX_MEMBERS:
                raise Refused(f"archive has more than {MAX_MEMBERS} members")
            name = member.name
            if member.type == tarfile.XGLTYPE or member.name == "pax_global_header":
                continue
            if name.startswith(("/", "\\")) or "\\" in name or re.match(r"^[A-Za-z]:", name) or "\0" in name:
                raise Refused(f"archive member {name!r} has an absolute or non-portable path")
            parts = PurePosixPath(name).parts
            if ".." in parts:
                raise Refused(f"archive member {name!r} escapes the extraction directory")
            for part in parts:
                # Names Windows cannot hold faithfully: `:` (alternate data streams), trailing dot
                # or space (silently stripped), reserved device names in any case or extension.
                if ":" in part or part.endswith((".", " ")) and part != "." or \
                        WINDOWS_RESERVED.match(part.split(".", 1)[0].rstrip(" ")):
                    raise Refused(f"archive member {name!r} has a name Windows cannot hold")
            if not parts or parts[0] != archive_root:
                raise Refused(f"archive member {name!r} is outside {archive_root}/")
            rel = PurePosixPath(*parts[1:]) if len(parts) > 1 else None
            if rel is None:
                continue
            if only_paths is not None:
                rel_posix = rel.as_posix()
                if not any(rel_posix == p or rel_posix.startswith(p + "/") for p in only_paths):
                    continue
            if not (member.isfile() or member.isdir()):
                raise Refused(f"archive member {name!r} is not a regular file or directory")
            path = (dest / rel).resolve()
            if dest not in path.parents:
                raise Refused(f"archive member {name!r} escapes the extraction directory")
            total += member.size
            if total > MAX_UNPACKED:
                raise Refused(f"archive unpacks to more than {MAX_UNPACKED} bytes")
            # Case-folded (Windows / macOS filesystems): a path is a file once or a directory, never
            # both, and no file sits where a directory component is needed.
            key = str(rel).casefold()
            kind = "dir" if member.isdir() else "file"
            if kinds.setdefault(key, kind) != kind or kind == "file" and key in seen_files:
                raise Refused(f"archive member {name!r} clashes with another member of the same name")
            if kind == "file":
                seen_files.add(key)
            for parent in list(PurePosixPath(key).parents)[:-1]:
                if kinds.setdefault(str(parent), "dir") != "dir":
                    raise Refused(f"archive member {name!r} lies under a file of the same name")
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


def clang_dir():
    """Real directory of $CRUX_CLANG. A bare name (`clang-23`) is looked up on PATH first: resolving
    it as a path would land in the current directory."""
    configured = os.environ.get("CRUX_CLANG")
    if not configured:
        return None
    found = shutil.which(configured) if not any(sep in configured for sep in "/\\") else None
    return Path(found or configured).resolve().parent


def find_tool(explicit, names):
    if explicit:
        return explicit
    configured = os.environ.get({"clang": "CRUX_CLANG", "llvm-ar": "CRUX_LLVM_AR",
                                 "llvm-nm": "CRUX_LLVM_NM"}.get(names[0], ""))
    if configured:
        return configured
    hints = [Path(r"C:\Program Files\LLVM\bin")] if os.name == "nt" else []
    configured_clang = clang_dir()
    if not configured_clang and names[0] != "clang":
        # No $CRUX_CLANG (a test run outside ctest): the clang on PATH stands in for it.
        on_path = shutil.which("clang")
        configured_clang = Path(on_path).resolve().parent if on_path else None
    if configured_clang:
        # Linux packages name tools llvm-nm-23 etc.; the configured clang's real directory
        # (/usr/lib/llvm-23/bin) holds the plain names, so ctest needs no extra variable.
        hints.insert(0, configured_clang)
    for name in names:
        found = shutil.which(name)
        if found:
            return found
        for hint in hints:
            candidate = hint / (name + (".exe" if os.name == "nt" else ""))
            if candidate.is_file():
                return str(candidate)
    raise Refused(f"tool not found: {names[0]}")


def generate(recipe, src, windows):
    """configure_file equivalents: `replace` always, then `replace_windows` / `replace_unix` per
    target (upstream CMake rewrites lines by host checks, e.g. HAVE_UNISTD_H). A replacement whose
    text is missing is refused, so upstream drift never silently keeps the stock line."""
    for entry in recipe.get("generate", []):
        text = (src / entry["input"]).read_text(encoding="utf-8")
        replacements = dict(entry.get("replace", {}))
        replacements.update(entry.get("replace_windows" if windows else "replace_unix", {}))
        for old, new in replacements.items():
            if old not in text:
                raise Refused(f"generate {entry['output']}: {old!r} not found in {entry['input']}")
            text = text.replace(old, new)
        (src / entry["output"]).write_text(text, encoding="utf-8", newline="\n")


# MSVC-ABI COMDAT constants clang emits for C too (string literals, FP / vector constants). They are
# `selectany` and named by content, so two copies always fold to identical bytes: never renamed.
COMDAT_CONSTANT = re.compile(r"^(\?\?_C@_|__real@|__xmm@|__ymm@|__zmm@|"
                             # UCRT stdio inline functions (D-C21): <stdio.h> defines them `inline`,
                             # clang emits COMDAT any copies; renaming them breaks the SDK's
                             # "#define snprintf" guard, and every copy is the same SDK body.
                             r"(_v?s?n?c?printf|_v?f?printf|_v?s?scanf|_v?f?scanf|v?s?n?printf|v?f?printf|"
                             r"v?s?scanf|v?f?scanf)(_[ls]|_s_l|_p_l)?$|__local_stdio_(printf|scanf)_options$)")
# C++ runtime / ABI markers: Itanium mangling, MSVC mangling (other than ??_C@ literals), EH runtime.
CXX_SYMBOL = re.compile(r"^(_Z|\?|__cxa_|__gxx_personality|_Unwind_Resume$|_CxxThrowException$|"
                        r"__CxxFrameHandler|__std_terminate$|__C_specific_handler$)")
SANITIZER_SYMBOL = re.compile(
    r"^(___?asan_|__sanitizer_|__sancov_|_asan_|__odr_asan_gen_|__(?:start|stop)___sancov_|__(?:start|stop)_asan_)"
)
# Undefined references every vendored archive may make: C runtime + OS libraries the final link
# already provides (libc / msvcrt-ucrt / kernel32 / ws2_32 names; zlib-ng + AWS-LC need no more).
# A library needing more names lists them in its recipe `allowed_undefined` (D-C31 review carry):
# each library may only import what it needs, so a curl-only name still fails for zlib-ng.
ALLOWED_UNDEFINED = frozenset("""
abort calloc free malloc realloc memchr memcmp bcmp memcpy memmove memset strchr strcmp strlen strncmp
strncpy strrchr strstr strtol strtoul snprintf vsnprintf fprintf printf fputs fwrite fflush stderr
errno __errno_location _errno getenv qsort time clock_gettime gettimeofday posix_memalign
aligned_alloc _aligned_malloc _aligned_free __stack_chk_fail __stack_chk_guard _fltused __chkstk
__security_cookie __security_check_cookie __report_rangecheckfailure
atexit bsearch clearerr fclose feof ferror fgets fopen fputc fread fseek ftell signal strerror strpbrk
__acrt_iob_func __stdio_common_vfprintf __stdio_common_vsprintf _close _fileno _lseek _read _setmode
_time64 _wassert _write qsort_s _ftime64 __stdio_common_vsscanf RtlVirtualUnwind
AcquireSRWLockExclusive AcquireSRWLockShared ReleaseSRWLockExclusive ReleaseSRWLockShared
TryAcquireSRWLockShared InitializeSRWLock InitOnceExecuteOnce TlsAlloc TlsGetValue TlsSetValue
FormatMessageA GetConsoleMode SetConsoleMode GetStdHandle ReadConsoleW GetLastError SetLastError
GetProcAddress LoadLibraryW WideCharToMultiByte
WSAGetLastError closesocket connect freeaddrinfo getaddrinfo getsockopt ioctlsocket recv recvfrom send
sendto setsockopt shutdown socket
__assert_fail __isoc23_strtol __isoc23_sscanf __sysv_signal __udivti3 __umodti3 close fcntl fileno fopen64 gai_strerror
getentropy lseek madvise mmap munmap open read sigaction stat stdin sysconf tcgetattr tcsetattr write
pthread_getspecific pthread_key_create pthread_key_delete pthread_mutex_lock pthread_mutex_unlock
pthread_once pthread_rwlock_destroy pthread_rwlock_init pthread_rwlock_rdlock pthread_rwlock_tryrdlock
pthread_rwlock_unlock pthread_rwlock_wrlock pthread_setspecific
opendir readdir closedir stdout
""".split())
# DLL imports (`__imp_<name>`, COFF) are allowed when <name> is.
IMPORT_PREFIX = "__imp_"


def symbol_prefix(manifest):
    """D-C5 + D-C13: crux_<lib>_<major>_<minor>_ with `-` in the library name spelled `_`."""
    numbers = re.findall(r"\d+", manifest["version"])
    if len(numbers) < 2:
        raise Refused(f"version {manifest['version']!r} needs major.minor for the symbol prefix")
    return f"crux_{manifest['name'].replace('-', '_')}_{numbers[0]}_{numbers[1]}_"


def archive_symbols(nm, archive, *flags):
    run = subprocess.run([nm, "--extern-only", "--just-symbol-name", *flags, str(archive)],
                         capture_output=True, text=True)
    if run.returncode != 0:
        raise Refused(f"llvm-nm failed on {archive}: {run.stderr[-2000:]}")
    return {line.strip() for line in run.stdout.splitlines()
            if line.strip() and not line.endswith(":")}


def weak_undefined(nm, archive):
    """Weak undefined globals (nm type `w` / `v`, not defined anywhere in the archive)."""
    run = subprocess.run([nm, "--extern-only", "--undefined-only", str(archive)], capture_output=True, text=True)
    if run.returncode != 0:
        raise Refused(f"llvm-nm failed on {archive}: {run.stderr[-2000:]}")
    weak = {parts[1] for parts in (line.split() for line in run.stdout.splitlines())
            if len(parts) == 2 and parts[0] in ("w", "v")}
    return weak - archive_symbols(nm, archive, "--defined-only")


def cxx_namespace_matcher(namespace, prefix):
    """D-C24: a C++ name is the library's own when it lives in `namespace::<prefix>` (BoringSSL's
    BSSL_NAMESPACE_BEGIN with BORINGSSL_PREFIX = prefix without its trailing `_`): Itanium
    `_Z..N4bssl16crux_aws_lc_5_12..` (incl. vtables, thunks, local statics, guards) or MSVC
    `..@crux_aws_lc_5_12@bssl@@..`. Anything else C++ (std::, operator new/delete, __cxa_*) is not."""
    inner = prefix.rstrip("_")
    # The encoding must *start* with the nested name: `_ZN..`, special names `_ZTV` / `_ZTI` / `_ZTS` /
    # `_ZTT` / `_ZTW` / `_ZTH` + N, thunks `_ZThn8_N..` / `_ZTv0_n24_N..`, guard / reference temporaries
    # `_ZGV` / `_ZGR`, construction vtables `_ZTCN..`, covariant thunks `_ZTc<off><off>N..`, local
    # entities `_ZZN..`, nested ones (lambda in a function: `_ZZZN..`, guard `_ZGVZZN..`). A free
    # function whose *parameter* is a bssl type (`_Z3fooN4bssl..E`) has its own name first and is not
    # the library's.
    offset = r"(?:hn?\d+_|vn?\d+_n?\d+_)"
    itanium = re.compile(rf"^_Z(?:T[VTISWHC]|T{offset}|Tc{offset}{offset}|GV|GR)?Z*N[rVKRO]*"
                         + re.escape(f"{len(namespace)}{namespace}{len(inner)}{inner}"))
    # MSVC: `@<prefix>@<namespace>@@` somewhere in the name, but not a global-scope name
    # (`?free_function@@..PEAUBar@crux_aws_lc_5_12@bssl@@@Z` = parameter type only). Template arguments
    # carry `@@` too, so the qualified name is not cut at the first one (debt: a function in another
    # namespace taking a bssl type still passes).
    msvc = f"@{inner}@{namespace}@@"

    def own(name):
        if itanium.match(name) or (name.startswith("?") and msvc in name and not cxx_global_identifier(name)):
            return True
        # Global-scope C++ names renamed by macro in pass 2 (cxx_global_identifier): prefixed outer name.
        ident = cxx_global_identifier(name)
        return bool(ident and ident.startswith(prefix))
    return own


# D-C24: names the MSVC / Itanium C++ ABI emits without a C++ runtime dependency: deleting-destructor
# helpers (clang MSVC ABI, COMDAT, call no operator delete) and UCRT inline stdio static locals (D-C21).
CXX_ABI_HELPER = re.compile(r"^(\?__global_delete@@|\?__empty_global_delete@@|"
                            r"\?_OptionsStorage@\?1\?\?__local_stdio_(printf|scanf)_options@@)")
# Any std:: name (pass-2 rename skips these: no global identifier to macro-rename).
STD_DEFINED = re.compile(r"^(_ZN[KVr]*St|_ZNSt|_ZSt|\?.*@std@@)")


def std_header_only(name, prefix):
    """D-C24 (slice 3b): the defined std:: instantiations libssl really emits, listed from nm on both
    formats; anything else std:: (a real runtime member, another template) is refused. MSVC STL:
    `std::atomic<int>` ctor + `_Atomic_integral<int,4>::fetch_add` + `_Atomic_storage<int,4>::load`
    (refcounts). libstdc++: `std::unique_ptr<bssl::T, bssl::internal::Deleter>` reset / dtor / move
    assign (MSVC's copies of these already match the namespace substring). None depends on the CRT
    flavor or _ITERATOR_DEBUG_LEVEL, which is why stripping those pins is sound."""
    if name in ("??$?0H$0A@@?$atomic@H@std@@QEAA@XZ",
                "?fetch_add@?$_Atomic_integral@H$03@std@@QEAAHHW4memory_order@2@@Z",
                "?load@?$_Atomic_storage@H$03@std@@QEBAHW4memory_order@2@@Z"):
        return True
    inner = prefix.rstrip("_")
    head = f"_ZNSt10unique_ptrIN4bssl{len(inner)}{inner}"
    if not name.startswith(head):
        return False
    # Exactly one <length><source-name> (the bssl type): a template-id (`3FooIiE`) or a deeper nested
    # name would hide behind a lazy `\w+?`, so the length is parsed and the name consumed by count.
    digits = re.match(r"[1-9]\d*", name[len(head):])
    if not digits:
        return False
    at = len(head) + len(digits.group())
    source = name[at:at + int(digits.group())]
    if len(source) != int(digits.group()) or not re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", source):
        return False
    return bool(re.fullmatch(r"ENS1_8internal7DeleterEE(?:5resetEPS2_|D[12]Ev|aSEOS5_)",
                             name[at + len(source):]))


def cxx_global_identifier(name):
    """Outer identifier of a global-scope C++ name (`?f@@...`, `??0T@@` ctor, `??1T@@` dtor, `_Z1f..`,
    `_ZN1TC2E..`): renamable by a pass-2 macro like a C global. None for namespaced / special names."""
    msvc = re.match(r"^\?(?:\?[01])?([A-Za-z_]\w*)@@", name)
    if msvc:
        return msvc.group(1)
    itanium = re.match(r"^_Z(N?K?)(\d+)", name)
    if itanium:
        start = itanium.end()
        ident = name[start:start + int(itanium.group(2))]
        rest = name[start + len(ident):]
        if re.fullmatch(r"[A-Za-z_]\w*", ident) and (not itanium.group(1) or re.match(r"^(C[12]|D[012])E", rest)):
            return ident
    return None


def archive_info(archive):
    """Return the linker directives per COFF member and the common object format.
    Fails closed (Refused): a readobj error, a stderr diagnostic or output without any `File:` member
    line means the directives are unknown, and an unknown directive set must not pass the gate."""
    readobj = find_tool(None, ["llvm-readobj"])
    run = subprocess.run([readobj, "--coff-directives", str(archive)], capture_output=True, text=True)
    if run.returncode != 0 or run.stderr.strip():
        raise Refused(f"llvm-readobj --coff-directives failed on {archive} (rc {run.returncode}): "
                      f"{run.stderr[-2000:]}")
    found, member, members = {}, str(archive), 0
    formats = []
    for line in run.stdout.splitlines():
        if line.startswith("File:"):
            member = line.split(":", 1)[1].strip()
            members += 1
        elif line.startswith("Format:"):
            fmt = line.split(":", 1)[1].strip().lower()
            formats.append("coff" if fmt.startswith("coff-") else "elf" if fmt.startswith("elf") else None)
        elif "Directive(s):" in line:
            try:
                found[member] = shlex.split(line.split("Directive(s):", 1)[1], posix=True)
            except ValueError as error:
                raise Refused(f"unparsable linker directives in {member}: {error}")
    if not members:
        raise Refused(f"llvm-readobj --coff-directives printed no member for {archive}")
    kind = formats[0] if len(formats) == members and len(set(formats)) == 1 else None
    return found, kind


def coff_directives(archive):
    return archive_info(archive)[0]


# D-C24: MSVC STL headers stamp every C++ object with `/DEFAULTLIB:libcpmt.lib` (or msvcprt) and
# `/FAILIFMISMATCH` RuntimeLibrary / _ITERATOR_DEBUG_LEVEL / _MSC_VER pins: a host built /MD or debug
# would refuse the link (LNK2038) or pull the static C++ runtime. libssl needs neither (no C++ runtime
# reference, checked), so the build strips exactly these. CRT-neutral UCRT header directives (same
# value for /MT /MD /MTd /MDd hosts) stay; the check refuses any other directive.
STL_DIRECTIVE = re.compile(r'^/(DEFAULTLIB:(libcpmt|msvcprt)\w*(\.lib)?|'
                           r'FAILIFMISMATCH:(_MSC_VER|_ITERATOR_DEBUG_LEVEL|RuntimeLibrary|'
                           r'annotate_(string|vector|optional))=\w+)$', re.IGNORECASE)
# `/INCLUDE:<sym>` (thread_win.c TLS callback + `_tls_used`, clang's `__empty_global_delete`) is kept by
# the strip; check_symbols allows it only for `_tls_used` (CRT TLS directory, every CRT) or a symbol the
# archive defines itself.
# Windows system import libraries (c-ares ares.h `#pragma comment(lib, ...)`, D-C28): OS DLL imports,
# the same for every CRT, so a host link pulls them the way it pulls ws2_32 for its own sockets.
CRT_NEUTRAL_DIRECTIVE = re.compile(r'^/(FAILIFMISMATCH:_CRT_STDIO_ISO_WIDE_SPECIFIERS=0|'
                                   r'DEFAULTLIB:(ws2_32|advapi32|iphlpapi|bcrypt)(\.lib)?|'
                                   r'alternatename:_Avx2WmemEnabled=_Avx2WmemEnabledWeakValue|INCLUDE:\S+)$')


def strip_stl_directives(obj):
    """Drop STL_DIRECTIVE entries from one COFF object's `.drectve` (CRT-neutral ones kept); refuse others."""
    directives = next(iter(coff_directives(obj).values()), [])
    if not any(STL_DIRECTIVE.match(d) for d in directives):
        return
    other = [d for d in directives if not STL_DIRECTIVE.match(d) and not CRT_NEUTRAL_DIRECTIVE.match(d)]
    if other:
        raise Refused(f"{obj}: unexpected linker directives {' '.join(other)}")
    kept = [d for d in directives if CRT_NEUTRAL_DIRECTIVE.match(d)]
    objcopy = find_tool(None, ["llvm-objcopy"])
    if kept:
        body = Path(f"{obj}.drectve")
        body.write_bytes((" " + " ".join(kept) + " ").encode("ascii"))
        command = [objcopy, f"--update-section=.drectve={body}", str(obj)]
    else:
        body, command = None, [objcopy, "--remove-section=.drectve", str(obj)]
    run = subprocess.run(command, capture_output=True, text=True)
    if body:
        body.unlink()
    if run.returncode != 0:
        raise Refused(f"llvm-objcopy failed on {obj}: {run.stderr[-2000:]}")


def dep_prefixes(recipe):
    """Prefixes of the vendored libraries a recipe builds against (`deps`, curl -> aws-lc ...): the
    archive's undefined references into them are the renamed API, allowed by check_symbols."""
    return tuple(symbol_prefix(read_manifest(VENDOR / dep)) for dep in recipe.get("deps", []))


def recipe_allowed_undefined(recipe, kind=None):
    """The recipe's own extra undefined names (on top of ALLOWED_UNDEFINED)."""
    allowed = frozenset(recipe.get("allowed_undefined", []))
    if "allowed_undefined_coff" in recipe or "allowed_undefined_elf" in recipe:
        if kind not in ("coff", "elf"):
            raise Refused("target-specific imports require a single known archive format")
        allowed |= frozenset(recipe.get(f"allowed_undefined_{kind}", []))
    return allowed


def check_symbols(archive, prefix, nm=None, cxx_namespace=None, allowed_prefixes=(), allowed_undefined=(),
                  sanitize=False, recipe=None):
    """Hard gate: every defined global carries `prefix` (COMDAT constants exempt), no C++ symbol
    defined or referenced, every other undefined reference in ALLOWED_UNDEFINED or this library's
    `allowed_undefined` (recipe field), no COFF linker
    directive except CRT_NEUTRAL_DIRECTIVE (a /DEFAULTLIB or RuntimeLibrary pin would bind the host's
    CRT). Returns problems.
    With `cxx_namespace` (libssl, D-C24) C++ names inside `<cxx_namespace>::<prefix>` pass; every other
    C++ name, defined or referenced (the C++ runtime), still fails."""
    nm = find_tool(nm, ["llvm-nm"])
    if not Path(archive).is_file():
        raise Refused(f"no archive {archive}")
    defined = archive_symbols(nm, archive, "--defined-only")

    def neutral(directive):
        if directive.upper().startswith("/INCLUDE:"):
            return directive[len("/INCLUDE:"):] in defined | {"_tls_used"}
        return bool(CRT_NEUTRAL_DIRECTIVE.match(directive))
    directives_by_member, kind = archive_info(archive)
    problems = [f"linker directive in {Path(member).name}: {' '.join(bad)}"
                for member, directives in sorted(directives_by_member.items())
                for bad in [[d for d in directives if not neutral(d)]] if bad]
    undefined = archive_symbols(nm, archive, "--undefined-only") - defined
    own = cxx_namespace_matcher(cxx_namespace, prefix) if cxx_namespace else (lambda name: False)
    # Defined std:: names = the listed header-only template instantiations (std_header_only), COMDAT
    # copies without a runtime reference; an *undefined* std:: name is the runtime and fails (D-C24).
    header_only = (lambda name: std_header_only(name, prefix) or bool(CXX_ABI_HELPER.match(name))) \
        if cxx_namespace else (lambda name: False)
    for name in sorted(defined | undefined):
        if CXX_SYMBOL.match(name) and not COMDAT_CONSTANT.match(name) and not own(name) \
                and not (name in defined and header_only(name)):
            problems.append(f"C++ symbol {name}")
    for name in sorted(defined):
        if not name.startswith(prefix) and not COMDAT_CONSTANT.match(name) and not CXX_SYMBOL.match(name) \
                and not (sanitize and SANITIZER_SYMBOL.match(name)):
            problems.append(f"unprefixed defined global {name}")
    allowed = ALLOWED_UNDEFINED | frozenset(allowed_undefined)
    if recipe is not None:
        allowed |= recipe_allowed_undefined(recipe, kind)
    for name in sorted(undefined):
        if name not in allowed and name.removeprefix(IMPORT_PREFIX) not in allowed \
                and not name.startswith(prefix) and not CXX_SYMBOL.match(name) \
                and not COMDAT_CONSTANT.match(name) \
                and not (sanitize and SANITIZER_SYMBOL.match(name.removeprefix(IMPORT_PREFIX))) \
                and not (allowed_prefixes and name.removeprefix(IMPORT_PREFIX).startswith(allowed_prefixes)):
            problems.append(f"undefined reference outside the allow-list {name}")
    return problems


def prefix_header(symbols, prefix, guard):
    lines = [f"/* Generated by scripts/vendor_c.py (vendored-c.md step 2): two-pass rename. */",
             f"#ifndef {guard}", f"#define {guard}"]
    lines += [f"#define {name} {prefix}{name}" for name in sorted(symbols)]
    return "\n".join(lines + [f"#endif /* {guard} */", ""])


def public_symbols(symbols, headers):
    """The defined globals a public header names (as a whole identifier): the installed prefix
    header renames only these, never the library's internal globals."""
    text = "\n".join(path.read_text(encoding="utf-8") for path in headers if path.is_file())
    named = set(re.findall(r"[A-Za-z_][A-Za-z0-9_]*", text))
    return {name for name in symbols if name in named}


def public_headers(recipe, src):
    """(source path, installed relative path) per public header. Entries may be globs; installed
    paths are relative to `public_root` (default: the source root), e.g. include/openssl/ssl.h ->
    openssl/ssl.h."""
    root = src / recipe.get("public_root", "")
    found = []
    for pattern in recipe.get("public_headers", []):
        matches = sorted(src.glob(pattern)) if any(c in pattern for c in "*?[") else [src / pattern]
        if not matches:
            raise Refused(f"public header pattern {pattern!r} matches nothing")
        for path in matches:
            found.append((path, path.relative_to(root).as_posix() if path.is_relative_to(root) else path.name))
    return found


def boringssl_prefix_header(symbols):
    """Upstream util/make_prefix_headers.go output (C part): sym -> <BORINGSSL_PREFIX>_sym."""
    lines = ["/* Generated by scripts/vendor_c.py (vendored-c.md step 4): BORINGSSL_PREFIX symbols. */",
             "#define BORINGSSL_ADD_PREFIX(a, b) BORINGSSL_ADD_PREFIX_INNER(a, b)",
             "#define BORINGSSL_ADD_PREFIX_INNER(a, b) a ## _ ## b", ""]
    lines += [f"#define {name} BORINGSSL_ADD_PREFIX(BORINGSSL_PREFIX, {name})" for name in sorted(symbols)]
    return "\n".join(lines + [""])


# Step 6c (D-C39): one section per function / data object on every target (the GNU driver
# spelling is the clang-cl /Gy /Gw equivalent on COFF too), so the Crux link's /OPT:REF /
# --gc-sections drops the vendored functions a program never calls, not only unused archive
# members. ctest link-size builds its fixture archive with these.
SECTION_FLAGS = ("-ffunction-sections", "-fdata-sections")
NASM_FALLBACK = Path.home() / "AppData" / "Local" / "bin" / "NASM" / "nasm.exe"  # per-user install (D-C18)


def find_nasm():
    found = os.environ.get("CRUX_NASM") or shutil.which("nasm")
    if found:
        return found
    if NASM_FALLBACK.is_file():
        return str(NASM_FALLBACK)
    raise Refused("nasm not found (PATH, CRUX_NASM or ~/AppData/Local/bin/NASM); build with --no-asm")


def asm_wanted(asm):
    """D-C25: asm on by default; `--no-asm` / CRUX_VENDOR_ASM=0 keeps the OPENSSL_NO_ASM build."""
    return os.environ.get("CRUX_VENDOR_ASM", "1") != "0" if asm is None else asm


def asm_sources(recipe, src, target, asm):
    """Pre-generated asm (recipe `asm_<os>_<arch>` globs, relative to the source root) for `target`;
    [] when asm is off or the recipe has none for the target (that build defines `noasm_defines`)."""
    if not asm_wanted(asm):
        return []
    arch = target.split("-", 1)[0]
    patterns = recipe.get(f"asm_{'windows' if 'windows' in target else 'unix'}_{arch}", [])
    found = []
    for pattern in patterns:
        matches = sorted(p.relative_to(src).as_posix() for p in src.glob(pattern) if p.is_file())
        if not matches:
            raise Refused(f"asm pattern {pattern!r} matches nothing")
        found += matches
    return found


def build_defines(recipe, windows, with_asm):
    defines = list(recipe.get("defines", [])) + list(recipe.get("defines_windows" if windows else "defines_unix", []))
    return defines if with_asm else defines + list(recipe.get("noasm_defines", []))


def nasm_prefix_include(symbols, prefix):
    """make_prefix_headers.go's boringssl_prefix_symbols_nasm.inc (win64: no leading underscore)."""
    lines = ["; Generated by scripts/vendor_c.py (vendored-c.md step 4 slice 3b): BORINGSSL_PREFIX symbols."]
    lines += [f"%xdefine {name} {prefix}{name}" for name in sorted(symbols)]
    return "\n".join(lines + [""])


def asm_prefix_header(symbols):
    """make_prefix_headers.go's boringssl_prefix_symbols_asm.h (ELF part): sym -> <prefix>_sym."""
    lines = ["/* Generated by scripts/vendor_c.py (vendored-c.md step 4 slice 3b): BORINGSSL_PREFIX symbols. */",
             "#if !defined(__APPLE__)",
             "#define BORINGSSL_ADD_PREFIX(a, b) BORINGSSL_ADD_PREFIX_INNER(a, b)",
             "#define BORINGSSL_ADD_PREFIX_INNER(a, b) a ## _ ## b"]
    lines += [f"#define {name} BORINGSSL_ADD_PREFIX(BORINGSSL_PREFIX, {name})" for name in sorted(symbols)]
    return "\n".join(lines + ["#endif", ""])


def build_workers():
    workers = os.cpu_count() or 4
    if configured := os.environ.get("CRUX_BUILD_JOBS"):
        try:
            workers = min(workers, int(configured))
        except ValueError:
            raise Refused("CRUX_BUILD_JOBS must be a positive integer") from None
        if workers < 1:
            raise Refused("CRUX_BUILD_JOBS must be a positive integer")
    return workers


def build(name, out, cache_arg=None, target=None, clang=None, ar=None, asm=None, sanitize=False):
    workers = build_workers()
    directory = lib_dir(name)
    manifest = read_manifest(directory)
    recipe = read_recipe(directory)
    tarball = cached_tarball(cache_root(cache_arg), manifest)
    if not verified_cache_hit(tarball, manifest):
        raise Refused(f"{manifest['name']} {manifest['version']} not in cache; run `vendor_c.py fetch "
                      f"{manifest['name']}` first (build never downloads)")
    clang = find_tool(clang, ["clang"])
    ar = find_tool(ar, ["llvm-ar"])
    nm = find_tool(None, ["llvm-nm"])
    env = msvc_environment()
    if not target:
        target = subprocess.run([clang, "-dumpmachine"], capture_output=True, text=True, env=env).stdout.strip()
    out = Path(out).resolve()
    # Vendored dependencies (recipe `deps`, curl -> aws-lc / nghttp2 / c-ares) are built first into
    # sibling dirs `<out>/../<dep>`; their installed (prefixed) headers are what this build sees.
    dep_includes = [out.parent / dep / "include" for dep in recipe.get("deps", [])]
    missing = [str(path) for path in dep_includes if not path.is_dir()]
    if missing:
        raise Refused(f"{manifest['name']} needs its deps built first (sibling dirs): {', '.join(missing)}")
    src = out / "src"
    if src.exists():
        shutil.rmtree(src)
    safe_extract(tarball, src, manifest["archive_root"], only_paths=recipe.get("extract_paths"))
    license_path = src / manifest["license_file"]
    if not license_path.is_file() or sha256_file(license_path) != manifest["license_sha256"]:
        raise Refused(f"upstream {manifest['license_file']} differs from the MANIFEST license_sha256")
    windows = "windows" in target
    generate(recipe, src, windows)
    asm_files = asm_sources(recipe, src, target, asm)
    defines = build_defines(recipe, windows, bool(asm_files))
    if "linux" in target.split("-"):
        defines.extend(recipe.get("defines_linux", []))
    nasm = find_nasm() if any(rel.endswith(".asm") for rel in asm_files) else None
    prefix_map = f"-ffile-prefix-map={src}=/crux-vendor/{manifest['name']}-{manifest['version']}"
    archive = out / f"{manifest['name']}-{manifest['version']}.a"
    # Extra archives (recipe [[archive]], e.g. AWS-LC libssl -> aws-lc-ssl-<ver>.a, D-C24): same tree,
    # same rename pass, own archive + own symbol check (C++ allowed only inside cxx_namespace).
    groups = [(archive, sorted(recipe["sources"]) + asm_files, None)]
    for entry in recipe.get("archive", []):
        groups.append((out / f"{manifest['name']}-{entry['name']}-{manifest['version']}.a",
                       sorted(entry["sources"]), entry))
    # Both passes archive into a temp path; only a checked archive is renamed onto the final one.
    staging = out / f"{archive.name}.tmp"
    stagings = [out / f"{path.name}.tmp" for path, _, _ in groups]
    tag = manifest["name"].replace("-", "_")
    header_name = f"crux_{tag}_prefix.h"
    # Internal header (every defined global) is force-included only when compiling the library;
    # the installed public header renames only the API names its public headers declare, so a
    # caller's own `read_buf` / `fill_window` keep their names.
    internal_header = src / f"crux_{tag}_prefix_internal.h"
    header = src / header_name

    def compile_all(objects, extra):
        if objects.exists():
            shutil.rmtree(objects)
        objects.mkdir(parents=True)
        includes = [arg for rel in recipe.get("include_dirs", []) for arg in ("-I", str(src / rel))]
        includes += [arg for path in dep_includes for arg in ("-I", str(path))]

        def compile_one(job):
            rel, entry = job
            obj = objects / (rel.replace("/", "__").rsplit(".", 1)[0] + ".o")
            if rel.endswith(".asm"):
                # NASM win64 (D-C25); the files include openssl/boringssl_prefix_symbols_nasm.inc
                # (empty in pass 1, our prefix list in pass 2).
                command = [nasm, "-fwin64", "--reproducible", "-I", f"{src / 'include'}/", "-o", str(obj),
                           str(src / rel)]
                return rel, str(obj), subprocess.run(command, capture_output=True, text=True)
            if rel.endswith(".S"):
                lang = ["-x", "assembler-with-cpp"]
            elif rel.endswith(".cc"):
                # C++ (libssl, D-C24): no exceptions, no RTTI -> no C++ runtime references.
                lang = ["-x", "c++", f"-std={entry.get('std', 'c++17') if entry else 'c++17'}", "-fno-rtti"]
            else:
                lang = ["-x", "c", f"-std={recipe.get('std', 'c11')}"]
            sanitize_flags = []
            if sanitize:
                sanitize_flags = ["-fsanitize=address", "-fno-omit-frame-pointer"]
                if not windows:
                    sanitize_flags.append("-fsanitize=fuzzer-no-link")
            per_file_flags = recipe.get("source_flags", {}).get(rel, [])
            command = [clang, f"--target={target}", *lang, "-O2",
                       *SECTION_FLAGS, "-fno-exceptions", prefix_map, "-I", str(src),
                       *includes, *[f"-D{d}" for d in defines], *recipe.get("flags", []),
                       *per_file_flags, *sanitize_flags, *extra,
                       "-c", str(src / rel), "-o", str(obj)]
            # COFF objects carry a build timestamp unless incremental-linker compatibility is off.
            command.insert(-4, "-mno-incremental-linker-compatible" if windows else "-fPIC")
            run = subprocess.run(command, capture_output=True, text=True, env=env)
            if run.returncode == 0 and windows and rel.endswith(".cc"):
                strip_stl_directives(obj)  # MSVC STL CRT pins (D-C24)
            return rel, str(obj), run

        # Parallel compile; the archive member order stays the sorted source order (deterministic).
        jobs = [(rel, entry) for _, sources, entry in groups for rel in sources]
        with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as pool:
            results = list(pool.map(compile_one, jobs))
        failed = [(rel, run) for rel, _, run in results if run.returncode != 0]
        if failed:
            rel, run = failed[0]
            raise Refused(f"compile failed: {rel} (+{len(failed) - 1} more)\n{run.stderr[-4000:]}")
        built = [obj for _, obj, _ in results]
        start = 0
        for (_, sources, _), path in zip(groups, stagings):
            members = built[start:start + len(sources)]
            start += len(sources)
            if path.exists():
                path.unlink()
            # Response file: 300+ long object paths overflow the Windows 32 K command line (asm names).
            response = Path(f"{path}.rsp")
            response.write_text("\n".join(f'"{Path(m).as_posix()}"' for m in members) + "\n", encoding="utf-8")
            try:
                run = subprocess.run([ar, "rcsD", str(path), f"@{response}"], capture_output=True, text=True)
            finally:
                response.unlink(missing_ok=True)  # also when llvm-ar cannot start (OSError)
            if run.returncode != 0:
                raise Refused(f"llvm-ar failed: {run.stderr}")
        return built

    include = out / "include"
    include_staging = out / "include.tmp"
    sanitize_marker = out / ".sanitized"
    for path, _, _ in groups:
        if path.exists():
            path.unlink()  # a failed rebuild never leaves the previous archive looking current
    sanitize_marker.unlink(missing_ok=True)
    for stale in (include, include_staging):
        if stale.exists():
            shutil.rmtree(stale)  # nor the previous build's headers (prefix header names old symbols)
    # Pass 1: plain build, list the defined globals. Pass 2: force-include the prefix header so
    # definitions and references rename together, independent of object format (D-C4).
    try:
        compile_all(out / "obj-pass1", [])
        prefix = symbol_prefix(manifest)
        globals_ = set()
        for (_, _, entry), path in zip(groups, stagings):
            names = {name for name in archive_symbols(nm, path, "--defined-only")
                     if not COMDAT_CONSTANT.match(name)}
            # Weak undefined hooks (AWS-LC OPENSSL_memory_alloc ..., ELF): a host defining the same name
            # would capture them, so they rename with the library (D-C22).
            names |= weak_undefined(nm, path)
            cxx = sorted(name for name in names if CXX_SYMBOL.match(name))
            if cxx and not (entry and entry.get("cxx_namespace")):
                raise Refused(f"C++ symbols in a vendored C build: {', '.join(cxx[:10])}")
            # Namespaced C++ names rename through BORINGSSL_PREFIX's inline namespace; global-scope
            # ones (struct ssl_st ctor, lh_*_call_* inline helpers) through a pass-2 macro on their
            # outer identifier, like a C global (D-C24).
            globals_ |= {name for name in names if not CXX_SYMBOL.match(name)}
            globals_ |= {ident for name in cxx if not STD_DEFINED.match(name) and not CXX_ABI_HELPER.match(name)
                         for ident in [cxx_global_identifier(name)] if ident}
        public_paths = public_headers(recipe, src)
        public_names = public_symbols(globals_, [path for path, _ in public_paths])
        # API declared through macros (AWS-LC DECLARE_PEM_rw / ASN1 function families, D-C29): the
        # name never appears whole in a header, so the recipe names its families by pattern.
        patterns = [re.compile(p) for p in recipe.get("public_symbol_patterns", [])]
        public_names |= {name for name in globals_ if any(p.match(name) for p in patterns)}
        header.write_text(prefix_header(public_names, prefix, f"CRUX_{tag.upper()}_PREFIX_H"), encoding="utf-8",
                          newline="\n")
        if recipe.get("prefix_mode") == "boringssl":
            # Native AWS-LC / BoringSSL rename (D-C20): base.h includes boringssl_prefix_symbols.h
            # unconditionally (upstream ships it empty); BORINGSSL_PREFIX only names the C++ inline
            # namespace. We fill it in make_prefix_headers.go's format (no Go) for pass 2.
            native = src / "include" / "openssl" / "boringssl_prefix_symbols.h"
            # Asm twins (slice 3b): asm_base.h includes the `_asm.h` one, every NASM file the `.inc`.
            generated = {native: boringssl_prefix_header(globals_),
                         native.with_name("boringssl_prefix_symbols_asm.h"): asm_prefix_header(globals_),
                         native.with_name("boringssl_prefix_symbols_nasm.inc"): nasm_prefix_include(globals_, prefix)}
            shipped = {path: path.read_bytes() for path in generated}
            for path, text in generated.items():
                path.write_text(text, encoding="utf-8", newline="\n")
            # Build-only copy for upstream's C++ tests (crypto_test / ssl_test reach internals by their
            # plain names, like the library sources do); never installed.
            native_copy = out / "native-prefix" / "openssl" / native.name
            if native_copy.parent.parent.exists():
                shutil.rmtree(native_copy.parent.parent)
            native_copy.parent.mkdir(parents=True)
            shutil.copyfile(native, native_copy)
            extra = [f"-DBORINGSSL_PREFIX={prefix.rstrip('_')}"]
        else:
            native = None
            internal_header.write_text(prefix_header(globals_, prefix, f"CRUX_{tag.upper()}_PREFIX_INTERNAL_H"),
                                       encoding="utf-8", newline="\n")
            extra = ["-include", str(internal_header)]
        built = compile_all(out / "obj", extra)
        if native:
            # base.h includes it unconditionally: the installed copy stays upstream's empty one and
            # callers rename through crux_<lib>_prefix.h (D-C14), never through BORINGSSL_PREFIX.
            for path, data in shipped.items():
                path.write_bytes(data)
        shutil.rmtree(out / "obj-pass1")
        for (path, _, entry), staged in zip(groups, stagings):
            problems = check_symbols(staged, prefix, nm, entry.get("cxx_namespace") if entry else None,
                                     dep_prefixes(recipe), sanitize=sanitize, recipe=recipe)
            if problems:
                raise Refused(f"symbol check failed for {path}:\n  " + "\n  ".join(problems[:40]))
        for (path, _, _), staged in zip(groups, stagings):
            os.replace(staged, path)
        if sanitize:
            sanitize_marker.write_text("asan\n", encoding="utf-8", newline="\n")
    finally:
        for staged in stagings:
            if staged.exists():
                staged.unlink()
    # Headers staged beside the archive and renamed in one step: never a half-written include dir.
    include_staging.mkdir()
    shutil.copyfile(header, include_staging / header_name)
    for path, installed in public_paths:
        # Callers see the prefixed names through the same header the archive was built with.
        text = path.read_text(encoding="utf-8")
        # OpenSSL-compat self-defines (`#define SSL_CTX_set_min_proto_version SSL_CTX_set_min_proto_version`,
        # for `#ifdef` probes) would undo the rename after the declaration: the prefix header already
        # defines the name, so drop the self-define (the `#ifdef` probe still sees a macro).
        text = re.sub(r"(?m)^[ \t]*#[ \t]*define[ \t]+(\w+)[ \t]+(\w+)[ \t]*$",
                      lambda m: f"/* crux: {m.group(1)} renamed by {header_name} */"
                      if m.group(1) == m.group(2) and m.group(1) in public_names else m.group(0), text)
        target_path = include_staging / installed
        target_path.parent.mkdir(parents=True, exist_ok=True)
        target_path.write_text(f'#include "{header_name}"\n' + text, encoding="utf-8", newline="\n")
    os.replace(include_staging, include)
    shutil.copyfile(license_path, out / f"{manifest['name']}.notice")
    extras = "".join(f" + {path.name}" for path, _, _ in groups[1:])
    print(f"vendor_c: built {archive}{extras} ({len(built)} objects, {len(globals_)} symbols -> {prefix}*, {target})")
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


def stage_layout(directory):
    """Derive the link order and file contents from the pinned recipe and license."""
    manifest = read_manifest(directory)
    recipe = read_recipe(directory)
    name, version = manifest["name"], manifest["version"]
    archives = [f"{name}-{entry['name']}-{version}.a" for entry in recipe.get("archive", [])]
    archives.append(f"{name}-{version}.a")
    if any(not safe_relative(archive) or "/" in archive for archive in archives):
        raise Refused(f"invalid archive filename in {directory}")
    license_text = (directory / Path(manifest["license_file"]).name).read_text(encoding="utf-8", errors="replace")
    metadata = {
        "ARCHIVES": "".join(f"{archive}\n" for archive in archives),
        "DEPS": "".join(f"{dep}\n" for dep in recipe.get("deps", [])),
        "NOTICE.txt": f"{name} {version} ({manifest['license']}), {manifest['url']}\n\n{license_text}",
    }
    return manifest, archives, metadata


def stage(name, built, into):
    """Toolchain layout (vendored-c.md step 6, D-C32): <into>/<lib>/ gets the built archives, ARCHIVES
    (their link order, one file name per line: extra archives such as aws-lc-ssl before the main one),
    DEPS (recipe `deps`, one vendored library per line) and NOTICE.txt (the pinned license text).
    `built` is the `build --out` dir of that library. cruxc reads exactly these files (link.cpp)."""
    directory = lib_dir(name)
    manifest, archives, metadata = stage_layout(directory)
    built, dest = Path(built), Path(into) / manifest["name"]
    if (built / ".sanitized").exists():
        raise Refused(f"stage {name}: refusing to stage --sanitize archives from {built}")
    missing = [str(built / archive) for archive in archives if not (built / archive).is_file()]
    if missing:
        raise Refused(f"stage {name}: not built: {', '.join(missing)}")
    shutil.rmtree(dest, ignore_errors=True)
    dest.mkdir(parents=True)
    for archive in archives:
        shutil.copyfile(built / archive, dest / archive)
    for filename, content in metadata.items():
        (dest / filename).write_bytes(content.encode("utf-8"))
    print(f"vendor_c: staged {manifest['name']} {manifest['version']} -> {dest}")
    return dest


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
        elif args[:1] == ["--check-symbols"]:
            prefix = option(args, "--prefix")
            namespace = option(args, "--cxx-namespace")
            if len(args) != 2:
                raise Refused("usage: --check-symbols <archive> [--prefix P] [--cxx-namespace NS]")
            archive = Path(args[1])
            allowed = ()
            recipe = None
            if not prefix:
                # <lib>-<version>.a (or <lib>-<extra>-<version>.a, D-C24) names its library: the
                # prefix comes from that MANIFEST, the C++ namespace from the recipe's [[archive]].
                lib = re.match(r"^(.+?)-\d[^-]*\.a$", archive.name)
                if not lib:
                    raise Refused(f"cannot tell the library from {archive.name}; pass --prefix")
                name, extra = lib.group(1), None
                if not (VENDOR / name / "MANIFEST").is_file() and "-" in name:
                    name, extra = name.rsplit("-", 1)
                directory = lib_dir(name)
                prefix = symbol_prefix(read_manifest(directory))
                recipe = read_recipe(directory)
                allowed = dep_prefixes(recipe)
                if extra:
                    entries = [e for e in recipe.get("archive", []) if e["name"] == extra]
                    if not entries:
                        raise Refused(f"{name} recipe has no [[archive]] {extra!r}")
                    namespace = namespace or entries[0].get("cxx_namespace")
            problems = check_symbols(archive, prefix, None, namespace, allowed, recipe=recipe)
            if problems:
                raise Refused(f"symbol check failed for {archive}:\n  " + "\n  ".join(problems[:40]))
            print(f"vendor_c: {archive.name} symbols ok ({prefix}*)")
        elif args[:1] == ["fetch"]:
            url = option(args, "--url")
            offline = "--offline" in args
            args = [a for a in args if a != "--offline"]
            if len(args) != 2:
                raise Refused("usage: fetch <lib> [--cache DIR] [--url URL] [--offline]")
            fetch(args[1], cache, url, offline)
        elif args[:1] == ["stage"]:
            built = option(args, "--built")
            into = option(args, "--into")
            if len(args) != 2 or not built or not into:
                raise Refused("usage: stage <lib> --built DIR --into VENDOR_ROOT")
            stage(args[1], built, into)
        elif args[:1] == ["build"]:
            out = option(args, "--out")
            target = option(args, "--target")
            clang = option(args, "--clang")
            ar = option(args, "--ar")
            asm = False if "--no-asm" in args else None
            sanitize = "--sanitize" in args
            args = [a for a in args if a not in ("--no-asm", "--sanitize")]
            if len(args) != 2 or not out:
                raise Refused("usage: build <lib> --out DIR [--cache DIR] [--target T] [--clang P] [--ar P] "
                              "[--no-asm] [--sanitize]")
            build(args[1], out, cache, target, clang, ar, asm, sanitize=sanitize)
        else:
            print(__doc__)
            return 2
    except Refused as error:
        print(f"vendor_c: error: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
