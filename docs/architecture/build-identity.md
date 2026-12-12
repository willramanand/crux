# L1.1 — One build identity for the compiler and project tool

**Status** — The input collector, versioned hash and Ninja audit are implemented. Executable
verification, no-op cache checks and daemon protocol changes remain open. No language changes.
This replaces the two-stage proposal in [the performance audit, §5](lang-review/06-build-perf-architecture.md).
See [the L roadmap](language-simplification-roadmap.md) for dependencies.

## What must hold

Build `cruxc` and `crux` with the same SHA-256 identity. The aliases `clynxc` and `clynx` copy those
binaries. Changing any repository input compiled or embedded in either tool, or changing the effective
build configuration, must invalidate that identity before either tool links. Repeating an unchanged
build must leave the generated header untouched. There is no bootstrap compiler or frontend archive.

The compiler uses `CRUX_BUILD_ID` in the std summary context, code generation keys and link identity
(`src/main.cpp`, `src/build_cache.cpp`). A missed input permits reuse of an old result after a compiler
change. Both executables use the ID to reach resident workers. A worker with another ID must refuse
the request even if the client specifies the same socket.

## Evidence and regression test

The Windows x64 Release build at L0.4 has 151 entries in `generated/identity-inputs.txt`.
The nonrecursive globs and manual list in `CMakeLists.txt` miss these inputs.

| Independent observation | Missing from the list |
|---|---|
| 264 distinct repository source paths from the Ninja graph | 116. These include 36 doc, LSP and bind-c sources, three runtime files, the Windows manifest, the hash script and 75 vendored files. |
| Dependency records for all 198 reachable objects | 262 additional paths. These include 224 `.h`, 23 `.hpp`, five `.def` and ten `.inc` files. |
| Union | 378 distinct omissions, including `src/diagnostic_index.inc`, `src/codegen/arch_intrinsics.inc` and `src/bind_c/libclang.def`. |

Add a Ninja CTest in `tests/test_build_identity.py` after building the two targets. Use the configured
Ninja executable and the following queries. Counts above describe one build and must never become
expected constants.

```sh
ninja -C <build> -t inputs cruxc crux
ninja -C <build> -t deps
```

1. Resolve relative paths against the binary directory. Strip enclosing quotes, normalize separators
   and compare by host path rules. Collect the graph inputs and the `.obj` and `.o` outputs among them,
   including custom runtime objects. Read only dependency records for those objects. Require a valid
   record for every reachable compile with a depfile. Reject missing or stale records and empty scans.
2. Take the union. Classify generated paths under the binary directory **before** testing whether a
   path is inside the source tree. Compare all remaining repository files against the identity list.
   Report every uncovered path and its origin. Ignore external SDK paths in this source comparison.
   Audit generated inputs against the producer rules below. Fail on an unclassified generated header.
3. Ninja also reports dependencies introduced by the identity rule itself. The comparison is one-way.
   Add negative controls that remove a target source and an included fragment from a copy of the list,
   then check the reported paths. Check forbidden inputs separately, including std sources, test
   programs, build outputs and the identity header itself. Run on Windows and Linux.

## Construct the identity

1. In `CMakeLists.txt`, finalize the input list **after** both target graphs and platform link options
   are declared, before the test block. Keep the generated header as an output consumed by both
   executables. Start at `cruxc` and `crux`, walk local linked targets once and collect their `SOURCES`
   relative to each target's source directory. Today this includes `crux_frontend`, `crux_codegen`,
   `crux_tool`, `crux_noop`, `crux_runtime` and `crux_blake3`. Include file-valued `LINK_DEPENDS`
   such as `src/cruxc.manifest`. Resolve conditional entries for the active configuration or fail
   configuration on unsupported expressions. Never silently discard one.
2. Cover includes on the first build using recursive `CONFIGURE_DEPENDS` globs for headers, templates,
   `.inc` and `.def` under `src`, `runtime` and the compiler's vendor roots. Match `*.h`, `*.hpp`, `*.in`,
   `*.inc` and `*.def`. Use the `third_party/` subdirectories `blake3`, `compiler-rt`, `core-math`, `llvm`,
   `llvm-libc` and `tomlplusplus`.
   Include their source pins where present. Share the runtime command input lists with the identity
   rule, including `panic.c`, the C files it includes, `cpu.c`, `os_random.c`, `math.cpp`, compiler-rt
   builtins, forced math headers, CORE-MATH C sources and `runtime/debug/crux.natvis`. This bounded
   overestimate can invalidate an unused header. It works before Ninja has observed the first include.
3. Include `CMakeLists.txt`, `scripts/build_id.cmake`, `scripts/find_libclang.cmake`,
   `scripts/link_command.cmake`, `scripts/embed_runtime.cmake` and `scripts/embed_text.cmake`.
   Represent generated `config.hpp` and the ASan options header by their configured text. Represent
   `runtime_objects.inc`, `natvis.inc` and intermediate objects and archives by their sources, generators,
   tool identities and flags. Exclude `build_id.hpp`, the two identity control files and the linked
   binaries from the source hash. The control files are dependencies of the hash command. Never add a
   dependency from the hash command to either consuming target.
4. Version the context as `crux-build-id-2`. Record platform, architecture, runtime triple and variants,
   active configuration, C and C++ compiler paths, IDs and versions, pinned clang version, linker and
   archiver selection, configured include and link search paths, sanitizer and fuzz settings. Include
   global and per-configuration C, C++ and link flags, target options and definitions, and per-source
   overrides such as BLAKE3 ISA flags. Preserve the order of options and include paths. Frame variable
   fields by length. Keep the configured paths already embedded in the tools. Moving the configured
   std root can change the ID even though editing files under it cannot.
5. Deduplicate and sort normalized source-relative paths. Feed the same paths to the input manifest
   and custom command dependencies. Keep the build-time hashing and write-if-changed behavior of
   `scripts/build_id.cmake`. Hash each path and file digest with the versioned context. Reject missing
   files or unrepresentable paths. Changes of list membership must regenerate the list and rerun the
   hash. Never rely on a previous Ninja dependency log to compute the ID.

Leave std source bytes to unit digests and snapshot freshness checks. The formatter consumes std
separately. User packages, staged vendor libraries and project link inputs retain their own keys.
Preserve runtime checks for dynamically selected LLVM and linker inputs. L1.4 depfile support for
user builds is independent.

## Enforce the boundary

- In `src/project_main.cpp`, `is_sibling_compiler` checks only a path. After upgrading just `cruxc`,
  the old driver could contact its old resident worker with their shared ID. Before either
  `noop_in_process` or direct daemon IPC, verify the ID **of the selected executable** against the
  driver's compiled ID. Require a verified sibling for both paths and direct daemon management.
  Neither matching size and timestamp nor a sidecar proves that the binary still matches.
- Emit the same ID in a retained, read-only section of `cruxc` via `src/main.cpp` and the platform
  link rules. Read it without spawning the compiler or loading LLVM. Use a versioned record and a
  bounded PE or ELF section lookup on the resolved file. Check offsets, lengths and counts against
  file size and fixed limits. Require exactly one well-formed record. Recheck file identity before
  reuse and repeat verification if the selected file changes. Never cache a verdict by path, size
  and timestamp alone.
- For a different ID, unsupported format, missing or invalid record, or unstable file, bypass both
  project shortcuts. Invoke the selected compiler directly with `--no-daemon`, leaving its own no-op
  check enabled and omitting `CRUX_INTERNAL_NOOP_CHECKED`. For matched pairs, pass the verified ID
  into the versioned `NoopToolchain` context in `src/noop.hpp` and `src/noop.cpp`. The compiler uses
  its own compiled ID for this context. Keep path, size and modification time checks as well.
- In `src/daemon.cpp`, the default endpoint key includes the ID. An explicit `CLYNX_DAEMON_SOCKET`
  overrides that address. `DaemonCompileReq` in `src/daemon.hpp` currently carries no ID. Bump the
  protocol version and include the expected ID in the compile request from `daemon_try_compile`.
  Validate its 64 lowercase hex bytes before allocating storage for the field. In both listener paths, compare
  against the worker's ID before queueing, applying the environment or touching caches. Reject a
  mismatch as a failed RPC so the caller can use its existing direct compiler fallback. No extra
  status round trip. Keep frame limits and existing peer checks. Authentication remains independent
  of the build ID.

## Delivery and acceptance

1. Land the input collector, versioned hash and Ninja test together. Demonstrate the omissions on
   the old tree first. Extend `tests/build_id_test.cmake` with context changes, membership changes,
   ordering and identical-content rewrites. Build each tool alone from a clean directory, then both
   in parallel. Verify one ID, no dependency cycle and no rebuild after a no-op.
2. Exercise real edits in a disposable checkout. Independently change an LSP source, a nested include,
   a vendored header, a runtime input and a C flag. Each must change the ID. Restore each input and
   recover the original ID. Change a std comment and require the same ID. Change a used std function
   and verify a fresh program result with the same compiler ID.
3. Land no-op and daemon checks with tests in `tests/hash.cpp`, `tests/test_compiler.py` and
   `tests/test_project.py`. Cover equal metadata with unequal IDs, normal endpoint separation,
   a forced shared endpoint, malformed and old-version requests, matching worker reuse and a clean
   fallback with zero requests executed by the wrong worker. Update synthetic worker IDs in fixtures.
   Warm the no-op cache and resident worker with driver A and compiler A. Replace only the selected
   compiler with B at the same path, preserving size and modification time. Run driver A on unchanged
   inputs, then after an edit. Assert no driver no-op hit, no request executed by worker A and results
   matching a clean B build in both cases. Repeat with an explicit shared socket. A matched pair must
   still take a warm no-op without spawning a compiler. Test truncated, duplicate and out-of-bounds
   identity records. Review both binary and wire readers for bounds and rejection before side effects.
4. Warm caches with build A, repeat with changed build B in the same cache root and compare against
   a clean B build. Check diagnostics, executable behavior, summary and object misses on the change,
   then hits on an unchanged repeat. Run `--verify-incremental` and the existing no-op and daemon
   tests. Record clean, one-source edit and unchanged build times on a quiet host. Document any
   conservative invalidation and measured cost with the implementation.

## Implementation notes for the input collector

`scripts/compiler_identity.cmake` walks the linked targets before attaching the generated header
to either executable. Runtime commands share their inputs with the collector. The generator rejects
unsupported expressions in source and link dependencies. It records ordered settings, then passes
the two configured headers to the hash script as direct dependencies. Multi-configuration builds
use separate context files and headers. The tidy and quality targets prepare headers for every
configuration in the compilation database. Running `scripts/check_cpp.py` directly generates
any missing headers. A new or removed header under one of the listed roots
reconfigures the build. Editing an unused header, a vendor pin or a build rule can invalidate
both tools. The configured include paths also distinguish build directories.

Run `ctest --test-dir <build> -R '^build-id' --output-on-failure` after building both tools with
Ninja. On CMake before 3.29 the audit also reads Clang's original runtime depfiles because the
Ninja dependency log omits those custom commands. The audit checks configure-time producers
separately because Ninja can omit their paths from the input query.

On Windows x64 Release, the new manifest covered the observed inputs for 198 reachable objects
and included 543 files. Clean builds of each tool alone and the pair succeeded. Repeating each
build did no work. Both executables contained the same ID. The hash and graph tests also passed
on Linux x64 Debug with CMake 3.28.3. Independent edits to an LSP source, a nested include,
a BLAKE3 header, a runtime source and the C flags each changed the ID. Restoring each input
recovered the original ID. Adding and removing a previously unseen header had the same effect.
Changing the C++ visibility preset from default to hidden on Linux also changed the ID, and
restoring the preset recovered the original ID.
Editing a std comment left the ID unchanged. With the same compiler and cache, changing the
body of `i32.max` changed a probe's exit code from 17 to 13 and restoring it returned 17.
One Windows run with concurrent work took 116 seconds for a clean pair at five jobs, 7.9 seconds
for the LSP edit at four jobs and 0.12 seconds unchanged. Remeasure on a quiet host at final
acceptance.
