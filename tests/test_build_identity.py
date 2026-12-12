"""Audit the configured compiler identity against actual Ninja inputs and depfiles."""

from pathlib import Path
import re
import subprocess
import sys


def path(base, name):
    # Ninja prints shell-quoted inputs and unquoted dependency records.
    if name.startswith(("'", '"')) and name.endswith(name[0]):
        name = name[1:-1]
    return (base / name.replace("\\", "/")).resolve()


def records(build, objects, lines, legacy):
    if not lines.strip():
        raise SystemExit("Ninja reported no dependency records")
    found = set()
    included = set()
    for block in lines.strip().split("\n\n"):
        header, *files = block.splitlines()
        name, _, status = header.partition(": #deps ")
        obj = path(build, name)
        if obj not in objects:
            continue
        if not status.endswith("(VALID)") or not files or len(files) != int(status.partition(",")[0]):
            raise SystemExit(f"Missing, empty or stale dependency record: {header}")
        found.add(obj)
        included.update(line.strip() for line in files)

    # Before CMake 3.29 Ninja's log excludes custom DEPFILE edges. The original
    # Clang depfile survives next to the runtime output on those versions.
    if legacy:
        for obj in objects - found:
            if not obj.is_relative_to(build / "generated/runtime"):
                continue
            dep = obj.with_suffix(".o.d")
            if not dep.exists() or dep.stat().st_mtime_ns < obj.stat().st_mtime_ns:
                continue
            rule = dep.read_text(encoding="utf-8").replace("\\\n", "")
            target, _, body = rule.partition(": ")
            if body.strip() and path(build, target.replace("\\ ", " ")) == obj:
                included.update(f.replace("\\ ", " ") for f in re.split(r"(?<!\\)\s+", body.strip()))
                found.add(obj)
    if objects != found:
        raise SystemExit(f"Missing dependency records for {sorted(objects - found)}")
    return {path(build, f) for f in included}


def main(ninja, build, legacy):
    source = Path(__file__).resolve().parents[1]

    def query(*args):
        return subprocess.check_output([ninja, "-C", build, "-t", *args], encoding="utf-8")

    # Limit the audit to the installed pair. Other Ninja targets include test fixtures.
    graph = {path(build, name) for name in query("inputs", "cruxc", "crux").splitlines()}
    objects = {f for f in graph if f.suffix in (".obj", ".o")}
    if not objects:
        raise SystemExit("Ninja reported no reachable objects")
    deps = records(build, objects, query("deps"), legacy)
    if not deps:
        raise SystemExit("Ninja reported no included files")

    generated = {build / "generated" / name for name in (
        "build_id.hpp", "identity-context.txt", "identity-inputs.txt", "config.hpp",
        "runtime/crux_asan_options.h", "natvis.inc", "runtime_objects.inc",
    )}
    # Ninja can hide configure inputs behind CMake's phony regeneration edges.
    # Check producers of the generated controls and headers independently.
    required = {source / name for name in (
        "CMakeLists.txt", "src/config.hpp.in", "scripts/compiler_identity.cmake",
        "scripts/build_id.cmake", "scripts/link_command.cmake", "scripts/find_libclang.cmake",
        "scripts/embed_runtime.cmake", "scripts/embed_text.cmake",
    )}
    errors = []
    for f in sorted(graph | deps):
        if f.is_relative_to(build):
            if f not in generated and (f in deps or f.suffix not in (".o", ".obj", ".lib", ".a", ".exe", "")):
                errors.append(f"Unclassified generated input: {f}")
        elif f.is_relative_to(source):
            required.add(f)

    manifest = build / "generated/identity-inputs.txt"
    names = manifest.read_text(encoding="utf-8").splitlines()
    if names != sorted(set(names)) or any(Path(name).is_absolute() for name in names):
        errors.append("Expected sorted, unique, source-relative compiler inputs")
    inputs = {path(source, name) for name in names}
    for f in sorted(inputs):
        if (not f.is_file() or f.is_relative_to(build) or not f.is_relative_to(source)
                or f.relative_to(source).parts[0] in ("tests", "stdlib", "examples", "tools")
                or f.suffix in (".o", ".obj", ".lib", ".a", ".exe", ".cx")):
            errors.append(f"Forbidden identity input: {f}")

    def missing(paths):
        return required - paths

    for f in sorted(missing(inputs)):
        origin = "inputs" if f in graph else "deps" if f in deps else "producer"
        errors.append(f"Uncovered ({origin}): {f.relative_to(source)}")
    if errors:
        raise SystemExit("\n".join(errors))
    # A broken scan that misses either class must not produce a green audit.
    for name, observed in (("src/main.cpp", graph), ("src/diagnostic_index.inc", deps)):
        item = source / name
        if item not in observed or missing(inputs - {item}) != {item}:
            raise SystemExit(f"Negative control failed: {name}")
    print(f"Covered {len(required)} inputs from {len(objects)} objects, {len(inputs)} manifest entries")


if __name__ == "__main__":
    main(sys.argv[1], Path(sys.argv[2]).resolve(), sys.argv[3] == "legacy")
