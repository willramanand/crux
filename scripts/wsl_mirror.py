#!/usr/bin/env python3
"""Mirror a worktree onto WSL ext4 for the Linux gates (dev tooling, never ships; T1.2, D90).

  python3 -I scripts/wsl_mirror.py --src <worktree> --list <NUL-separated file list> [--modes <file>] --dst <dir>

--list holds `git ls-files -z -c -o --exclude-standard` as written on the Windows side, so the mirror
sees the same working tree as `/mnt/c` did (uncommitted files included). Files are compared by content:
an unchanged file keeps its mtime, a changed one is rewritten (temp file + rename, current mtime, so
ninja always sees the change). Files and directories not in the list are deleted, except the top-level
`build*/` directories (incremental Linux builds), which are never entered.

Modes: a mirrored file is 0755 when git's index says 100755 (--modes holds `git ls-files -s -z`, written on
the Windows side), else 0644. A listed file git does not track (new, uncommitted) is 0755 only when it starts
with `#!`. The mode never comes from the source file's own bits: drvfs reports 0777 / 0755 for every file.

Guards (all checked before anything is written or deleted; a violation exits 2 and changes nothing):
- the destination must lie strictly inside ~/tmp/crux-gates/ (after resolving symlinks and `..`), and
  must not itself be a symlink;
- no symlink anywhere: not a listed source file or its parent directories, not in the destination
  tree (outside the untouched top-level `build*/`), so a delete never follows a link out of the tree;
- list entries must be relative, without `.` / `..` / empty components, and never under a top-level
  `build*/` directory.
Prints the resolved destination on stdout; a one-line summary goes to stderr.
"""
import argparse
import os
import shutil
import stat
import sys

DEFAULT_ROOT = "~/tmp/crux-gates"
TEMP_SUFFIX = ".wsl-mirror-tmp"
GIT_DIR_MARKER = ".crux-git-dir"  # read by scripts/check_zed_grammar_pin.py


class GuardError(Exception):
    """A data-safety guard refused the run (exit 2, nothing changed)."""


def is_build_dir_name(name):
    return name.startswith("build")


def is_within(path, root):
    """True if `path` is `root` or below it (both absolute, already resolved)."""
    try:
        return os.path.commonpath([path, root]) == root
    except ValueError:  # different drives (Windows)
        return False


def resolve_destination(dst, root):
    """Absolute real destination strictly inside the real root, else GuardError."""
    root_real = os.path.realpath(os.path.abspath(os.path.expanduser(root)))
    dst_abs = os.path.abspath(os.path.expanduser(dst))
    if os.path.islink(dst_abs):
        raise GuardError(f"destination {dst_abs} is a symlink")
    dst_real = os.path.realpath(dst_abs)
    if dst_real == root_real or not is_within(dst_real, root_real):
        raise GuardError(f"destination {dst_real} is not inside {root_real}")
    return dst_real


def parse_list(data):
    """NUL-separated relative paths (bytes) -> sorted unique tuples of components."""
    entries = set()
    for raw in data.split(b"\0"):
        if not raw:
            continue
        name = os.fsdecode(raw)
        if name.startswith(("/", "\\")) or (len(name) > 1 and name[1] == ":"):
            raise GuardError(f"list entry {name!r} is absolute")
        parts = tuple(name.split("/"))
        if any(part in ("", ".", "..") or "\\" in part for part in parts):
            raise GuardError(f"list entry {name!r} has an empty, '.', '..' or backslash component")
        if len(parts) > 1 and is_build_dir_name(parts[0]):
            raise GuardError(f"list entry {name!r} is under a top-level build*/ directory")
        entries.add(parts)
    return sorted(entries)


def check_source(src, entries):
    """Listed files that exist in src (regular files only; a symlink anywhere -> GuardError)."""
    checked_dirs = set()
    present = []
    for parts in entries:
        for depth in range(1, len(parts)):
            directory = parts[:depth]
            if directory in checked_dirs:
                continue
            path = os.path.join(src, *directory)
            if os.path.islink(path):
                raise GuardError(f"source directory {path} is a symlink")
            checked_dirs.add(directory)
        path = os.path.join(src, *parts)
        try:
            info = os.lstat(path)
        except FileNotFoundError:
            continue  # tracked but deleted in the working tree: not mirrored (an old copy is deleted)
        if not stat.S_ISREG(info.st_mode):
            kind = "a symlink" if stat.S_ISLNK(info.st_mode) else "not a regular file"
            raise GuardError(f"source {path} is {kind}")
        present.append(parts)
    return present


def plan_deletions(dst, wanted_files, wanted_dirs):
    """Walk dst without following links -> (extra files, extra dirs bottom-up). Symlink -> GuardError."""
    extra_files, extra_dirs = [], []

    def walk(directory, rel, keep):
        with os.scandir(directory) as scan:
            children = sorted(scan, key=lambda entry: entry.name)
        for entry in children:
            child = rel + (entry.name,)
            if not rel and is_build_dir_name(entry.name) and entry.is_dir(follow_symlinks=False):
                continue  # top-level build*/: never entered, never deleted
            if entry.is_symlink():
                raise GuardError(f"destination entry {entry.path} is a symlink")
            if entry.is_dir(follow_symlinks=False):
                child_keep = keep and child in wanted_dirs
                walk(entry.path, child, child_keep)
                if not child_keep:
                    extra_dirs.append(entry.path)
            elif not keep or child not in wanted_files:
                extra_files.append(entry.path)

    if os.path.isdir(dst):
        walk(dst, (), True)
    return extra_files, extra_dirs


def same_content(left, right, chunk=1 << 20):
    with open(left, "rb") as a, open(right, "rb") as b:
        while True:
            block = a.read(chunk)
            if block != b.read(chunk):
                return False
            if not block:
                return True


def parse_modes(data):
    """`git ls-files -s -z` output (bytes: `<mode> <sha> <stage>`, a tab, `<path>`, NUL) -> {path parts: mode}.
    An unmerged path lists stages 1-3; the first listed wins (none is a mode we could trust more)."""
    modes = {}
    for raw in data.split(b"\0"):
        if not raw:
            continue
        meta, separator, name = raw.partition(b"\t")
        fields = meta.split()
        if not separator or len(fields) != 3:
            raise GuardError(f"modes entry {raw[:60]!r} is not `git ls-files -s -z` output")
        modes.setdefault(tuple(os.fsdecode(name).split("/")), fields[0].decode("ascii", "replace"))
    return modes


def has_shebang(src_path):
    with open(src_path, "rb") as handle:
        return handle.read(2) == b"#!"


def wanted_mode(src_path, parts=None, modes=None):
    """0755 / 0644: the git index mode when `modes` knows the file, else 0755 only for a `#!` file."""
    if modes is not None and parts in modes:
        return 0o755 if modes[parts] == "100755" else 0o644
    return 0o755 if has_shebang(src_path) else 0o644


def mirror(src, list_data, dst, root=DEFAULT_ROOT, modes_data=None, git_dir=None):
    """Mirror; returns (resolved dst, counts dict). Raises GuardError before any change.
    git_dir: the worktree's git dir (as this side sees it), written to dst/GIT_DIR_MARKER so
    history checks (scripts/check_zed_grammar_pin.py) work in the .git-less mirror."""
    src = os.path.abspath(src)
    if not os.path.isdir(src) or os.path.islink(src):
        raise GuardError(f"source {src} is not a directory")
    dst = resolve_destination(dst, root)
    entries = parse_list(list_data)
    modes = parse_modes(modes_data) if modes_data is not None else None
    present = check_source(src, entries)
    wanted_files = set(present)
    if git_dir is not None:
        if not git_dir or "\n" in git_dir or not os.path.isabs(git_dir):
            raise GuardError(f"git dir {git_dir!r} is not an absolute path")
        if (GIT_DIR_MARKER,) in wanted_files:
            raise GuardError(f"{GIT_DIR_MARKER} is a listed file")
        wanted_files.add((GIT_DIR_MARKER,))
    wanted_dirs = {parts[:depth] for parts in present for depth in range(1, len(parts))}
    extra_files, extra_dirs = plan_deletions(dst, wanted_files, wanted_dirs)

    for path in extra_files:
        os.unlink(path)
    for path in extra_dirs:  # bottom-up: children were appended first
        os.rmdir(path)
    os.makedirs(dst, exist_ok=True)
    written = unchanged = 0
    for parts in present:
        source = os.path.join(src, *parts)
        target = os.path.join(dst, *parts)
        mode = wanted_mode(source, parts, modes)
        if os.path.isfile(target) and os.path.getsize(target) == os.path.getsize(source) and same_content(source, target):
            if stat.S_IMODE(os.lstat(target).st_mode) != mode:
                os.chmod(target, mode)
            unchanged += 1
            continue
        os.makedirs(os.path.dirname(target), exist_ok=True)
        temp = target + TEMP_SUFFIX
        shutil.copyfile(source, temp)
        os.chmod(temp, mode)
        os.replace(temp, target)
        written += 1
    if git_dir is not None:
        marker = os.path.join(dst, GIT_DIR_MARKER)
        with open(marker + TEMP_SUFFIX, "w", encoding="utf-8", newline="\n") as handle:
            handle.write(git_dir + "\n")
        os.replace(marker + TEMP_SUFFIX, marker)
    counts = {"files": len(present), "written": written, "unchanged": unchanged,
              "deleted_files": len(extra_files), "deleted_dirs": len(extra_dirs)}
    return dst, counts


def main(argv=None):
    parser = argparse.ArgumentParser(description="Mirror a worktree onto WSL ext4 (D90).")
    parser.add_argument("--src", required=True, help="worktree (e.g. its /mnt/c path)")
    parser.add_argument("--list", required=True, help="file of NUL-separated paths relative to --src")
    parser.add_argument("--modes", help="file with `git ls-files -s -z` (index modes; default: `#!` decides)")
    parser.add_argument("--dst", required=True, help="destination, strictly inside ~/tmp/crux-gates/")
    parser.add_argument("--git-dir", help="worktree's git dir (e.g. its /mnt/c path), written to dst/.crux-git-dir")
    args = parser.parse_args(argv)
    try:
        with open(args.list, "rb") as handle:
            data = handle.read()
        modes_data = None
        if args.modes:
            with open(args.modes, "rb") as handle:
                modes_data = handle.read()
        dst, counts = mirror(args.src, data, args.dst, modes_data=modes_data, git_dir=args.git_dir)
    except GuardError as error:
        print(f"wsl_mirror: refused: {error}", file=sys.stderr)
        return 2
    print(f"wsl_mirror: {counts['files']} files: {counts['written']} written, {counts['unchanged']} unchanged, "
          f"{counts['deleted_files']} deleted ({counts['deleted_dirs']} dirs)", file=sys.stderr)
    print(dst)
    return 0


if __name__ == "__main__":
    sys.exit(main())
