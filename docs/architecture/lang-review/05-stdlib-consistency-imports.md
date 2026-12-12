# 05 — Std API consistency, import cost, std boundary

Investigator area: `C:/repos/tmp/lang-review/stdlib/`. cairn main = 16a3fbaf5 (read-only). Compiler =
`C:/repos/cairn/build-release/clynxc.exe` (0.4.1-prototype, LLVM 23.1.1). Host = Windows 11 Pro 10.0.26300.
User directive: breaking changes allowed → migration = work item, never reason to keep worse design.

Prior art reused, not redone: `clynx-packages/docs/architecture/std-vocabulary.md` (G1.0 audit, rows V/E/N/P),
`clynx-packages/docs/architecture/sql-split.md`, cairn `docs/architecture/data-formats.md` (G2.7).

---

## 0. Method + environment (import-cost probes)

Probe dir `C:/repos/tmp/lang-review/stdlib/imports/`. Programs = `module demo;` + one import + `main` (same as audit):

| prog | body |
|---|---|
| base.cx | `fn main() -> i32 { return 42; }` |
| array.cx | `import std::collection::ArrayList;` push 3 ints, return len+39 |
| leaf.cx | `import std::collection::array_list::ArrayList;` same body |
| uuid.cx | `import std::uuid::Uuid;` `Uuid.nil().to_u128()` → 42 |
| sqluuid.cx | `import std::sql::Uuid;` same body |
| thread.cx | `import std::thread;` spawn+join closure returning 42 |

Scripts: `run.py` (check + build), `run2.py LABEL 'ENV=..' 'args' progs...`, `summ.py` (timings JSON digest),
`edges.py` (resolve-dump → import edges), `../sizes.py`, `../facades.py`.

Every build: `CLYNX_STD_CACHE=off` (unless noted), `CLYNX_DAEMON=0`, `--no-daemon`, fresh `--cache-root <new dir>`,
`--timings t.json`, `--debug=none`. Stats source: `--timings PATH.json` (`src/main.cpp:895`), counters
`modules_checked`, `instances`, `functions_lowered`, `std_snapshot_hit`; `--explain-cache` prints snapshot hydration.
Commands:

```
python run.py                                                       # O0, std cache off
python run2.py rel      "CLYNX_STD_CACHE=off"                    "--release --debug=none" base array uuid sqluuid thread
python run2.py relwhole "CLYNX_STD_CACHE=off CRUX_INTERNAL_O2_CGUS=whole" "--release --debug=none" base array uuid thread
python run2.py defA ""  "--debug=none" uuid sqluuid thread array    # default std cache, cold project
python run2.py defB ""  "--debug=none" uuid sqluuid thread array    # same, warm std cache
CRUX_INTERNAL_DUMP=resolve:dump/<n>.txt clynxc check <n>.cx ; python edges.py dump/<n>.txt
llvm-size -A <exe> ; llvm-objdump -p <exe> | grep "DLL Name"
```

Wall times: **not reported**. Machine shared with other investigators → link 6–17 s noise. Counters + bytes exact
and repeatable (3 runs identical).

### 0.1 Results

O0 (default dev build), std cache off. All exit 42.

| prog | modules | instances | fns lowered | exe bytes | DLLs |
|---|---:|---:|---:|---:|---|
| base | 1 | 0 | 2 | 117,760 | KERNEL32 |
| array (facade) | 30 | 12 | 36 | 181,248 | KERNEL32 |
| leaf | 18 | 12 | 36 | 181,248 | KERNEL32 |
| uuid | 54 | 135 | **1072** | **1,231,360** | + bcrypt, api-ms-win-core-synch |
| sqluuid | **153** | 135 | 1100 | 1,231,360 | same |
| thread | 50 | 146 | 904 | 1,052,672 | + synch |

uuid0 `.text` 1,126,070 vs base 63,571. sqluuid links on Windows (vendor libs present): link input 2,287,822 vs
2,265,786 B (+22 KB), exe byte-identical to uuid. Audit's Linux E9002 = no vendor install there, same root cause.

Release `--release`, module CGUs (default):

| prog | fns lowered | exe bytes |
|---|---:|---:|
| base | 2 | 114,688 |
| array | 81 | 154,624 |
| uuid | 1910 | 182,272 |
| sqluuid | 1969 | 182,784 |
| thread | 1658 | 224,768 |

Release uuid `.text` 62,969 = base; KERNEL32 only. Lowered 1910, linker `/OPT:REF` drops nearly all (LLVM path emits
per-fn COMDAT, `src/codegen/emit.cpp:108`).

Release + `CRUX_INTERNAL_O2_CGUS=whole` (fn-precise reachability):

| prog | instances | fns lowered | exe bytes |
|---|---:|---:|---:|
| base | 0 | 2 | 114,688 |
| array | 12 | 28 | 152,576 |
| uuid | 3 | **34** | **114,688** (= empty prog) |
| thread | 26 | 101 | 158,720 |

Std cache on:

| prog | defA modules / fns | defB modules / fns | defB snapshot hit |
|---|---|---|---|
| uuid | 54 / 472 | 1 / 2 | 1 |
| array, thread | — | hit | 1 |
| sqluuid | 153 | **153 every build** | **0** |

`--explain-cache` sqluuid: "std snapshot hit: 54 stdlib units hydrated" → ~99 sql/http/net/crypto units re-parsed +
re-checked per warm build (one run: load 6.8 s, typecheck 1.6 s under contention). O0 exe bytes unchanged by cache.

---

## 1. Import cost — why it happens

Four multiplying causes. Each with mechanism.

### 1.1 Loader loads full transitive closure of every loaded unit

- `src/modules.cpp` `Loader::visit` (~l.1668): for each loaded unit, follow **every** `import` in it, depth-first.
  Symbol import `a::b::X` → `Loader::follow` (~l.1572–1650) loads module `a::b` (or parent + member), then that whole
  module's imports. No notion "only X + X's signature deps". Mirror in `compiler/src/names/resolve.cx`.
- Facades = pure re-export lists (counted 2026-12-11): `sql.cx` 95 `pub import`, 0 own decls; `collection.cx` 71/0;
  `http.cx` 61/0; `net.cx` 43/0; `memory.cx` 31/0; `io.cx` 30/0; `time.cx` 21/0. Loading facade = loading every leaf.
- Std itself imports facades: `facades.py` → 1264 / 3389 std-internal non-pub imports (37%, 239 files) name a facade
  module (string 405, collection 183, memory 181, time 70, io 60, sync 57, context 46). Overcount caveat: `string`
  has 131 own decls; `memory`/`time`/`io`/`collection` pure. So closure explodes in std, not just in user code.
- Concrete uuid chain (resolve dump): `std.uuid` → `std.time.system` → `std.time.civil` → **`std::io` facade** →
  `io.stdio` (+ fs, path, sys.windows, …); `std.string` → **`std::collection` facade** → 12 collection leaves.
  `uuid.cx` imports fmt, hash, io, random::os, string, time::system → 54 modules for `Uuid.nil()`.
- sqluuid: `std::sql::Uuid` → facade `sql.cx` (95 pub imports incl. pg, mysql, tds, sqlite, odbc) →
  `sql/types.cx:21` `pub import std::uuid::Uuid` → but facade already pulled 153 modules.
- Array facade vs leaf: 30 vs 18 modules, **same** fns/bytes → facade cost here = front-end only.

### 1.2 Reachability retains whole units at O0 (unit-live) + fast_x64 has no per-fn sections

- `src/codegen/reachability.cpp` `mark_unit_live_if_summary_eligible` (~l.686–707, rationale comment l.605): first
  reached fn in non-root unit → mark **all** non-generic fns + statics of that unit live. Purpose = stable CGU key per
  module → cross-build object cache reuse. Off only for `whole_program` / `library` / `fuzz`.
- `Uuid.nil().to_u128()` reaches `uuid` unit → whole `uuid.cx` live (v4/v7 gen, parse, fmt) → each of those reaches
  `random.os`, `time.system`, `string`, `fmt`, `io.stdio`… → each unit whole-live → 1072 fns. Whole-program mode on
  same code: 34. Ratio ~31×.
- `src/codegen/fast_x64.cpp` l.3305: all fns of a CGU in one shared `.text`; only `LinkOnceOdr` get `.text$name`
  COMDAT (l.6255). → `/OPT:REF` cannot drop dead fns → every lowered fn reaches exe. LLVM path (release) per-fn COMDAT
  → linker GC hides 1.1 (release uuid `.text` = base).
- `uuid.cx:5-6` doc claims "reachability keeps OS RNG unlinked" → **false at O0**: uuid0.exe imports bcrypt.dll.
- Roots (`reachability.cpp` ~l.792–830): `main`, every `export C fn` in **any loaded unit**, `panic_hook`, tests.
  → loading `io/stdio.cx` roots `export C fn crux_rt_io_flush_stdout` (l.610); `thread.cx` l.122–199 has 4 export C fns.
  Loading = rooting. Load closure leak (1.1) becomes code leak even in whole-program mode where those roots exist.

### 1.3 Vendor/system link demand keyed on loaded units, from hardcoded C++ tables

- `src/main.cpp` ~l.2958–2964: `for unit in program.units: vendor_needed += module_vendor_links(unit.name, shipped)`.
  Loaded, not reached.
- `src/modules.cpp` `module_vendor_links` (~l.2385, 11 rows: `std.sys.vendor.*`, `std.compress.*` → lib) and
  `module_system_links` (~l.2347, 17 rows, e.g. `std.net.tcp`→ws2_32, `std.sys.vendor.argon2`→pthread linux).
  Std metadata in compiler C++ → std file move/split needs compiler edit. Test override `CRUX_INTERNAL_VENDOR_LINKS`.
- Missing lib → E9002 "cannot link vendored C" (`main.cpp:3865`). sqluuid chain to argon2:
  `sql` facade → `sql/pg/auth.cx:18 import std::crypto::kdf` → `crypto/kdf.cx` (pbkdf2 + argon2 + scrypt in one module)
  → `std::sys::vendor::argon2` → argon2 demand. Module granularity wrong: SCRAM needs pbkdf2 only.

### 1.4 Std snapshot refuses sql family

- `src/std_snapshot.cpp` refusal conditions (`collect_type_std_modules` et al.); observed: 54 hydrated, sql/http/net
  family re-checked every build. Matches L4.6 hypothesis (async units excluded) — **exact refusal predicate not
  pinpointed**; L4.6 owner must confirm with `--explain-cache` reason line.

### 1.5 Module init / registration semantics to preserve

Spec: no module initializers (spec l.115, 1139, 1633); statics constant-initialized; lazy via `Once`. → loading a
module has **no runtime effect** by language rule. Only load-time-visible effects today:
`export C fn` roots, `panic_hook`, `@runtime::` hooks, vendor/system link libs, `@build::embed`.
Coherence (spec l.669): impl of `I for T` only in module of T, I, or type named in I's args; lookup never searches
other modules → if loader loads defining modules of every type in a signature, impl set complete. → lazy/symbol-level
loading sound by construction. Nothing else (no registries, no ctor sections) to preserve.

---

## 2. Import-cost design

### Concept I1 — what loads when you import

- Current: closure of every import of every loaded unit (1.1).
- Why: simple; one pass; summaries skip bodies but not edges.
- Friction: 54 modules for `Uuid.nil()`; 153 for sql re-export; 37% facade imports inside std; export-C roots leak.

Options:

| opt | safety | runtime | build | incremental | diagnostics | migration |
|---|---|---|---|---|---|---|
| A keep | = | O0 bloat stays (1.2) | 54–153 mods | sql re-check every build | = | 0 |
| B std hygiene: std imports leaves only (lint), split `crypto::kdf`, `time.civil` drops io facade | = | uuid closure shrinks (est. 54→~25, unmeasured) | less | less | = | std-only edits |
| C **export index + symbol-level resolution** | coherence (spec 669) guarantees impl set; loader must load defining module of every type in reached signatures | = | O(names used) | index per module → finer invalidation | better: "X re-exported from Y defined in Z" | compiler; no source change |
| D declaration-only loading (bodies from snapshot / on reach) | same as C | = | big: body parse only if reached | best | must keep error locations for bodies type-checked lazily (std only — user modules always full) | compiler |

Recommend **B now + C + D (staged)**. Class: **redesign** (loader), **consolidate** (std imports).

C detail:
- Per module export index: `pub name → (defining module, decl id, signature type deps)`. Built at summary time;
  stored in module summary + std snapshot. Facade `pub import` = index rows only, no edge.
- `import std::sql::Uuid` → read `sql` index → defining `std.uuid` → load `std.uuid` decl + signature-dep modules.
- Glob/module imports (`import std::collection;` then `collection::ArrayList`) resolve lazily per path use.
- Bodies of reached std fns → need their imports → loaded on reach (D) or eagerly per defining module (C only).
- Explicit roots replace accidental ones: `export C fn` / `panic_hook` in a module rooted only when that module is
  loaded via some used symbol (today: whenever any import edge touches it). User code wanting a symbol exported
  regardless → `@link::used` (exists, spec ~l.1410). Runtime hook modules (`std.rt`, stdio flush) named by compiler
  runtime contract → rooted by name, not by accident of import.

```cx
// current: user writes leaf path to dodge facade cost
import std::collection::array_list::ArrayList;
// proposed: facade path costs same as leaf (export index)
import std::collection::ArrayList;
```

Open: does D change diagnostics order for std-internal errors (only std devs see)? Generic instantiation from index
needs body → D loads body on first instance.

### Concept I2 — what gets lowered/linked at O0

| opt | safety | runtime | build | incremental | diagnostics | migration |
|---|---|---|---|---|---|---|
| A keep unit-live + shared `.text` | = | O0 exe 1.2 MB for uuid; bcrypt linked | lowers 1072 | CGU key stable | = | 0 |
| B **fast_x64 per-fn COMDAT `.text$fn`** + keep unit-live | = | lld `/OPT:REF` drops dead → O0 exe ≈ release size (est.) | lower still 1072, link GC adds ~ms | CGU key + std CGU cache unchanged | = | backend only |
| C whole-program reachability at O0 | = | min | 34 fns | breaks per-module object cache: every edit re-keys CGUs | = | flag flip |
| D B + reached-extern tracking for link libs (I3) | = | no bcrypt unless reached | = | = | E9002 only when really used | compiler + std attrs |

Recommend **B then D**. Class: **improve** (backend). B keeps l.605 rationale (CGU-key stability) and fixes bytes.
Also fix false doc `uuid.cx:5-6` (or make true via B+D). Note `--debug=none` → lld default `/OPT:REF`;
`main.cpp:4211` `/DEBUG:GHASH` only with debug — verify `/OPT:REF` kept with `/DEBUG` (lld turns it off by default
under /DEBUG → must pass explicitly).

### Concept I3 — native link demand

Current = hardcoded tables, loaded-unit keyed (1.3).

| opt | safety | runtime | build | incremental | diagnostics | migration |
|---|---|---|---|---|---|---|
| A keep | = | over-link | = | = | E9002 for unused vendor | 0 |
| B source attribute on binding module: `@link::library("argon2", os=linux: "pthread")`, demand = union over **units containing reached extern fns** | = | exact | = | demand part of CGU summary | E9002 names reached extern + import chain | delete 2 C++ tables; 10 vendor modules + ~17 sys modules get attr |
| C per-extern-fn `@link::name` lib binding | finest | exact | = | = | best | heavier annotations |

Recommend **B**. Class: **generalize** + **move to std** (metadata out of compiler). `mark_fn` today skips
Extern (`reachability.cpp`) → add "reached extern unit set". Registration-like libs (always needed by runtime) →
`@link::used` root. Fixtures: (1) `import std::sql::Uuid` w/o vendor libs → builds; (2) real pbkdf2 call → links
awslc only; (3) argon2 call w/o lib → E9002 citing chain.

```cx
// current: src/modules.cpp module_vendor_links table row {"std.sys.vendor.argon2", "argon2"}
// proposed: stdlib/std/sys/vendor/argon2.cx
@link::library("argon2")
@link::library("pthread", os = "linux")
module std::sys::vendor::argon2;
```

### Concept I4 — std snapshot coverage

Recommend: fold sqluuid evidence into **L4.6**; acceptance = sqluuid warm build `std_snapshot_hit=1`,
`modules_checked=1`. After sql-split moves drivers out, remaining async units (http, net async) still need it.

### Build / incremental impact summary

| change | cold build | warm/incr | exe |
|---|---|---|---|
| std hygiene (B of I1) | fewer modules | fewer invalidations | small O0 drop |
| fast_x64 COMDAT | ≈ | ≈ (link GC) | O0 uuid 1.23 MB → ~release-size (est.; measure) |
| reached-extern link | ≈ | demand in CGU summary | no bcrypt / argon2 unless used |
| export index | 54→~10 modules uuid (est.) | index-level deps → finer | = |
| decl-only load | body parse ∝ reached | best | = |
| L4.6 snapshot async | sql 153→1 checked warm | big | = |

Snapshot format change (C/D): `std.cxmod` gains export index + per-decl body offsets; version bump; old cache
discarded (cache, not artifact → free).

---

## 3. API consistency

Sweep: 308 std files, 239,662 lines, 6323 `pub fn`. Conventions measured: receivers `&mut Self` 1162 / `&Self` 1910 /
`Self` 725; `drop fn` 200; `impl unsafe Share` 60, `impl unsafe Transfer` 101.

### 3.1 Comparison matrix

| abstraction | naming | construction | ownership/borrow | alloc | errors | cleanup | iteration | thread | async |
|---|---|---|---|---|---|---|---|---|---|
| Read/Write/Seek/Flush (`io/stream.cx:14-44`) | ok | n/a | `&mut self`, caller buf | none | `fails IoError` (alias in 35 files) | n/a | — | per impl | separate AsyncRead/AsyncWrite (`net/async_tcp.cx:35,44`) |
| File (`fs.cx:76`) | ok | `open` | owns handle | none | IoError | `drop fn` | — | Transfer | — | **no Flush impl** |
| BufReader/BufWriter | ok | no allocator param | owns inner | hidden global | IoError | drop | no BufRead iface | — | — |
| Allocator | 4 spellings: `using` 14, `with_capacity_in` 9, `empty_in` 3, `new_in` 1; `sort_in(&AllocRef)` | | | | AllocError | | | | |
| Iterator | `ArrayListIntoIter` vs `MapIter`/`Keys` vs `FrozenKeys` | | borrow-from | none | — | — | ok | — | — |
| Error types | 56 pub; 6 bare `Error`; dup names `UrlError`×2, `PacketError`×2; 11 lack Describe | | | | | | | | bespoke `AsyncIoResult` (`async_tcp.cx:27`), `AsyncTlsResult` (`async_tls.cx:75`) |
| Duration (`time/duration.cx:17`) | ok | `from_*` | value | — | `checked_*` → `T?` | — | — | Share | — |
| Context | **two types** `context.cx:295` + `task.cx:114` | | | | | | | | `SqlCancel` (`sql/control.cx:256`) ∥ `CancelSource` |
| Task | `AsyncOp` vs `AsyncResultOp` mixed (`sql/async_sql.cx:3555,4138`) | | | | | | | | |
| Path | ok | | | | | | | | imports collection facade |
| String/StringView | ok | | StringView borrow | String allocs | | | | | **no `==` on StringView** (L7.1) |
| Slice | ok | | | | | | | | |

### 3.2 Duplicated / competing abstractions (cited)

| dup | sites | std-vocabulary row | proposal |
|---|---|---|---|
| byte stream ifaces | `WireStream` `sql/wire/transport.cx:22`, `UpgradeStream` `http/message.cx:337` vs Read+Write | V-rows | delete both → `Read + Write (+ Flush)` bound |
| async stream | `AsyncRead/AsyncWrite` vs `AsyncStream` `sql/async_sql/driver.cx:37` | V | one pair in `std::io::async` |
| async result types | `AsyncIoResult`, `AsyncTlsResult` | E | plain `Result`/`fails` |
| Context | `context::Context` vs `task::Context` | V | rename task one `PollCx` (poll waker ctx ≠ cancellation ctx) |
| cancellation | `SqlCancel` vs `CancelSource` | V | delete `SqlCancel` |
| ctx attach | per-call, stored, both (`H3Client.send` ctx+timeout `h3.cx:3388`) | — | rule: ctx param last, per-call; no stored ctx; timeout = ctx deadline |
| Date/Time | time, sql types, toml families | V | std::time owns; sql/toml convert |
| ascii | `string/ascii.cx` free `is_digit`/`to_lower` vs `u8.is_ascii_*` (N9); `ascii_lower_string`×3 | N9 | methods only |
| hex | `hex_val`×6+, `hex_nibble`×4, `push_*_hex`×5; consumer `veyl store.cx:962 hex_nibble` | — | `u8.hex_value() -> u8?`, `fmt::hex_to(&mut String, bytes)` (G0.16) |
| base64 | ×3 private; public lacks `_to` append | — | `encode_to(&mut String)` |
| StringView eq | `same_sv` ×5 std (`toml/typed.cx:60`, `json/typed.cx:59`, `sql/table.cx:66`, `sql/value.cx:870`, `validate.cx:81`) + consumers (veyl `uix/diag.cx:212`, `framework/store.cx:5795`, showcase `main.cx:80`) | — | L7.1 `StringView impl Eq` → delete all copies |
| misc | OWS trim ×6, int parsers ×8, `min_timeout_us`×2 (`tcp.cx:296`, `unix.cx:76`), URL parsers ×3 | — | one each in std |
| time units | `sqlite.cx:189 busy_timeout_ms: i32`, `pool.cx:56`, `h3.cx:110 max_age_secs`, `cookie.cx:272 max_age(i64)` | — | Duration everywhere |

### 3.3 Folded roadmap rows (verified 2026-12-11)

- **G0.14 Duration**: has Eq, Order, Add, Sub, `checked_add/sub`, `saturating_sub`, `parse`, `as_*`, `from_*`. Missing
  `saturating_add`, `min`/`max`, `mul(u64)`/`div(u64)`/`checked_mul`, `Hash`. Weft `config.cx:1073 parse_duration_str`
  still private copy → delete after.
- **G0.16 ASCII/slice**: no `hex_value`, no `is_ascii_upper/lower`; consumer copies weft `config.cx:44
  contains_ascii_icase`, veyl `enterprise.cx:319 ascii_ci_contains`. Add `StringView.contains_ignore_ascii_case`.
- **L7.1**: probe `stdlib/sveq/eq.cx` `a == b` on StringView → `error E0102: operator requires numeric operands`.
  Confirmed. Acceptance add: delete 5 std `same_sv`.
- **L7.5 error context**: no `Result.map_err`/`context` in std; `option.cx` has `unwrap_or`, `expect`, `map`,
  `or_else`, `ok_or`. Need `map_err`, `context(msg)` → wrapping error with source chain (`wraps`).

### 3.4 Does each API tell reader its contract?

Measured on 6323 `pub fn` (94.5% documented; 348 undocumented = sql 313 + http 35):

| question | structured tag | prose hits | mechanism that could derive it |
|---|---|---|---|
| fails? | `@fails` 905 | — | signature `fails E` (already typed) |
| panics? | `@panics` 0 | "panics" 139 + "stops the program" 83 | `check_panic_reachability` / `--deny-panic-from` |
| allocates? | `@alloc` 0 | "allocat" 451 | call graph to allocator + allocator params |
| blocks? | `@blocks` 0 | 89 | `@blocking` on FFI leaves, propagated |
| consumes input? | — | — | by-value / `move` param in signature |
| keeps ref? | — | — | `from` clause in signature |
| invalidates refs? | — | "invalidat" 4 | `&mut self` on container + borrow-from returns |
| state on error? | — | ~0 | human-only |
| thread-safe? | `@thread` 0 | 25 | `Share`/`Transfer` impls |
| must use? | none (`must_use` absent) | — | `fails`/`T?` returns already warn? (check) |

Adherence today: 1 of 9 contract facets structured (`@fails`), and that one is redundant with signature.

### Concept C1 — contract convention

| opt | safety | runtime | build | incremental | diagnostics | migration |
|---|---|---|---|---|---|---|
| A keep prose | = | = | = | = | readers guess | 0 |
| B doc tags `@alloc @blocks @panics @thread` hand-written | drift (prose already 139 vs 0 tags) | = | = | = | = | 6323 fns manual |
| C **generated contract card** in `clynxc doc --format json` + HTML: derived fields `fails`, `may_panic`, `allocates`, `blocks`, `consumes`, `borrows_from`, `invalidates`, `thread`; human tags only `@on_fail unchanged|partial` + `@complexity` | derived = cannot drift; checker-backed | = | doc pass cost (call graph exists for panic check) | doc only | LSP hover shows card | no source edits for derived; human tags incremental |
| D naming suffixes encode it (`_alloc`, `_blocking`) | partial | = | = | = | = | huge rename, noisy |

Recommend **C** + small naming rules. Class: **generalize** (doc tooling). Doc JSON already has `tags`, `signature`,
`targets` per item → add `contract` object.

```json
// current item (clynxc doc uuid.cx --format json)
{"id":"std.uuid.Uuid.new_v4","kind":"fn","signature":"...","tags":[],"summary":"..."}
// proposed
{"id":"std.uuid.Uuid.new_v4","kind":"fn","signature":"...",
 "contract":{"fails":null,"may_panic":false,"allocates":false,"blocks":true,
             "consumes":[],"borrows_from":[],"invalidates":[],"thread":"Share",
             "on_fail":null,"links":["bcrypt"]}}
```

Naming rules (breaking OK):
1. `try_` ⇒ returns `fails E` only. 118 `try_*` return `T?` → rename `get_`/`checked_`/plain; 3 return bool → fix.
   `Map.try_insert` drops old value → return old / fail on dup.
2. Allocator: ctor `T.using(alloc)`; op `_in(alloc)` suffix; nothing else. Kill `new_in`, `empty_in`,
   `with_capacity_in` → `using(alloc).with_capacity(n)` or `with_capacity_in(n, alloc)` (pick one: recommend
   `_in` suffix family). Non-allocator `_in` (`spawn_in`, `get_in`) renamed. Allocating fns w/o suffix
   (`fs::read_file`, `Command.output`, `to_wide_nul`) → default-alloc + `_in` variant.
3. Time params = `Duration`/`Instant` only.
4. Iterators: `<Type>Iter`, `<Type>IntoIter`, `<Type>Keys` …; drop `Frozen` prefix inconsistency.
5. Errors: `<Domain>Error`, no bare `Error`, all impl Describe; unique names per std.
6. Append variants `_to(&mut String|&mut Vec<u8>)` for every encoder.

Enforce via `clynxc doc --check-conventions` (std package CI) → reports adherence %, fails on regression.

Open: `allocates` derivation through interface calls (dyn) → "may"; `blocks` needs `@blocking` seed on ~all OS FFI.

### Concept C2 — Layer tags

`/// Layer: core|coll|os|platform` exists, 81 / 308 files missing, only ad-hoc tests. Recommend make it a module
attribute checked by compiler-std lint: layer L may import only ≤ L. Same lint enforces "std imports leaves, not
facades" (I1-B). Class: **improve** (enforce).

---

## 4. Std boundary

Sizes (`sizes.py`): sql 70,716 (29.5% of std), http 28,532, net 26,049, encoding 13,012, math 11,761, collection
9,537, sys 7,766, string 7,389, crypto 7,154, sys/vendor 6,112. Protocols: h3 3,400; quic engine 3,210; h2 2,748;
tls 2,660; ws transport 1,744; dns resolver 1,318; smtp ~3.7k; x509 ~2.4k.

| area | current | decision / evidence | recommendation | class |
|---|---|---|---|---|
| SQL seam (driver iface, Value, Row, types, pool) | std | sql-split: std keeps core+seam+sqlite+odbc (~23k) | keep seam + pool in std (Go `database/sql` model) | keep |
| pg / mysql / mssql drivers | std | decided → packages | agree | move to first-party pkg |
| sqlite + odbc backends | std | decided stay | **challenge**: vendored sqlite C → CVE cadence tied to compiler release; .NET (`Microsoft.Data.Sqlite` pkg) + Go (`mattn/go-sqlite3`, `modernc`) keep it out; also vendor-demand source (1.3) | move to first-party pkg (unless I3 lands — then cost neutral, release-cadence argument remains) |
| `sql/table.cx` | std | → warp | agree | move to pkg |
| HTTP h1/h2 server + client | std | G5.1 ONE async server stays | agree; requires I1/I3 so non-users pay 0 | keep |
| QUIC + h3 | std (ngtcp2 vendor) | Go keeps quic in `x/net`/quic-go; 6.6k lines + vendored C | move to first-party pkg; h3 server plugs into G5.1 via iface | move to first-party pkg |
| TLS | std, awslc (23 importing files) | needed by HTTP client in std | platform std, behind `TlsProvider` iface | keep |
| crypto providers | std, awslc | — | platform std; split `crypto::kdf` per algorithm (1.3) | keep + split |
| websocket, smtp, dns resolver | std | — | ws stays w/ HTTP; smtp → pkg; dns resolver stays (net) | smtp: move to pkg |
| data formats | std (json/toml/…) | G2.7 data-formats.md | follow G2.7 | keep (per G2.7) |
| validate, jobs, log rotation | std | vocab P-rows: policy → pkgs | move | move to first-party pkg |
| compress (zlib/zstd/lz4) | std vendor | HTTP content-encoding needs | keep, link only when reached (I3) | keep |
| runtime base | — | Windows base exe 117 KB vs Linux 5.9 KB | separate runtime-size item | investigate |

Note: with I1-C + I3-B landed, "std vs package" stops being an import-cost question → becomes purely
release-cadence + API-stability question. Boundary decisions above use that criterion.

---

## 5. Ranked top findings

1. **O0 import cost = unit-live retention × fast_x64 single `.text`** (`reachability.cpp:605,686`;
   `fast_x64.cpp:3305` vs 6255). `Uuid.nil()` O0: 1072 fns, 1,231,360 B, bcrypt linked. Whole-program: 34 fns,
   114,688 B (= empty). Release: 182,272 B. `uuid.cx:5-6` doc false at O0.
2. **Loader = full transitive closure** (`modules.cpp` `visit` ~1668); facades pure re-export (sql 95/0); 37% of std
   internal imports via facades; `time.civil` → `std::io` facade → stdio export-C root. sql facade 153 vs 54 modules.
3. **Std snapshot skips sql family** → ~99 units re-checked every warm build (`std_snapshot_hit=0`).
4. **Vendor demand from loaded, not reached, units; tables hardcoded in C++** (`main.cpp:2960`,
   `modules.cpp:2347,2385`). `crypto::kdf` mixes pbkdf2+argon2 → SCRAM pulls argon2.
5. **Loading has no semantic effect by spec** (no module init; coherence l.669) → symbol-level + decl-only loading
   sound; only export-C / panic_hook / runtime hooks / link libs / embed need explicit markers.
6. **Competing abstractions**: 2 Contexts, 3 stream iface families, 2 bespoke async results, SqlCancel, 3 Date families,
   hex/base64/ascii/int-parse copies ×3–8, `same_sv` ×5 in std.
7. **Naming drift**: 4 allocator spellings; `try_` 3 meanings (77/55 fails, 118 `T?`, 3 bool); iterator names.
8. **Contracts undocumented**: 0 structured tags for panic/alloc/block/thread; `@fails` only (redundant w/ signature).
9. G0.14, G0.16, L7.1, L7.5 all confirmed open with consumer copies.

---

## 6. Proposed roadmap tasks

**L5.0 fast_x64 per-function COMDAT** — obj: O0 exe drops dead fns. files: `src/codegen/fast_x64.cpp` (~3305, 6255),
lld args `src/main.cpp` (~4211, ensure `/OPT:REF` with `/DEBUG`). steps: emit `.text$<sym>` COMDAT
(IMAGE_COMDAT_SELECT_NODUPLICATES) per fn; ELF `-ffunction-sections` equiv + `--gc-sections`. tests: uuid O0 exe
size ≤ 1.2× base-ish; pinned bytes fixture; debug-info still valid (pdb line tables). acceptance: uuid O0 exe
< 250 KB, no bcrypt import. deps: none. risk: COFF section count limits (use `/bigobj` style ext headers), PDB size.

**L5.1a std import hygiene** — obj: std internal imports name leaves. files: 239 std files; `time/civil.cx`;
`crypto/kdf.cx` → `kdf/pbkdf2.cx`, `kdf/argon2.cx`, `kdf/scrypt.cx`; `sql/pg/auth.cx:18`. steps: mechanical rewrite
script; std lint "no facade import inside std" + Layer check (C2). tests: lint test; uuid modules_checked pinned.
acceptance: uuid closure ≤ 25 modules; 0 facade imports in std. deps: none. risk: low.

**L5.1b link demand from reached externs + `@link::library` attr** — files: `reachability.cpp` (`mark_fn` extern
tracking), `main.cpp:2958`, `modules.cpp:2347,2385` (delete tables), `std/sys/vendor/*.cx`, sys modules.
tests: 3 fixtures (I3). acceptance: sqluuid builds on Linux without vendor libs; tables gone. deps: none
(benefits from L5.0). risk: `@runtime::` hooks needing libs → explicit `@link::used`. security: attr parse bounded
(lib name charset, count).

**L5.2 export index** — files: summaries, `std_snapshot.cpp`, `modules.cpp` `follow`/`visit`, `names/resolve.cx`.
steps: build index at summary; facade pub import → index rows; symbol import loads defining module + signature deps;
explicit root markers for export-C/panic_hook/runtime modules. tests: sqluuid modules_checked == uuid; impl-lookup
fixtures across modules (coherence); export-C from non-imported module not rooted. acceptance: sqluuid ≤ uuid+2
modules; no test regressions. deps: L5.1a (smaller win w/o), L4.6. risk: med — resolve.cx self-host mirror must match.

**L5.3 declaration-only std loading** — bodies from snapshot on reach. deps L5.2. acceptance: uuid cold check loads
bodies of ≤ reached-fn modules. risk: generic instantiation path.

**L4.6 (amend)** — add sqluuid evidence; acceptance `std_snapshot_hit=1` warm for sql facade import.

**L5.4 contract card** — files: doc generator, panic-reachability, allocation call-graph. steps: derive fields;
JSON + HTML + LSP hover; `--check-conventions`. tests: card golden for 10 std fns. acceptance: 100% pub fns have
derived card. deps: none. risk: allocation derivation through dyn → "may".

**L5.5 std naming sweep** (breaking OK) — `try_` rule, allocator spelling, iterator names, error names, Duration
params, `_to` encoders. Rows → std-migration.md. deps: L5.4 checker. risk: wide churn, mechanical.

**L5.6 std consolidation** — single stream iface family, rename `task::Context`→`PollCx`, delete SqlCancel,
AsyncIoResult/AsyncTlsResult, private hex/base64/ascii/int-parse copies; File impl Flush; BufRead iface; BufReader
`using(alloc)`. Map to std-vocabulary V/E/N rows (don't duplicate). deps: G0.14, G0.16, L7.1, L7.5.

**L5.7 boundary moves** — sqlite/odbc, QUIC/h3, smtp, validate/jobs/logrotate → first-party packages. deps: sql-split,
L5.1b. risk: package release coupling.

---

## 7. Rejected ideas

- **Whole-program reachability at O0** (`CRUX_INTERNAL_O2_CGUS=whole` default): fixes bytes (34 fns) but re-keys CGUs
  every edit → kills per-module object cache. L5.0 gives bytes without that cost.
- **Hand-written `@alloc/@blocks/@panics/@thread` tags**: drift (prose 139 panic mentions, 0 tags). Derive instead.
- **Naming suffixes for effects** (`_blocking`, `_alloc`): noisy, partial, huge rename; card covers it.
- **Remove facades**: facades good UX; cost problem = loader, fixed by export index.
- **Module initializers / registration via import**: spec forbids, keep; explicit markers instead.
- **Extension methods to split sql types** (sql-split already rejected): coherence l.669 stays.
- **Move HTTP server to package**: G5.1 decision stands; no evidence against once I1/I3 land.

---

## 8. Roadmap L rows that change

- **L5.1–L5.3**: refine into L5.0 (new, COMDAT), L5.1a (hygiene), L5.1b (link attrs), L5.2 (export index),
  L5.3 (decl-only); add L5.4–L5.7.
- **L4.6**: add sqluuid evidence + acceptance.
- **L7.1**: acceptance += delete 5 std `same_sv` + consumer copies.
- **L7.5**: add `map_err` + `context` with `wraps` chain.
- **G0.14 / G0.16**: confirmed open; lists in §3.3.
- **New doc fix**: `uuid.cx:5-6` claim false at O0 until L5.0+L5.1b.

## 9. Open questions

- Exact `std_snapshot.cpp` refusal predicate for sql units (async? `collect_type_std_modules`?).
- lld `/OPT:REF` default under `/DEBUG` in current link line — confirm with `--debug=full` build.
- sqluuid relwhole numbers not captured (run interrupted) — rerun.
- Windows base exe 117 KB vs Linux 5.9 KB — runtime composition unknown.
