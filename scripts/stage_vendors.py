"""Build the pinned std libraries beside cruxc. Offline unless --fetch is given."""
import argparse
import os
from pathlib import Path
import shutil
import stat
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import vendor_c  # noqa: E402

# ngtcp2 needs the installed headers from the sibling aws-lc build. std does not use curl.
LIBRARIES = ("argon2", "aws-lc", "blake3", "c-ares", "llhttp", "lz4", "nghttp2", "ngtcp2",
             "sqlite", "zlib-ng", "zstd")


def checked_stat(path):
    info = path.lstat()
    if stat.S_ISLNK(info.st_mode) or getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT:
        raise vendor_c.Refused(f"refusing to replace link or reparse point {path}")
    return info


def check_stage(stage):
    """Only a pinned recipe can identify managed files. Never trust the old ARCHIVES list."""
    if not stat.S_ISDIR(checked_stat(stage).st_mode):
        raise vendor_c.Refused(f"expected directory {stage}")
    for lib in stage.iterdir():
        if lib.name not in LIBRARIES or not stat.S_ISDIR(checked_stat(lib).st_mode):
            raise vendor_c.Refused(f"unexpected entry {lib}")
        _, archives, metadata = vendor_c.stage_layout(vendor_c.VENDOR / lib.name)
        expected = set(archives) | metadata.keys()
        for item in lib.iterdir():
            info = checked_stat(item)
            if item.name not in expected or not stat.S_ISREG(info.st_mode):
                raise vendor_c.Refused(f"unexpected entry {item}")
            if item.name in metadata:
                content = metadata[item.name].encode("utf-8")
                if info.st_size != len(content) or item.read_bytes() != content:
                    raise vendor_c.Refused(f"modified stage metadata {item}")
            expected.remove(item.name)
        if expected:
            raise vendor_c.Refused(f"incomplete stage {lib}")


def check_destination(stage):
    previous = stage.with_suffix(".previous")
    if os.path.lexists(previous):
        raise vendor_c.Refused(f"previous stage still present at {previous}")
    if os.path.lexists(stage):
        check_stage(stage)
    return previous


def publish(candidate, stage):
    previous = check_destination(stage)
    if not stage.exists():
        candidate.rename(stage)
        return
    stage.rename(previous)
    try:
        check_stage(previous)
        candidate.rename(stage)
    except (OSError, vendor_c.Refused, UnicodeError):
        previous.rename(stage)
        raise
    shutil.rmtree(previous)


def stage_std(build_dir, cache, fetch):
    vendor_c.build_workers()
    stage = build_dir / "vendor-stage"
    check_destination(stage)
    for name in LIBRARIES:
        directory = str(vendor_c.VENDOR / name)
        vendor_c.check(directory, cache)
        vendor_c.fetch(directory, cache, offline=not fetch)
    build_dir.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=build_dir, prefix="build-vendors-") as work:
        candidate = Path(work) / "vendor-stage"
        for name in LIBRARIES:
            directory = str(vendor_c.VENDOR / name)
            vendor_c.build(directory, Path(work) / name, cache)
            vendor_c.stage(directory, Path(work) / name, candidate)
        publish(candidate, stage)
    print(f"stage_vendors: staged {len(LIBRARIES)} libraries in {stage}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build_dir", type=Path, help="build directory containing cruxc")
    parser.add_argument("--cache", type=Path, help="archive cache (default BUILD_DIR/vendor-cache)")
    parser.add_argument("--fetch", action="store_true", help="download missing archives from their pinned URLs")
    args = parser.parse_args()
    try:
        stage_std(args.build_dir, args.cache or args.build_dir / "vendor-cache", args.fetch)
    except (vendor_c.Refused, OSError, UnicodeError) as error:
        print(f"stage_vendors: error: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
