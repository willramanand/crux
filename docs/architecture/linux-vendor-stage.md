# Linux vendor staging

The Linux test suite needs `vendor-stage` beside `cruxc`. A normal run of
`bash scripts/build-linux.sh Release` builds the compiler, fetches missing pinned sources,
stages the libraries and runs CTest. Fuzz builds and `--skip-tests` skip staging.

## Stage separately

To prepare a Release build for a focused test on Ubuntu x64, run

```bash
bash scripts/build-linux.sh Release --skip-tests
CRUX_CLANG=/usr/bin/clang-23 CRUX_BUILD_JOBS=2 python3 -I scripts/stage_vendors.py build-linux-release --fetch
ctest --test-dir build-linux-release -R '^doc-examples-std$' --output-on-failure
```

Omit `--fetch` for an offline build. The command checks every pinned archive in
`build-linux-release/vendor-cache` before compiling. Use `--cache DIR` to select another cache.
Set `CRUX_BUILD_JOBS` to limit concurrent compiler processes per vendor build.

The command builds the ten libraries with generated std bindings plus c-ares. AWS-LC precedes
ngtcp2 because ngtcp2 needs its headers. Curl is outside this set. The archive list, dependency
list and license notice accompany each library. The current stage stays in place until the
new tree is complete. Each existing library must have exactly the archive names and metadata
from its pinned recipe. The command replaces those named archives and refuses extra files,
links and Windows reparse points. If a version changes or you keep custom libraries, save the
existing stage elsewhere before building. If interrupted during replacement, inspect
`vendor-stage.previous` before retrying. Run staging with no concurrent access to the directory.

## Platform checks

SQLite 3.54.1 needed 31 additional imports on Ubuntu. The LLVM symbol check uses the archive
members' object format to select the recipe's ELF or COFF imports. This applies at build time
and in the standalone check. Mixed or unknown formats cannot use these permissions.
The shared import list stays unchanged.

In c-ares 1.34.5, 89 translation units failed without Linux feature definitions. The recipe
supplies the glibc features for threaded lookups, epoll and kernel randomness using the pinned
source's configuration headers. The build runs no upstream configuration scripts.

`vendor-cxx-check` checks allowed and rejected imports on both platforms. `vendor-c-ares` runs
a local hosts-file lookup, and `vendor-repro-net` compares two cold builds. `vendor-stage`
checks offline refusal, dependency order, layout and recovery after failure.

## Rebuilding the std bindings

The Unix zlib-ng recipe enables `Z_HAVE_UNISTD_H`. Its installed `zconf-ng.h` then includes
`unistd.h` for the POSIX file offset type. The binding generator parses these headers with
`-nostdinc` and the fixed Linux x64 headers in `third_party/vendor/_bind_sys`. Supply
`off_t` through the existing `sys/types.h` there. Keep the host SDK outside the search
path. The `vendor-bindings` test regenerates all ten binding modules and rejects drift.

Keep unpacked sources and scratch builds outside the source tree when preparing an archive
for Linux tests. Use sibling source and build directories. This keeps upstream Markdown
away from the repository link checker.
