# Vendored C library pipeline (R6a, lane C)

ROADMAP "Vendored C library pipeline". Rules it serves: `std-standards.md` "Wrapper rules" (prebuilt +
renamed, embeddable, C over C++, supply chain, build speed). Pattern: R1d.2 compiler-rt (`third_party/
compiler-rt/MANIFEST` sha256 + source pin, `compiler-rt-vendor` ctest, clang + `llvm-ar rcsD` archive).

## Problem

Wrapped std engines (TLS/crypto AWS-LC, HTTP libcurl + nghttp2, DNS c-ares, llhttp, zlib-ng, zstd) are C.
Needs: (1) users never compile C, never need a C toolchain; (2) a host program (C/C++/Rust) that links its
own OpenSSL / curl / zlib plus two Crux libraries links without duplicate or crossed symbols; (3) exact,
checkable pins per library (version, source hash, license); (4) no C++ runtime or exceptions in std;
(5) built once per toolchain, never on user edits (P1 build speed).

## Approach

- **Pin:** `third_party/vendor/<lib>/MANIFEST`: upstream URL, release tag, tarball sha256, license id,
  prefix, recipe hash. Large sources are fetched into a content-addressed cache, not committed (D-C3).
- **Recipe:** `third_party/vendor/<lib>/recipe.toml`: source list or upstream CMake options, defines,
  C-only flag set; built with the toolchain's own clang (`CRUX_CLANG`) + `llvm-ar rcsD`, `--target=<triple>`,
  `-ffile-prefix-map`, `-ffunction-sections -fdata-sections`, deterministic (sorted inputs, no timestamps).
- **Rename (two-pass, ELF + COFF alike, D-C4):** pass 1 builds, `llvm-nm --defined-only --extern-only`
  lists global symbols; a generated `crux_<lib>_prefix.h` (`#define sym crux_<tag>_sym`) is force-included
  (`-include`) in pass 2, so definitions and references rename together, independent of object format.
  AWS-LC uses its native `BORINGSSL_PREFIX` build (same two-pass scheme upstream, covers its asm). Asm a
  header cannot reach (zstd x86_64 `.S`) -> `llvm-objcopy --redefine-syms` on that object, or the C path.
  Prefix tag carries the pin (`crux_awslc_1_45_`, D-C5): two Crux toolchains in one host never cross.
- **Check:** `scripts/vendor_c.py --check-symbols <archive>`: every defined global is prefixed; no
  C++ (`__cxa_*`, `__gxx_personality*`, `??_7`, `_CxxThrowException`, `.eh_frame` from C++ TUs) and no
  undefined reference outside an allow-list (libc / kernel32 / ws2_32 / bcrypt / crypt32 names).
- **Ship:** `<prefix>/lib/crux/<triple>/vendor/<lib>-<ver>.a` + `<lib>.notice`; cruxc adds an archive to
  the final link only when a linked std module declares it (`links = ["awslc"]` in module metadata). A Crux
  static library never bundles vendor archives; the final link (cruxc or a host via the emitted link
  manifest) adds each once (D-C6; same rule as ROADMAP "Embeddable libraries" "one std copy at final link"; its design doc is planned). Prebuilt in CI per target, dev builds cache by MANIFEST + recipe + clang
  version (D-C7). Binaries linking a vendored lib get `THIRD_PARTY_NOTICES.txt` beside them (D-C8).

## Libraries (licenses recorded per MANIFEST; notices installed under `share/licenses/crux/<lib>`)

| Lib | License | Rename | Notes |
|---|---|---|---|
| AWS-LC (libcrypto + libssl) | Apache-2.0 AND ISC (+ OpenSSL/SSLeay text in LICENSE) | native `BORINGSSL_PREFIX` | Landed (experimental): FIPS-off, `BORINGSSL_NO_STATIC_INITIALIZER`; Windows/Linux prebuilt + `--check-symbols` |
| libcurl | curl (MIT-style) | own two-pass | Planned: OpenSSL backend against prefixed AWS-LC headers; HTTP/2 via nghttp2 |
| nghttp2 | MIT | own | Planned: lib only, no apps / C++ asio |
| c-ares | MIT | own | Planned: DNS for curl + std net |
| llhttp | MIT | own | Planned: generated C, small: may be committed (D-C3) |
| zlib-ng | Zlib | own (`ZLIB_COMPAT` off, `zng_` API) | Planned: still prefixed: hosts may link zlib-ng too |
| lz4 | BSD-2-Clause | own (`crux_lz4_*`) | Landed (experimental, 1.10.0) in `std::compress::lz4` |
| zstd | BSD-3-Clause (dual GPLv2, BSD chosen) | own; asm via objcopy or `ZSTD_DISABLE_ASM` | Landed (experimental, 1.5.7) in `std::compress::zstd`, `extract_paths` (`LICENSE`, `lib`) |
| libargon2 | CC0-1.0 OR Apache-2.0 | own (`crux_argon2_*`) | Landed (experimental, 20190702) in `std::crypto::kdf` / `password` |
| ngtcp2 | MIT | own (`crux_ngtcp2_*`) | Landed (experimental, 1.26.0) in `std::net::quic` over AWS-LC; `nghttp3` planned for HTTP/3 |

Choice per library still confirmed in its std module design doc (std-standards: A/B size, build time).

## File map

- `third_party/vendor/<lib>/{MANIFEST,recipe.toml,LICENSE*}`: pins + build recipe + license texts.
- `scripts/vendor_c.py`: `fetch` (cache, sha256 verify, offline after first fetch), `build <lib>
  --target <triple>`, `--check-symbols`, `--check` (MANIFEST vs cache, like `vendor_llvm_headers.py`).
- `CMakeLists.txt`: `vendor-<lib>` ctests (fast: MANIFEST check; slow: build + symbol check), install rules.
- `tests/vendor/`: clash gate (host C program + own unprefixed copies + two Crux libs), recipes' smoke C.
- Link integration (step 6): `src/codegen/link.*` + module metadata -> lane A/B or lead (not lane C files).

## Steps

1. **Pipeline + zlib-ng, host triple.** MANIFEST, recipe, `vendor_c.py fetch/build/--check`, archive in
   the build dir. Check: ctest `vendor-zlib-ng` builds the archive from a cold cache and offline from a warm
   one; sha256 mismatch refused; a C smoke links the archive and round-trips deflate/inflate.
2. **Rename + symbol check.** Two-pass prefix header; `--check-symbols` (prefix, no C++, allow-listed
   undefined). Check: zlib-ng archive passes; a planted unprefixed / C++ object fails (one RED test), on
   Windows COFF and Linux ELF (G4).
3. **Clash gate.** `tests/vendor/clash`: host C program links its own unprefixed zlib-ng copy + two
   separately compiled Crux units that each call the vendored one (IR-level like D-C2 until `export C`, M3).
   Check: links with no duplicate symbol, each caller reaches its own copy (marker values), O0 + O2.
4. **AWS-LC.** Native prefix build, libcrypto + libssl (C, libssl C++ per D-C24); slices 1-2 shipped no
   asm (OPENSSL_NO_ASM), slice 3b: Windows asm through NASM + Linux `.S`, asm default (D-C25; slice 3a =
   review carry). Check:
   `--check-symbols` clean; host-linked OpenSSL-named stub + prefixed AWS-LC coexist (clash gate case);
   AWS-LC `crypto_test` / `ssl_test` pass in CI (C++ tests, not shipped); size + build time recorded.
5. **curl + nghttp2 + c-ares.** Own rename; curl built against prefixed AWS-LC headers. Check: symbol check
   for all three; curl unit tests (offline subset) pass; clash gate with a host defining `curl_easy_init`.
   Done on Windows (`c-vendor-5`, D-C26-D-C30): symbol check + clash + offline smokes; upstream suites
   and Linux c-ares / curl configs, TLS / HTTP/2-over-socket smoke = debt (Notes `- Step 5`).
6. **Toolchain shipping + link.** Install layout, `links = [...]` metadata, cruxc adds archives only when
   used, notices file. Check: link-line test (used -> archive once; unused -> absent), install tree test,
   notices beside output. Needs `src/codegen/link.*` owner.
   Slice 1 done (`c-vendor-6`, D-C32): layout + `stage` + install rule, link.cpp
   `vendor_link_inputs` / `write_third_party_notices` (fake-root ctest `vendor-link`, `vendor-install`).
   Slice 2 done (`c-vendor-6b`, D-C33-D-C35): cruxc wiring at the `src/main.cpp` link site +
   `module_vendor_links` (`src/modules.cpp`), `<out>.THIRD_PARTY_NOTICES.txt`, non-vendored line
   unchanged (ctest `vendor-cruxc-link`, fixture module). Open: first std module binding vendored C
   (needs extern C, M3) -> table entry + a run check on a vendored result (crc32).
6c. **Dead code out (pay for what you use).** Hello world = `main` + minimal runtime, no vendored C,
   no unused std; a used vendored lib contributes only the functions reached. Check: ctest
   `link-size` (hello world symbols pinned via the linker map, size <= C twin on the same captured
   line, unused vendored fn absent, release + debug), H1 debug-info tests, perf-gate counters.
   Slice 1 done (`c-vendor-6c`, D-C39): measured, flags pinned, size gate (Notes `- 6c slice 1`).
   Slice 2: Crux codegen function / data sections (COFF COMDAT + ELF `.text.<fn>`), internal linkage
   for non-exported fns, `.llvm_addrsig` (so `--icf=safe` can fold Crux code), reachable-only std
   emission (compile time too), then a multi-function size case (unused Crux fn absent).
   Slice 2 done (`c-vendor-6d`, D-C40): function sections, multi-std size case (Notes `- 6c slice 2`).
   Still open (D-C40 deferred): data sections, `.llvm_addrsig`, reachable-only std emission.
7. **Targets + reproducibility.** x86_64 windows-msvc + linux-gnu (aarch64 when the target lands); every
   archive built twice -> byte-identical. Check: hash compare ctest, G4 leg.
   Done (`c-vendor-7`, D-C41): ctest `vendor-repro` (zlib-ng archives + cruxc exes) + `vendor-repro-net`
   (slow: aws-lc asm, nghttp2; + c-ares, curl on Windows), Notes `- step 7`.
   Open: c-ares / curl Linux legs (no Linux config yet), Windows debug across paths, aarch64.
8. **Supply chain.** `vendor_c.py update <lib> <tag>` (rewrites MANIFEST, regenerates prefix list),
   CVE / update policy section in `std-standards.md`, upstream suites in CI. Check: update dry run on
   zlib-ng changes only MANIFEST + prefix list.

## Verification plan

Per step: its check above (targeted ctests) + `gates.ps1 -Gates G1,G2`; steps 2, 3, 7 also G4 (ELF).
Security review (std code linked into every user binary, untrusted-network engines): pin + hash verify,
fetch never executes downloaded scripts outside the recipe (no upstream configure scripts run unpinned),
symbol check as a hard gate. Phase end: clash gate + all vendor ctests green on Windows + Linux.

## Calls

- D-C3: large sources = pinned release tarball + sha256 in MANIFEST, fetched into a cache, not committed;
  libraries < ~1 MB source (llhttp) may be committed like compiler-rt. Alt: git submodules, or commit all.
- D-C4: rename by force-included prefix header, two-pass from `llvm-nm`; objcopy only for asm a header
  cannot reach. Alt: `llvm-objcopy --redefine-syms` on every object (format-specific edge cases, COFF
  section-symbol quirks), or `-fvisibility` (does nothing for static archives).
- D-C5: prefix `crux_<lib>_<major>_<minor>_` (pin in the tag). Alt: plain `crux_<lib>_` (two toolchains in
  one host could cross versions silently).
- D-C6: Crux static libraries never bundle vendor archives; the final link adds each once from a link
  manifest. Alt: bundle per library (duplicates when two Crux libs link the same engine).
- D-C7: prebuilt archives built by CI and shipped with the toolchain; dev builds build once into a cache
  keyed by MANIFEST + recipe + clang version. Alt: build on first use on the user machine (breaks rule 1).
- D-C8: `THIRD_PARTY_NOTICES.txt` written beside any output linking a vendored lib. Alt: docs-only notice.
- D-C9: AWS-LC Windows asm via NASM, a CI-only pipeline tool (users never need it). Alt:
  `OPENSSL_NO_ASM` on Windows (large AES-GCM / SHA perf loss, misses std perf parity).
- D-C10: zlib-ng step 1 builds the portable C path only (`arch/generic`, `DISABLE_RUNTIME_CPU_DETECTION`,
  no gzFile API, native `zng_` API); recipe = explicit source list, upstream CMake / configure never run.
  SIMD (x86 SSE2/AVX2 + runtime dispatch) comes back as a recipe slice once the A/B (std-standards perf
  parity) is measured. Alt: run upstream CMake (executes upstream build logic, non-hermetic).
- D-C11: cache = `--cache`, else `$CRUX_VENDOR_CACHE`, else `~/.cache/crux/vendor`, content-addressed
  `sha256/<hex>.tar.gz`; build output = caller's `--out` (ctest: the build dir). Alt: cache in the repo.
- D-C12: MANIFEST = flat `key = value` text (name, version, https url, sha256, max_bytes, archive_root,
  license, license_file, license_sha256); upstream license text committed beside it and re-checked against
  the tarball's copy at build. Alt: TOML MANIFEST (one more parser at the trust boundary for no gain).
- D-C13: prefix tag spells `-` in the library name as `_` (`zlib-ng` 2.2.4 -> `crux_zlib_ng_2_2_`). Alt:
  drop the separator (`crux_zlibng_2_2_`, can collide: `zlib-ng` vs a future `zlibng`).
- D-C14: installed public headers start with `#include "crux_<lib>_prefix.h"`, so callers (smoke, std
  wrappers) reach the renamed symbols through the stock API names. Alt: callers force-include it too.
- D-C15: MSVC COMDAT constants (`??_C@_` string literals, `__real@` / `__xmm@` FP / vector constants)
  stay unprefixed: `selectany` + named by content, so copies always fold to identical bytes. Alt: rename
  them by objcopy (COFF-only edge case, no gain).

- D-C16: clash gate marker = host's own copy patched (`zlibng_version` -> `"host-copy"`), Crux calls
  made by IR rewrite (stub -> `declare` of the prefixed name; the C `const char*` result read as a
  Crux `u64`, x86_64 only) until `extern C` / `export C` (M3). Alt: compare function addresses only
  (proves link identity, not which copy runs), or wait for M3.
- D-C17: installed prefix header = defined globals named as an identifier in a public header; the
  internal all-globals header is build-only. Alt: hand-listed API per recipe (drifts on update), or
  rename callers too (breaks a caller's own same-named globals: the step 2 bug).
- D-C18: AWS-LC step 4 builds `OPENSSL_NO_ASM` on Windows and Linux. The tarball ships pre-generated
  perlasm (`generated-src/<os>-<arch>/`, 199 `.S` / `.asm`, no Perl needed); Windows `.asm` needs
  NASM (since installed per-user at `%LOCALAPPDATA%\bin\NASM\nasm.exe`, on PATH; no system-wide
  install), and Linux `.S` (clang assembles them) plus
  s2n-bignum asm go in the same asm slice with the perf A/B vs no-asm (std-standards), so both targets
  keep one recipe shape until then; D-C9 stays the target. Alt: Linux-only asm now, or install NASM.
- D-C19: `DISABLE_CPU_JITTER_ENTROPY`: OS entropy only (BCrypt / ProcessPrng, getentropy); the
  jitterentropy library (BSD-3-Clause OR GPL-2.0, timing-based second source) is not vendored. Alt:
  vendor it (non-FIPS builds do not require it; one more license and code base).
- D-C20: AWS-LC renames natively: pass 2 defines `BORINGSSL_PREFIX=crux_aws_lc_<maj>_<min>` and our
  generated `include/openssl/boringssl_prefix_symbols.h` (upstream `make_prefix_headers.go` C format,
  written in Python, no Go); installed headers keep upstream's empty copy and rename through
  `crux_aws_lc_prefix.h` like every other library (D-C14, D-C17). Alt: force-include the generic
  internal header (works too; diverges from upstream's prefix path, which covers its asm later).
- D-C21: UCRT stdio inline functions (`snprintf`, `fprintf`, `__local_stdio_printf_options` ...)
  that clang emits as COMDAT definitions are exempt from rename + check, like D-C15 constants
  (renaming trips the SDK's `#define snprintf` guard; every copy is the SDK body). Alt: per-object
  objcopy localize (COFF-only, no gain).
- D-C22: weak undefined globals of pass 1 (AWS-LC `OPENSSL_memory_*` allocator hooks, `sdallocx`)
  rename with the library: a host defining the plain name never captures the vendored copy's
  allocator; as a cost the vendored AWS-LC never uses a host's jemalloc `sdallocx` (falls back to
  `free`). Alt: leave them plain (host capture = a cross-copy allocator mix).
- D-C23: AWS-LC 5.12.0 pinned (2026-10-23 release, 4 weeks old at pin), archive name `aws-lc-5.12.0.a`
  holds libcrypto only; libssl gets its own archive in slice 2. Alt: newest 5.15.0 (5 days old).
- D-C24: libssl (C++ upstream) ships as `aws-lc-ssl-<ver>.a`, compiled `-fno-exceptions -fno-rtti` in
  upstream's no-C++-runtime mode (no `BORINGSSL_ALLOW_CXX_RUNTIME`), MSVC STL
  `_USE_STD_VECTOR_ALGORITHMS=0`. The C++-symbol check relaxes for that archive only: defined C++ names
  must be inside `bssl::crux_aws_lc_<maj>_<min>` (BORINGSSL_PREFIX inline namespace), or global-scope
  names whose outer identifier pass 2 renames by macro like a C global (`struct ssl_st` ctor / dtor,
  `lh_*_call_*` inline helpers, two global-namespace upstream functions), or listed `std::` header-only
  instantiations (COMDAT) and the clang MSVC-ABI deleting-dtor helpers (`__global_delete`, no
  `operator delete` reference); every undefined C++ name (operator new / delete, `__cxa_*`, `std::`
  runtime) still fails. Result: zero C++ runtime references on COFF and ELF; a plain C driver links it.
  Alt: keep libssl out (TLS through another engine), or allow the C++ runtime. User review.
  Slice 3a: the namespace match is anchored (Itanium encoding must open with the nested name
  `N4bssl16crux..`, special / thunk / guard / local forms allowed; MSVC: `@crux_..@bssl@@` and not a
  global-scope `?name@@` form, since template args carry `@@` too), so a free function taking a bssl
  parameter fails. COFF linker directives: MSVC STL headers stamp each libssl object
  `/DEFAULTLIB:libcpmt.lib` + `/FAILIFMISMATCH` `RuntimeLibrary=MT_StaticRelease` /
  `_ITERATOR_DEBUG_LEVEL=0` / `_MSC_VER=1900` / `annotate_*=0` (a `/MD`, debug or ASan host would fail
  LNK2038). Neither `-fms-omit-default-lib` nor `_HAS_EXCEPTIONS=0` removes them (header pragmas; only
  `_CRTBLD` does, too broad), so the build rewrites `.drectve` after each C++ compile (`llvm-objcopy`):
  STL pins dropped, CRT-neutral UCRT ones kept (`_CRT_STDIO_ISO_WIDE_SPECIFIERS=0`,
  `/alternatename:_Avx2WmemEnabled..`, `/INCLUDE:` kept), anything else refused; `check_symbols`
  refuses every other directive on any archive, `/INCLUDE:<sym>` only when `<sym>` is `_tls_used` or
  defined by the archive (libcrypto thread_win.c TLS callback, clang `__empty_global_delete`); a
  readobj failure or unparsable output refuses (fail closed). Alt: `-D_ALLOW_*_MISMATCH` + keep
  `/DEFAULTLIB:libcpmt` (host pulls the static C++ lib), or drop STL headers from libssl (patch
  upstream).
  Slice 3b: the `std::` exemption is an exact allow-list (`std_header_only`), taken from nm on the real
  archives: MSVC STL `std::atomic<int>` ctor, `_Atomic_integral<int,4>::fetch_add`,
  `_Atomic_storage<int,4>::load` (refcounts); libstdc++ `std::unique_ptr<bssl::T,
  bssl::internal::Deleter>` reset / dtor / move-assign (MSVC's copies match the namespace substring).
  Why stripping the RuntimeLibrary / `_ITERATOR_DEBUG_LEVEL` pins is sound: those pins guard STL
  objects whose layout or code changes with the CRT flavor / debug level (containers, iterators,
  runtime calls); the allowed instantiations are an `int` atomic and a pointer holder whose layout is
  the same in every flavor, and every other `std::` definition now fails the build, so a future STL
  use that would make the pins matter is refused instead of silently mislinked.
- D-C25: AWS-LC builds with asm by default on x86_64 Windows + Linux: upstream's pre-generated perlasm
  from the tarball (no Perl / Go), NASM `-fwin64` on Windows (`shutil.which`, `CRUX_NASM`, per-user
  fallback; never installed by us), clang for Linux `.S` + s2n-bignum + hrss + mlkem / mldsa native
  asm (upstream's lists). `--no-asm` / `CRUX_VENDOR_ASM=0` keeps the OPENSSL_NO_ASM build (targets
  without an asm list get it automatically). Measured (paired interleaved, process CPU time, host
  lease, A/A noise <= 3.6%; asm / no-asm ns per op): SHA-256 16 KiB 0.18 / 0.18 (Win / Linux),
  AES-128-GCM seal 16 KiB 0.031 / 0.030, X25519 1.00 / 0.46 (no s2n-bignum on Windows, upstream
  same), ECDSA P-256 verify 0.40 / 0.44. Alt: no-asm default (portable C, 2-33x slower).
  User review.
- D-C26: pins nghttp2 1.66.0 + c-ares 1.34.5 (upstream release tarballs, both MIT); curl feature trim
  (slice 2) = HTTP + HTTPS only: no FTP / FTPS, LDAP, SMB, TELNET, DICT, GOPHER, RTSP, MQTT, TFTP,
  POP3 / IMAP / SMTP, FILE, SCP / SFTP, WebSocket later -> smaller attack surface. Alt: curl's default
  protocol set. User review.
- D-C27: nghttp2 on Windows compiles with `ssize_t=__int64` (upstream config.h defines it from a
  type-size check; win64 `SSIZE_T` width); consumers build with `NGHTTP2_STATICLIB` +
  `NGHTTP2_NO_SSIZE_T` (only the `nghttp2_ssize` API, no ssize_t in the ABI), c-ares consumers with
  `CARES_STATICLIB` (step 6 link metadata carries these defines). Alt: patch the installed headers.
- D-C28: COFF `/DEFAULTLIB:ws2_32 | advapi32 | iphlpapi | bcrypt` directives (c-ares `ares.h`
  `#pragma comment(lib)`; bcrypt from curl) pass the directive check: OS import libraries,
  CRT-neutral; any other `/DEFAULTLIB` still refused. c-ares' recipe `allowed_undefined` lists the
  Win32 / IP Helper / registry / IOCP names it calls (`SystemFunction036` = RtlGenRandom; `rand` /
  `srand` only on c-ares' last-resort RNG path; per library since D-C31's carry, was global).
  Alt: strip the pragmas, final link names the libs. User review.
- D-C29: installed prefix header also renames globals matched by recipe `public_symbol_patterns`
  (AWS-LC: `^[A-Z]`, `^(d2i|i2d)_`): macro-declared API (`DECLARE_PEM_rw`, ASN1 families) never
  appears whole in a header, so D-C17 missed it (curl's `PEM_read_bio_X509` failed to link).
  Lowercase internals still keep caller names. Alt: rename every global (upstream's
  boringssl_prefix_symbols.h does). User review.
- D-C30: curl 8.14.1 pinned; no zlib-ng content-encoding yet (zlib-ng is built `zng_` native,
  curl wants the zlib API: needs ZLIB_COMPAT or a shim) and no HTTP/2 smoke over a socket (no h2
  server without nghttp2 apps; nghttp2's own in-process client -> server round trip covers the
  engine, curl's HTTP/2 wiring checked by `CURL_VERSION_HTTP2`). curl library build defines
  `CURL_DISABLE_TYPECHECK` + `CURL_ALLOW_OLD_MULTI_SOCKET` and drops five `#undef curl_*` lines
  (generate) so the rename survives; callers define `CURL_STATICLIB` + `CURL_DISABLE_TYPECHECK`
  (else typecheck-gcc.h macros call the plain names). Recipe `deps` = vendored libs built first into
  sibling dirs; their prefixes are allowed undefined in the symbol check. User review.
- D-C31: curl's CA default on Windows = the system root store: the library build sets
  `native_ca_store` on in `Curl_ssl_easy_config_init` (recipe generate on `lib/vtls/vtls.c`, under
  `USE_WIN32_CRYPTO`, i.e. `CURLSSLOPT_NATIVE_CA` through the OpenSSL backend on AWS-LC).
  Verification stays on (curl default); `CURLOPT_CAINFO` adds to the store; a caller setting
  `CURLOPT_SSL_OPTIONS` without `CURLSSLOPT_NATIVE_CA` drops it. Linux: no build-time bundle, AWS-LC
  default paths -> callers pass `CURLOPT_CAINFO` (debt). Checked offline: test CA + server cert
  (openssl CLI), local Python `ssl` server, CAINFO -> 200, no CAINFO -> CURLE_PEER_FAILED_VERIFICATION.
  Alt: no default store (every caller passes CAINFO). User review.
- D-C32: toolchain layout = `<prefix>/lib/crux/vendor/<lib>/` with the archives, `ARCHIVES` (link
  order), `DEPS` (vendored libs it calls) and `NOTICE.txt`, written by `vendor_c.py stage` (no
  `<triple>` level until step 7 adds targets; doc Approach said `<triple>/vendor/<lib>-<ver>.a`).
  `link.cpp` `vendor_link_inputs` = DFS closure, every lib before its deps, each archive once;
  `write_third_party_notices` writes `THIRD_PARTY_NOTICES.txt` beside the output only when a
  vendored lib links. Alt: one flat dir + a single JSON index. User review.
- D-C33: curl is built with `CURL_DISABLE_PROXY`: D-C31's default store covered `set.ssl` only, so
  an HTTPS proxy would have had no default trust; no stated need for proxies -> smaller surface.
  Alt: patch `set.proxy_ssl.native_ca_store` too and keep proxies. User review.
- D-C34: notices file = `<output file name>.THIRD_PARTY_NOTICES.txt` beside the output (two
  programs in one dir keep their own); a build that links no vendored lib removes it only when
  its first line is cruxc's marker (`Third-party software linked into `). Alt: one merged
  `THIRD_PARTY_NOTICES.txt` per dir. User review.
- D-C35: `links` metadata = compiled-in table in `src/modules.cpp` (`module_vendor_links`, std
  module name -> vendored lib, applied to shipped std units only; empty until a std module binds
  vendored C via extern C, M3), not a source-level `links = [...]` declaration (parser change,
  lane B; revisit with M3). Test-only env: `CRUX_INTERNAL_VENDOR_LINKS` (fixture modules),
  `CRUX_INTERNAL_VENDOR_ROOT` (fake root), `CRUX_INTERNAL_LINK_LINE` (records the link args).
  Archives go after the objects + runtime object, before the int128 archive. Missing / bad lib
  = E9002. User review.
- D-C36 (6b review carry): a cache hit of a build whose used modules link vendored C requires the
  output's notices file (deleted -> relink + rewrite); such builds write no input manifest, since
  it does not vouch for the notices file, so they never take the D42 no-op (CGU-hit path instead).
  Alt: record the notices digest in the input manifest (format change; debt line). User review.
- D-C37 (6b review nit): `CRUX_INTERNAL_VENDOR_LINKS` / `CRUX_INTERNAL_VENDOR_ROOT` join the link
  identity and the no-op context, appended only when set (existing records stay valid). User review.
- D-C38 (6c carry, supersedes D-C36's "no input manifest"): a vendored build's input manifest also
  records each used lib's DEPS / ARCHIVES / NOTICE.txt, every linked archive and the output's
  notices file (path, size, keyed digest, as extra `files` entries: no format change), so an
  unchanged vendored build takes the D42 no-op; any change / deletion -> slow path. Unreadable at
  write time -> no manifest (as before). User review.
- D-C39 (6c slice 1): dead-section GC stays on in every build, debug included (Windows explicit
  `/OPT:REF` beats the `/OPT:NOREF` that `/DEBUG` implies; `/OPT:ICF` now explicit, was lld-link's
  implied default with REF; Linux `--gc-sections` + `--icf=safe` when ld.lld is selected). ICF in
  debug builds may fold identical C functions (traces name one of them); Crux code is never
  folded on ELF (no addrsig) and ICF on COFF was already on. Hello world size gate = C twin
  linked by the same captured line (same CRT, static libcmt), not a tiny-CRT build (no-libc runtime
  = own roadmap item). Alt: `/OPT:NOICF` for `--debug` builds (exact traces, bigger debug exes).
  User review.
- D-C40 (6c slice 2): each defined Crux function gets its own section after the pass pipeline
  (`emit.cpp function_sections`, the C API has no FunctionSections setter): COFF = `nodeduplicate`
  COMDAT keyed by the function (what clang `/Gy` emits), ELF = explicit `.text.<fn>`, Mach-O =
  nothing (LLVM's `.subsections_via_symbols` already lets ld64 `-dead_strip` per function; a
  `.text.<fn>` name is a fatal "segment,section" error there). The scheme follows
  `object_format(triple)` (llvm::Triple's default format; the C API has no getter). Functions
  with a comdat / section keep theirs; private functions stay in `.text` (no COFF symbol).
  Deferred, why (ROADMAP 6c unchecked rows, debt row `vendor | 6c slice 2 (D-C40)`): data
  sections (string literals of dropped fns stay; small, and per-global sections need the same
  post-pass walk over globals -> next slice), `.llvm_addrsig` (no C API setter for
  TargetOptions::EmitAddrsig: Crux code still never ICF-folded on ELF; needs a C++ shim or an
  LLVM C API patch), reachable-only std emission (GC already drops unused std from the exe; only
  compile time is left, which is a P2 frontend item). Alt: emit per-fn
  sections in the sink / lowering text (sink-check visible), or a C++ shim for TargetOptions.
  User review.
- D-C41 (step 7): "reproducible" = two cold builds (fresh out dir / cache root) give the same bytes
  when only the absolute parent directory differs: vendored archive + installed headers + notice,
  and cruxc release / O0 exes + THIRD_PARTY_NOTICES (both OSes), Linux `--debug=full` too. Windows
  `--debug=full` is held to a cold rebuild at the same paths (exe + PDB): the PDB records absolute
  object / staged / natvis paths and /Brepro hashes the PDB into the exe's GUID, so a different
  cache root or output dir changes 20 exe bytes. Out of scope here (verifier note on D507): no
  lld-link option remaps those paths; relative object paths from a fixed cwd or a PDB path rewrite
  would be needed. The ctest covers zlib-ng only (fast, ~2 MB fetch); the other libraries build
  with the same flags (`-ffile-prefix-map`, `llvm-ar rcsD`, `-mno-incremental-linker-compatible`,
  NASM `--reproducible`) but their repro legs are debt (aws-lc ~150 MB fetch, minutes per build).
  Alt: hold Windows debug to the cross-path bar (needs the path rewrite first). User review.

## Notes

- Step 1 (`c-vendor-1`): `scripts/vendor_c.py` (fetch / build / `--check`), `third_party/vendor/zlib-ng/`
  (MANIFEST 2.2.4, recipe.toml, LICENSE.md), ctests `vendor-zlib-ng-check` (fast) + `vendor-zlib-ng`
  (labels vendor;network: cold fetch, warm offline build byte-identical, sha / size / hostile refusals,
  C smoke `tests/vendor/zlib_ng_smoke.c` round trip). COFF determinism needs
  `-mno-incremental-linker-compatible` (else a timestamp lands in every object). Windows builds load
  vcvars64 when `INCLUDE` is unset (same as `scripts/build.ps1`).
- Security (untrusted archive + network): only `fetch` opens a URL (https or file: override for tests);
  download streamed with a `max_bytes` cap, sha256 checked before the file enters the cache (temp file in
  the cache dir, atomic rename, deleted on failure); every `build` re-hashes the cached tarball (poisoned
  cache refused). Extraction is manual, never `extractall`: only regular files + directories; refused =
  absolute / drive-letter / backslash / NUL names, any `..` component, sym / hard links, devices, members
  outside `archive_root/`, > 20000 members, > 512 MB unpacked, names Windows cannot hold (`:`, trailing dot
  / space, CON / NUL / COM1.. in any case or extension), a path both file and directory, two files equal
  after case folding; resolved paths must stay under the
  destination; files written 0644. Nothing from the tarball is executed (no configure, no scripts): only
  clang compiles the recipe's listed `.c` files. Each mitigation has a refusal leg in `vendor-zlib-ng`
  (step 2 added the backslash / NUL / device / cap legs, caps lowered in-process; each shown RED on a
  mutant).
- Step 2 (`c-vendor-2`): `build` = pass 1 (plain) -> `llvm-nm --defined-only --extern-only` ->
  `crux_<lib>_prefix.h` -> pass 2 with `-include` -> `check_symbols` hard gate (zlib-ng: 114 globals ->
  `crux_zlib_ng_2_2_*`; undefined on COFF = memcpy / memmove / memset / strlen / `_aligned_malloc` /
  `_aligned_free`). `--check-symbols <archive> [--prefix P]`: C++ = `_Z*`, MSVC `?` mangling (not
  `??_C@_`), `__cxa_*`, `__gxx_personality*`, `_CxxThrowException`, `__CxxFrameHandler*`; allow-list
  `ALLOWED_UNDEFINED` in `vendor_c.py` (grows per library). Legs: archive passes; planted unprefixed C,
  C++ and non-allow-listed import objects refused. zconf-ng.h gets upstream's HAVE_UNISTD_H rewrite per
  target (recipe `replace_unix` / `replace_windows`; missing replacement text refused). `fetch` maps
  HTTPException (IncompleteRead) / ValueError to a refusal (URLError, RemoteDisconnected are OSError).
  `.eh_frame` from C++ TUs not inspected (debt).
- Step 3 (`c-vendor-3`): step 2 carry first: pass 2 force-includes `src/crux_<lib>_prefix_internal.h`
  (every defined global); installed `crux_<lib>_prefix.h` renames only the defined globals that the
  public headers name as an identifier (zlib-ng internals `deflate_fast`, `insert_string`,
  `static_ltree` stay caller names; `zlib_ng_own_names.c` leg, RED on old = lld duplicate symbol).
  Both passes archive to `<lib>-<ver>.a.tmp`, `os.replace` onto the final path only after
  `check_symbols`; a stale final archive is removed first. Linux legs: `vendor-zlib-ng` + `vendor-clash`
  are plain ctests, so G4 (full Linux ctest) runs them (labels vendor;network); `archive is ELF` leg.
  Clash gate `tests/vendor/test_vendor_clash.py` (ctest `vendor-clash`): host copy = same pin built
  plain from the extracted tree, `zlibng_version` patched to return `host-copy` (marker); two cruxc
  units (`--emit-llvm`, separate cache roots) with stubs rewritten to `declare` the prefixed
  `zlibng_version` / `zng_compressBound` (D-C2 style, D-C16); one clang link of both units + harness +
  vendored + host archives at -O0 and -O2: no duplicate symbol, host sees `host-copy`, each unit the pinned
  version, plain and prefixed `zlibng_version` distinct.
- Step 4 slice 1 (`c-vendor-4`): step 3 nits first (refused rebuild clears `include/` with the archive,
  headers staged in `include.tmp` + one rename; bare `CRUX_CLANG` looked up on PATH via `clang_dir()`;
  clash harness `<stdlib.h>` in the literal). `third_party/vendor/aws-lc/` (MANIFEST 5.12.0, recipe,
  LICENSE). Recipe = 248 C files of upstream `crypto_objects` + `generated-src/err_data.c` (shipped
  pre-generated, no Go / Perl) + non-FIPS module `bcm.c` / `fips_shared_support.c` / `cpucap.c`;
  defines `OPENSSL_NO_ASM BORINGSSL_IMPLEMENTATION S2N_BN_HIDE_SYMBOLS DISABLE_CPU_JITTER_ENTROPY`, Windows
  `_HAS_EXCEPTIONS=0 WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS`, Linux `_XOPEN_SOURCE=700`
  (upstream CMakeLists.txt:1024). Pipeline additions: recipe `include_dirs`, `prefix_mode = "boringssl"`
  (D-C20), `public_root` + globbed `public_headers` (installed `include/openssl/*.h`), parallel compile
  (thread pool, archive order = sorted sources, rebuild byte-identical), `__imp_<name>` allowed when
  `<name>` is, allow-list + Win32 / ws2_32 / pthread / libc names, D-C21, D-C22.
  Numbers (x86_64, 2 passes incl. extracting the 148 MB tarball / 11k members): Windows 31-45 s wall,
  archive 5.07 MB, 3596 globals -> `crux_aws_lc_5_12_*`; Linux (WSL ext4, clang-23) 23 s, 4.80 MB, 3601
  globals (+ weak hooks). ctest `vendor-aws-lc-check` (fast) + `vendor-aws-lc` (vendor;network: build,
  `--check-symbols`, installed headers, C smoke `tests/vendor/aws_lc_smoke.c` = SHA-256 "abc" known
  answer + `RAND_bytes` + AES-128-GCM seal / open / tamper refusal, clash case = host stub defining plain
  `SHA256` / `OpenSSL_version` / `OPENSSL_memory_alloc` (aborts) + prefixed archive, -O0 / -O2, each caller
  its own copy). Win + Linux mirror green.
  Slice 2 open: libssl is C++ upstream (`ssl/*.cc`, 66 files; no exceptions / RTTI, no libstdc++ use),
  so "C only" + the no-C++-symbol check cannot hold for it as written: needs a call (allow `_ZN4bssl`
  mangled defined names inside a `crux_aws_lc_*` C++ namespace prefix while still refusing C++ runtime
  references, or keep libssl out). `crypto_test` / `ssl_test` (C++ + googletest, test-only) not built yet.
- Step 4 slice 2 (`c-vendor-4b`): slice 1 nits first (D-C18 NASM per-user, base.h comment, clash case
  allocates through `OPENSSL_malloc`, `sha_h`). Recipe `[[archive]]` (name, std, cxx_namespace,
  sources): same tree + rename pass, own archive + own `check_symbols` run; `--check-symbols
  aws-lc-ssl-<ver>.a` finds the library + namespace from the name (D-C24). libssl = upstream `ssl` list
  (41 `.cc` + `ssl_decrepit.c`), defined C++ names = `bssl::crux_aws_lc_5_12::*` plus the D-C24 cases;
  undefined = C runtime only (Win `_ftime64`; Linux `opendir` / `readdir` / `closedir` / `stdout`
  joined the allow-list). Bug found + fixed: OpenSSL-compat self-defines in public headers
  (`#define SSL_CTX_set_min_proto_version SSL_CTX_set_min_proto_version`, `EVP_MD_name`) redefined the
  renamed name after its declaration, so a caller called the plain name (C: implicit declaration error,
  slice 1 latent for `EVP_MD_name` & co); installed headers drop self-defines of renamed names.
  Build-only `out/native-prefix/openssl/boringssl_prefix_symbols.h` for upstream tests. ctest
  `vendor-aws-lc` + libssl legs (symbol check, no C++ runtime refs, matcher refuses `??2@` / `_Znwm`, C
  driver TLS 1.3 ClientHello smoke over memory BIOs). ctest `vendor-aws-lc-upstream`
  (`tests/vendor/test_vendor_aws_lc_upstream.py`): source lists parsed from upstream CMakeLists
  (`${CRYPTO_TEST_EXEC}` / `${SSL_TEST_EXEC}`), googletest + test_support from the tarball, Go-generated
  `crypto_test_data.cc` replaced by `tests/vendor/aws_lc_test_data.cc` (reads the files from the tree),
  `-O1`, C++ runtime allowed (test-only). Windows: `crypto_test` 3085 pass / 1 skip (70 s run, 2m13 total),
  `ssl_test` 2607 pass / 49 skip (upstream GTEST_SKIP; 8 s run, 1m08 total). Linux (WSL ext4,
  clang-23): `crypto_test` 3096 pass / 1 skip (80 s run), `ssl_test` 2607 pass / 49 skip; `vendor-aws-lc` 19/19. Numbers: libcrypto 5.07 MB,
  libssl 1.39 MB (293 objects, 4227 C names renamed), both archives 40 s wall (Windows, 2 passes incl.
  extract). Asm (Windows NASM + Linux `.S` + s2n-bignum, nasm `.inc` / asm prefix headers, perf A/B,
  D-C25) = slice 3b (slice 3 split: 3a = slice 2 review carry, 3b = asm).
- Step 4 slice 3a (`c-vendor-4c`, slice 2 review carry): anchored namespace match + COFF `.drectve`
  policy (D-C24 slice 3a text). Directives found in the real pass-1 objects (Windows, libcrypto +
  libssl): 41x `_CRT_STDIO_ISO_WIDE_SPECIFIERS=0` + `_Avx2WmemEnabled` alternatename (UCRT
  headers, C and C++), one libssl object with the STL pins (`libcpmt`, RuntimeLibrary, IDL, `_MSC_VER`,
  `annotate_*`), `/INCLUDE:_tls_used` + TLS callback, `/INCLUDE:?__empty_global_delete..`. ctest
  `vendor-cxx-check` (fast, `tests/vendor/test_vendor_cxx_check.py`): small COFF + ELF archives by
  cross-target `clang -c` (no SDK headers). Asm = slice 3b (not started: time box).
- Step 4 slice 3b (`c-vendor-4d`): slice 3a review carry first (readobj fail closed, Itanium nested
  locals / `_ZGV` / `_ZTC` / `_ZTc`, exact `std::` allow-list `std_header_only` from nm: MSVC 3
  atomic<int> members, libstdc++ unique_ptr<bssl::T, Deleter> reset / dtor / move-assign; D-C24
  rewrapped). Asm (D-C25): recipe `asm_windows_x86_64` (26 `.asm`) / `asm_unix_x86_64` (26 perlasm
  `.S` + 52 s2n-bignum + hrss + mlkem / mldsa globs) + `noasm_defines`; `.asm` -> NASM `-fwin64
  --reproducible -I include/`, `.S` -> clang `-x assembler-with-cpp`; pass 2 also writes
  `boringssl_prefix_symbols_asm.h` (ELF, `BORINGSSL_ADD_PREFIX`) + `_nasm.inc` (`%xdefine sym
  crux_..sym`), restored to upstream's empty ones afterwards. New undefined: `RtlVirtualUnwind`
  (win64 SEH handlers), `__stdio_common_vsscanf` / `__isoc23_sscanf` (cpucap). Results: Windows
  319 objects / 4384 names, `crypto_test` 3128 pass / 1 skip (+43 ABI tests vs no-asm), `ssl_test`
  2607 / 49 skip; Linux 410 objects / 4490 names, `crypto_test` 3140 / 1, `ssl_test` 2607 / 49;
  `vendor-aws-lc` + `vendor-cxx-check` green both (Linux by hand in the WSL ext4 mirror, also re-run
  no-asm against the new matcher: crypto 3096 / ssl 2607). A/B: `tests/vendor/aws_lc_bench.py`
  (numbers in D-C25; Windows `GetProcessTimes` ticks 15.6 ms, so scale 10).
- Step 5 (`c-vendor-5`, Windows x86_64): lane C nits first (debt dup line, LSP literal hover cut
  before an escape, fmt range comment; slice-range fixture -> debt, slice ranges do not parse).
  `third_party/vendor/{nghttp2,c-ares,curl}/` (MANIFEST + recipe + license). nghttp2 1.66.0: lib/
  only, 26 objects, 418 names -> `crux_nghttp2_1_66_*`, 0.46 MB, ~13 s (2 passes incl. extract).
  c-ares 1.34.5: 91 objects, 526 names -> `crux_c_ares_1_34_*`, 0.65 MB, ~14 s; Windows uses the
  shipped config-win32.h. curl 8.14.1: 175 objects (vquic / protocol files compile empty), 918
  names -> `crux_curl_8_14_*`, 1.85 MB, ~17 s after its deps (AWS-LC ~50 s). Pipeline: recipe
  `deps` (sibling dirs, `-I` their installed headers, their prefixes allowed undefined), recipe
  `public_symbol_patterns` (D-C29), `[[generate]]` input = output patches a source in place,
  allow-list + D-C28. ctests `vendor-{nghttp2,c-ares,curl}-check` (fast) + `vendor-{lib}`
  (`tests/vendor/test_vendor_net.py`: symbol check, prefix header, C-only, smoke, clash -O0 / -O2
  with host stubs `nghttp2_session_client_new` / `ares_init` / `curl_easy_init`). Upstream suites not
  run: curl `runtests.pl` needs the curl tool + libtest + its test servers (Git's perl exists, the
  rest is not vendored), c-ares tests = C++ gtest, nghttp2 tests = munit: debt lines. Linux: only
  nghttp2 ctest (c-ares / curl need ares_config.h / curl_config.h; debt).
- Step 5 carry + step 6 slice 1 (`c-vendor-6`): base `ALLOWED_UNDEFINED` = libc / CRT / kernel32 /
  ws2_32 (zlib-ng, AWS-LC, nghttp2 need nothing more); c-ares 58 + curl 71 names in recipe
  `allowed_undefined`, measured with llvm-nm on Windows builds. curl CA default (D-C31) via recipe
  generate on `lib/vtls/vtls.c`; `vendor-curl` TLS leg makes test certs with the openssl CLI (Git
  ships one) + Python `ssl` server. `.gitattributes`: recipe.toml text eol=lf (aws-lc + curl
  renormalized, EOL only). Step 6 slice 1 per D-C32; ordering among independent libs = reversed DFS
  post-order (deterministic, any valid topo order).
- Step 6 slice 1 carry + slice 2 (`c-vendor-6b`): D-C31 now load-proved: the `refuse` leg runs
  with CURLOPT_VERBOSE and requires curl's `Windows ROOT store` import line (absent without the
  patch); proxy off (D-C33); link.cpp depth bound has its own message; notices per output (D-C34).
  Slice 2 per D-C35: `vendor-cruxc-link` builds real one-function archives (clang + llvm-ar) in a
  fake root, a local `probe` module tagged by env: used -> `fix-top` then `fix-dep` once, unused
  module's lib absent, notices beside the output, plain program's line equal (cache slot /
  staging paths normalized) to a build with no metadata, rebuild without vendored code retires
  the notices, missing lib -> E9002.
- 6b carries (`c-follow-r4c`, D-C36, D-C37): `vendor-cruxc-link` adds unchanged rebuild = hit (no
  link line), deleted notices -> relink + notices back, changed / restored
  `CRUX_INTERNAL_VENDOR_LINKS` -> relink with the new archive set. The hit predicate (main.cpp
  `artifact_validation`) and the input-manifest write both read `vendor_needed`, now computed
  before the hit check; the no-op context lives in `src/noop.cpp noop_context_fields`.
- 6c carry (`c-vendor-6c`, D-C38): vendored builds now write the input manifest (vendored files as
  extra `files` entries: `vendor_noop_inputs`, src/codegen/link.cpp); `vendor-cruxc-link` checks
  unchanged = no-op (`--timings` phases = {input_manifest}), changed NOTICE.txt = no no-op.
- 6c slice 1 (`c-vendor-6c`, D-C39), measured on main b5e1e51 (Windows, clang 23 / lld-link,
  static libcmt): the roadmap premise was partly stale. Captured Win line already had `/OPT:REF`
  (explicit, so `/DEBUG` keeps GC; ICF implied), Linux line `--gc-sections`; `panic.c` runtime
  variants and vendored C (`vendor_c.py`) already compile with `-ffunction-sections
  -fdata-sections` (GNU-driver spelling of clang-cl `/Gy /Gw`, COMDAT on COFF), so no archive
  rebuild. Hello world (`fn main(): i32 { return 0; }`; no print builtin yet): O0 / O2 / debug exe
  114688 B = C twin 114688 B (same line; .text 0xf4a9 vs twin 0xf4c1, .rdata +0x28, .pdata +0x18),
  imports 70 = twin 70 (all CRT). Linker map: from Crux inputs only `main` survives (+ O0 body
  `crux_fn_hello$main` in debug) plus UCRT inline `__local_stdio_printf_options` (+ its static),
  which the CRT links anyway (panic.o's COMDAT copy wins as first definition). Nothing else from
  panic.o / int128.a. Slice 1 = pin + guard: explicit `/OPT:ICF`, Linux `--icf=safe` (ld.lld
  only), `vendor_c.SECTION_FLAGS`, test-only `CRUX_INTERNAL_LINK_MAP`, ctest `link-size`.
  Link A/B gen 10k debug (Windows, paired interleaved x10, host CPU ~10 %): old line 76.1 ms
  median, new 76.8 ms (noise); exe sections identical, 20 bytes differ (Brepro hash + PDB GUID:
  the PDB records the link command). Hello exe bytes identical old vs new (O0, O2).
  Remaining dead weight is all slice 2: Crux objects are one `.text` per CGU (a CGU's unused fn
  stays), no internal linkage, whole std source compiled.
- 6c slice 2 (`c-vendor-6d`, D-C40) + slice 1 review carry. Carry: vendored install files hashed
  into the link identity (changed NOTICE.txt / archive with unchanged Crux objects relinks +
  rewrites notices, was a CGU hit; `vendor-cruxc-link`, fails on old code); `link-size` debug
  leg compiles its fixtures with `-g`. Measured (Windows, `multi.cx`: utf8::validate + one of two
  own helpers): internal linkage was already on (non-exported fns `internal`, cross-CGU `hidden`);
  O2 inlines all into `main` (release exe 114688 B = hello). O0 `--debug=full` before: all 11
  utf8 fns + `unused_helper` survived (one `.text` per CGU), exe 156160 B; after per-function
  sections: exactly the reachable set {validate, step, fail, continuation, used_helper,
  multi$main, main} + panic runtime (O0 bounds checks), exe 153600 B. GC per section was enough,
  so no reachable-only emission seam (compile time only, debt).
- step 7 (`c-vendor-7`, D-C41). First: G4 editor-manifests failed in the WSL gate mirror (no .git
  for `check_zed_grammar_pin.py`'s `git show <rev>:...`); `wsl_mirror.py --git-dir` now writes
  `<mirror>/.crux-git-dir` (the worktree's git dir as /mnt/c path, from gates.ps1 Invoke-Mirror,
  also used by phase_end.ps1 via -MirrorOnly) and the check runs `git --git-dir` from it when the
  tree has no .git; stale rev stays red in a .git-less copy (test). Reproducibility needed no
  flag change: the build already had `-ffile-prefix-map=<src>=/crux-vendor/<lib>-<ver>`, `llvm-ar
  rcsD`, `-mno-incremental-linker-compatible` (COFF timestamp), NASM `--reproducible`, sorted
  sources + member order, and cruxc links with /Brepro + fixed staged names (D507). Measured
  (ctest `vendor-repro`, parents `a/` vs `b/nested/`): zlib-ng 6 output files identical on
  Windows + Linux; cruxc exes identical release / O0 on both, debug on Linux; Windows debug exe
  differs by 20 bytes across paths (PDB GUID + timestamp hashed from a PDB holding absolute
  paths), identical exe + PDB on a cold same-path rebuild (D-C41). Review fix: ctest
  `vendor-repro-net` (slow label, archive leg only, ~3 min Win / ~1 min Linux on a shared host):
  aws-lc (96 files, both archives, NASM asm on Windows), nghttp2 (5) identical on Windows + Linux;
  c-ares (9), curl (15) identical on Windows (Linux: no ares_config.h / curl_config.h yet, debt).
  RED: dropping NASM `--reproducible` -> `aws-lc-5.12.0.a` differs, test fails (reverted).
