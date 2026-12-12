"""Build the pinned std libraries beside cruxc. Offline unless --fetch is given."""
import argparse
from pathlib import Path
import shutil
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import vendor_c  # noqa: E402

# ngtcp2 needs the installed headers from the sibling aws-lc build. std does not use curl.
LIBRARIES = ("argon2", "aws-lc", "blake3", "c-ares", "llhttp", "lz4", "nghttp2", "ngtcp2",
             "sqlite", "zlib-ng", "zstd")


def check_destination(stage):
    """A hand-staged extra library or local file must survive a normal test build."""
    previous = stage.with_suffix(".previous")
    if previous.exists() or previous.is_symlink():
        raise vendor_c.Refused(f"previous stage still present at {previous}")
    if stage.is_symlink():
        raise vendor_c.Refused(f"refusing to replace symlink {stage}")
    if stage.exists():
        for lib in stage.iterdir():
            if lib.name not in LIBRARIES or lib.is_symlink() or not lib.is_dir():
                raise vendor_c.Refused(f"unexpected entry {lib}")
            index = lib / "ARCHIVES"
            if not index.is_file() or index.is_symlink():
                raise vendor_c.Refused(f"expected regular file {index}")
            archives = index.read_text(encoding="utf-8").splitlines()
            for item in lib.iterdir():
                metadata = item.name in ("ARCHIVES", "DEPS", "NOTICE.txt")
                archive = item.name in archives and item.match(f"{lib.name}-*.a")
                if item.is_symlink() or not item.is_file() or not (metadata or archive):
                    raise vendor_c.Refused(f"unexpected entry {item}")
    return previous


def publish(candidate, stage):
    previous = check_destination(stage)
    if not stage.exists():
        candidate.rename(stage)
        return
    stage.rename(previous)
    try:
        candidate.rename(stage)
    except OSError:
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
