# H5 Conditions + build configuration

Status: H5.0 design (planner, 2026-11-23). Spec: `docs/Crux_Language_Spec.md` §16 "Build conditions" + "Freestanding
targets and runtime hooks" rule 2 (= amendment §8.1 + §1 rule 2, SH30-SH31), §19 E0120-E0123 / E0804 / E0816.
Roadmap `ROADMAP.md` `## H5`. Consumers: Rhift H5-1 / H5-2 (`C:/repos/rhift-wt/g0/docs/architecture/rhift-design.md`
§7 `### H5`; G2 depends), H7.4 (feature table), H8.1 (target knobs), H6.5 (`[target.<profile>]` keys).

## Problem
- Conditions = AND of `os` / `arch` / `family` only (`src/parser.cpp:1085-1121`, `src/target.cpp:169-193`). No or /
  not -> std keeps per-OS twins + stubs (`stdlib/std/sys/posix.cx:49-93`: errno x3, clear_errno x3).
- CPU hard-coded `x86-64`, empty features (`src/codegen/emit.cpp:209-215`) -> no v3 build, no static `avx2` path.
- No package features / build profiles -> Rhift can't compile unused backends out (H5-1) or gate backend enum
  variants (H5-2); conditions only on top-level items (statements, variants -> E0122).
- Roadmap row refs stale: `select_target` = `src/target.cpp:181-265`, values = `:169-180`, CPU = `emit.cpp:214-215`.

## Approach
### Condition tree + evaluator (H5.1)
- `TargetPredicate` (`src/crux.hpp:286-289`) + 12 `target_conditions` lists (`src/crux.hpp:1146-1432`) -> `Conditions`:
  flat node vector (Pred | Any | All | Not, child range) + roots (stacked = AND). One parse routine replaces the
  predicate loop in `target_annotations`; `any` / `all` >= 1 arg, `not` exactly 1 (else E0122).
- Bare names inside `@target::any/all/not` = target predicates; build predicates spelled `build::feature("x")` /
  `build::profile("x")` there (D-H5.1). `@build::feature` / `@build::profile` also stack alone (AND).
- Values: os + `none` `uefi`; arch + `riscv64`; family + `freestanding`; abi = table abis + `efiapi`; env = table
  envs + `none`; endian `little|big`; pointer_width `16|32|64`. Valid before any profile has them -> false (D-H5.2).
- One evaluator `evaluate(Conditions, BuildConfig)` in `src/target.cpp`; callers: `select_target`, LSP
  (`src/lsp/features_systems.cpp:63`), doc JSON (`src/doc/json.cpp:141-165`), formatter (`src/formatter.cpp:67-93`).
- Codes unchanged: E0120 predicate, E0121 value, E0122 attachment / arity, E0123 overlap (E0124 / E0125 taken:
  `src/diagnostic_index.inc:170-171`). Overlap = pairwise among active items per config; no SAT solving (T4).

### Target configuration (H5.2)
- `TargetConfig { const TargetDescription* base; cpu; features }` in `src/target.hpp` (H8.1 adds knobs). JSON of
  config = description + `cpu`, `features`, `endian` -> CGU key (`src/build_cache.hpp:50`) + no-op key
  (`src/noop.cpp:175-180`) follow with no new plumbing.
- Inputs: root manifest `[target.<profile>] cpu / features` (table `src/project.cpp:137-188` gains keys; dependency
  sets them -> PKG0001 "root package only", D-H5.3); cruxc `--cpu=` / `--target-feature=+a,-b`; `crux` forwards.
- Feature knowledge = own table (new src/target_features.cpp): per-arch names, implications (`avx2` => `avx` =>
  `sse4.2` ..), CPU -> set (x86-64 psABI v1-v4; aarch64 `generic`, `apple-m1`). `native` resolved once via
  `LLVMGetHostCPUName` / `LLVMGetHostCPUFeatures`, keyed resolved (D-H5.4). Unknown name -> E0816 / PKG0001.
- Emit: `emit.cpp:214-215` read config; per-function `"target-cpu"` / `"target-features"` attrs in both sinks
  (`src/codegen/llvm_sink.cpp`, `src/lowering/text_sink.cpp`; clang shape) = slot H7.4 per-function features reuse.
- `@target::feature("avx2")` = membership in implied static set; runtime detection stays H7.4.

### Package features + profiles (H5.3a project tool, H5.3b compiler)
- `[features] default = [..]`, `name = ["local", "dep/feat"]`; `[dependencies] x = { path, features = [..],
  default_features = false }`. Parse bounds (security): <= 1024 features / package, <= 1024 entries / feature, names
  `[a-z0-9_-]` <= 64 bytes, `dep` = declared dependency key, `feat` declared there (D-H5.5); else PKG0001.
- Resolution: per package union of all dependents' requests + root CLI (`--features a,b`, `--no-default-features`,
  `--all-features`); worklist closure O(edges); cyclic feature tables terminate (sets).
- `crux.lock` `format_version` 1 -> 2 (writer `src/project.cpp:369`, check `:1137-1138`): per package sorted
  `features` of the default resolution; CLI choices never rewrite the lock (D-H5.6); `--locked` fails when manifest
  tables change it. No migration: old lock -> PKG0007 "run crux fetch".
- Source plan `schema_version` 1 -> 2 (`src/project.cpp:1170`): `CompilerPackage` (`src/crux.hpp:1525-1534`) gains
  `declared_features` + `features`; plan gains `profile` + inherit chain.
- Profiles: root `[profile.<name>] inherits = "dev" | "release"` (extends `src/project.cpp:206-249`). `@build::profile(p)`
  true iff `p` in active chain; dependencies may name only dev / release; undeclared -> E0121 (D-H5.7). cruxc
  `--profile=NAME`; single file `--feature=NAME` declares + enables (with a plan -> error, D-H5.12).
- E0804: `@build::feature(x)` with x undeclared in the module's package; feature predicate under odd `not` count on
  a `pub` item (syntactic -> same verdict in every configuration).

### Cache (T9: conditions must not cost reuse)
- Selection precedes interface hashing (`deep_interface_hash`, `src/checker.cpp:16306`) -> importers see only the
  active interface. Feature sets never hashed into interfaces (D-H5.8) -> a toggle recompiles only modules whose
  selection or imported interfaces change.
- `select_target` records per module `condition_inputs` = sorted distinct non-target evaluations (`feature:x=1`,
  `profile:bench=0`); `cgu_keys` hashes it per unit (`src/build_cache.cpp:140-160`); domain `crux-cgu-3` ->
  `crux-cgu-4` (`:163`). Target predicates already covered by `target_json`.
- No-op key `crux-input-3` -> `crux-input-4` (`src/noop.cpp:175`) + `profile=`; plan text carries features.

### Block statements (H5.4)
- Condition stack before `{` in statement position -> `Stmt::Block` + conditions; parser appends a site to a
  `Module` list (as `Module::embeds`, `src/crux.hpp:1477-1481`). `select_target` walks sites only (O(sites)):
  inactive -> empty block, span -> inactive spans, embeds inside freed (as `src/target.cpp:214-222`).
- No `else` (write `not(..)`, D-H5.9). `let`, other statements, expressions, fields -> E0122.

### Gated variants + arms (H5.4b, Rhift H5-2)
- Conditions on variants of closed `enum` / `c enum`; selection drops inactive variants before resolution ->
  exhaustiveness per configuration for free.
- Implicit discriminants count every declared variant (inactive keep their number) -> C ABI same in every
  configuration (D-H5.10).
- Match arms take conditions (block site list). Arm naming a gated variant must repeat the variant's normalized stack
  -> E0122, checked whenever both active (config-independent). Use of an inactive variant -> unresolved name + note
  "inactive: needs feature `d3d12`" (selection keeps name side table) (D-H5.11). Struct fields stay E0122.

### Editor + tools
- LSP config = root default features + `dev`; `inactive-target` hints (`src/lsp/diagnostics.cpp:218-225`) cover
  blocks / arms / variants. Formatter prints trees; grammars `editors/tree-sitter-crux/grammar.js`, `editors/vscode`,
  `editors/zed`; `capabilities` rows (`src/annotations.cpp:19-89`). Formatter edits go to whichever is live (S1).

## File map
| Path | Change |
|---|---|
| `src/crux.hpp` | `Conditions`, condition sites, `CompilerPackage` features, `Module::condition_inputs` |
| `src/parser.cpp` | combinators, build predicates, block / variant / arm attachment |
| `src/target.cpp`, `src/target.hpp` | values, evaluator, `TargetConfig`, site-walk selection, inactive variant table |
| new src/target_features.cpp | per-arch feature names, implications, CPU levels |
| `src/annotations.cpp` | `build::feature`, `build::profile`, combinator rows |
| `src/checker.cpp` | E0804, arm-vs-variant check, inactive-variant note |
| `src/codegen/emit.cpp`, `src/codegen/llvm_sink.cpp`, `src/lowering/text_sink.cpp` | CPU / features, per-fn attrs |
| `src/build_cache.cpp`, `src/noop.cpp`, `src/main.cpp` | key bumps, `condition_inputs`, flags |
| `src/project.cpp`, `src/project_main.cpp`, `src/source_plan.cpp` | `[features]`, resolution, lock v2, plan v2, profiles |
| `src/lsp/features_systems.cpp`, `src/lsp/documents.cpp`, `src/formatter.cpp`, `src/doc/json.cpp` | evaluator, trees |
| `stdlib/std/sys/posix.cx` | dogfood: errno twins -> condition blocks |
| `tests/test_compiler.py`, `tests/test_project.py`, `tests/target_model.cpp`, `tests/fuzz` | fixtures, bounds, corpus |
| `docs/TARGETS.md`, `docs/manual/12-targets.md`, `docs/Crux_Language_Spec.md` | predicates, rules, manual |

## Steps (ROADMAP ids kept; each one session)
- H5.0 [O] Save this doc + spec §16 "Build conditions" edits (rule 1 qualified build predicates, rule 5 arms +
  variants, D-H5.2 values) + TARGETS.md predicate table. Check: `tests/test_doc_links.py` green; lead logs D-calls.
- H5.1 [O] Condition tree, combinators, new predicates / values, shared evaluator; LSP / doc / formatter callers.
  Check: `test_compiler.py -k target` fixtures: each predicate true + false on all 6 profiles, nested E0120-E0122,
  `not` arity; `tests/target_model.cpp` values; formatter round trip of nested trees.
- H5.2 [O] `TargetConfig`, `cpu` / `features` keys + flags, feature table, per-fn attrs, `@target::feature`.
  Check: IR `"target-cpu"="x86-64-v3"` + features in both sinks (sink check equal); `cpu = "x86-64-v3"` picks `avx2`
  branch, default picks fallback (run if host has AVX2, else skip with reason); table = `clang -march=x86-64-vN -dM
  -E` feature macros v1-v4; cache test: cpu change -> all CGUs miss, same cpu -> hit; manifest key rejections.
- H5.3a [O] Manifest `[features]`, dependency features, resolution, CLI flags, lock v2, plan v2, profiles `inherits`.
  Check: 2- + 3-package graph tests (diamond union, default off, cycle); lock diff only on manifest change;
  `--locked` failure; each bound rejected without echoing the value.
- H5.3b [O] `@build::feature` / `@build::profile`, E0804, cruxc `--feature` / `--profile`, `condition_inputs` key,
  `crux-cgu-4`, `crux-input-4`. Check: E0804 both forms; toggling a feature of package A leaves package B CGUs cache
  hits (log counters); custom profile `bench` inherits release -> `profile("release")` true.
- H5.4 [O] Block statements. Check: inactive block calling a gated import whose module is absent on disk builds on
  the other OS; E0122 on `let` / expression / field; embed in inactive block never read; posix.cx errno twins
  collapsed, std_os tests Win + Linux; LSP inactive span for block.
- H5.4b [O] Gated variants + arms (Rhift H5-2). Check: feature on / off fixture: exhaustive match without wildcard
  builds both ways; ungated arm -> E0122; inactive use -> note; later variant's discriminant equal in both (IR const
  + C twin `switch`); Rhift-shaped `Picked { d3d12, vulkan, null }` sample.
- H5.5 [O] Phase end: security review (manifest `[features]`, profiles, target keys; fuzz corpus), formatter /
  grammars / LSP, manual 12-targets, `phase_bench.py`, reviewer high, gates. Check: test per bound; tree-sitter
  corpus; full Debug + gates.

## Verification plan
- Per step checks above; each commit builds + fast tier; full Debug at step end (Win + Linux).
- Cost guard: selection O(items + sites); `phase_bench.py` 1M O0 within noise of baseline (paired A/B, quiet host).
- Reuse guard: H5.3b counters prove unrelated CGUs hit after a feature toggle; regression shown to fail when
  `condition_inputs` is dropped from the key.
- Bumps (one each, H5): `crux-cgu-3` -> 4, `crux-input-3` -> 4, lock `format_version` 1 -> 2, source plan
  `schema_version` 1 -> 2, `capabilities` annotation + target_model rows, TARGETS.md predicates. Interface hash:
  no format change (post-selection interface only).
- Security review point: H5.5 (manifest parse = untrusted input: features, profiles, `[target.*]` keys).

## Scheduling (lane C: S1 -> H4.3 -> H5 -> H6 / H8)
- Needs from H4: only H4.3 `static` items (gate statics = one more filtered list; rebase if H4.3 lands first). R8: none.
- H5.2 before H7.4 (feature table), H8.1 (knob table), H6.5 (`[target.*]` keys). H5.4b before Rhift G2.
- Touch conflicts: `emit.cpp` (H8.1, H6), `parser.cpp` statements (H6.3 asm), `project.cpp` (H6.5): serialize.

## Decisions (defaults taken; [L] = language-shaping, user review)
- D-H5.1 [L] Combinators under `@target::` only; build predicates inside them spelled `build::feature(..)`.
- D-H5.2 Future values (`none`, `uefi`, `riscv64`, `freestanding`, `big`, `16`, `32`) valid now, evaluate false.
- D-H5.3 `cpu` / `features` root package only; dependency -> PKG0001.
- D-H5.4 Own feature / CPU table (LLVM-C has no CPU -> feature query); `native` resolved at config time.
- D-H5.5 Manifest bounds 1024 features, 1024 entries, 64-byte names.
- D-H5.6 Lock stores the default resolution only; CLI choices go to plan + keys.
- D-H5.7 Custom profiles root-only with `inherits`; dependencies test dev / release only.
- D-H5.8 Feature sets not in interface hash; per-unit `condition_inputs` in CGU key.
- D-H5.9 [L] No `else` on condition blocks.
- D-H5.10 [L] Gated variants keep discriminant numbering across configurations.
- D-H5.11 [L] Arms must repeat a gated variant's conditions (explicit, config-independent check); fields deferred.
- D-H5.12 cruxc `--feature` declares + enables for single-file builds only.
- D-C302 cruxc `--profile=NAME`: custom names inherit `release` with `--release`, else `dev`; single-file
  `@build::profile` names are checked by spelling only (no manifest to declare them).
- D-C303 cruxc `--feature` enables only; `--declare-feature=NAME` declares (off). The undeclared check
  (E0804) runs once any name is declared or a source plan is given (crux always passes the declared set).
  Supersedes D-H5.12's "with a plan -> error": slice 1 forwards root features as flags, not plan v2.
- D-C308 `@target::feature("x")`: spelling check only (`[a-z0-9._-]`, 1..64 bytes; else E0121); a name the
  table does not know evaluates false (like D-H5.2 future values). Flag / manifest names must be known
  (cruxc E0005, crux PKG0001). Bounds: 256 changes per flag set / manifest list (not D-H5.5's 1024).
- D-C309 crux.lock format 2 only: a format-1 lock is PKG0007 "delete crux.lock and run crux fetch" (no reader,
  no auto-rewrite); a package with no enabled default feature has no `features` row.
- D-C310 Plan schema 2 only; with a plan cruxc refuses `--profile` / `--feature` / `--declare-feature` (E0005):
  the plan carries profile chain + per-package sets (supersedes D-C303's flag forwarding for crux builds).
- D-C311 CGU keys hash per-unit `condition_inputs` instead of the profile / feature key; the cache slot is shared
  across feature sets (a toggle back hits the store); plan-less cruxc keeps the key in the no-op record only.
- D-C312 Custom profile output dir `.crux/build/<profile>` for `crux build` / `run`; `crux test` / fuzz dirs keep
  dev / release (debt).
- D-C313 Undeclared feature names (manifest request, `dep/feature`, CLI) are echoed after the spelling check;
  only bound / shape failures stay silent.

## Implementation notes (branch `h5`, 2026-11-24)
- Done H5.0 (spec 16 rules 1/2/5, TARGETS.md table), H5.1, H5.3b compiler side, H5.4, H5.4b, H5.3a slice 1.
- Tree: `TargetPredicate` gained `kind` + `children` (recursive) instead of the flat node vector; the 12
  `target_conditions` lists stay. Parser `condition_term` / `condition_leaf`; `evaluate` / `condition_text`
  / `annotation_text` in `src/target.cpp` (doc JSON + LSP hover use them).
- `BuildConfig` (target, profile chain, features, declared set) lives on `Program::build`; `select_target`
  takes it (target-only overload = dev, nothing declared: LSP / analysis sessions).
- Cache: a non-default profile chain or feature set appends `build=profile:..;features:..` to the option key
  (CGU keys + no-op manifest, cruxc and the crux driver alike); defaults keep old keys. Coarse: a toggle
  rebuilds every CGU (per-unit `condition_inputs`, `crux-cgu-4` = slice 2).
- Blocks + arms: one site list on `Module` (`condition_blocks`, inner first) so emptying an outer block never
  leaves a dangling inner site. Variants: inactive ones stay in place (`Variant::inactive`, payload cleared)
  -> discriminants unchanged with no lowering change; `variant_named` reports E0100 naming the condition;
  exhaustiveness counts active variants; `gated_arm` compares sorted annotation texts (E0122).
- Dogfood: `stdlib/std/sys/posix.cx` errno / clear_errno = one body each with os blocks (Windows twins gone).
- Size: hello `--release` 158208 B before and after (Windows x64).
- H5.2 (branch `sa-8`): no `TargetConfig` struct; `BuildConfig` gained `cpu` + `target_feature_changes`
  (one config object already on `Program::build`, keyed by `build_conditions_key` -> `cpu:..;target-features:..`).
  Table = `cpu_rows` / `feature_rows` in `src/target.cpp` (no new file): x86-64 v1-v4, aarch64 `generic` /
  `apple-m1`, 37 x86 + 9 aarch64 features, one-step implications closed transitively; `-x` also drops what
  implies x. `static_target_features` = the set `@target::feature` tests; `llvm_target_features` = `+set`
  then `-removed`. Default CPU + no changes normalizes to empty -> no attrs, `x86-64` / `""` target machine,
  old keys (hello `--release` 156672 B, unchanged by H5.2). Non-default -> `every_function` strings
  `target-cpu` / `target-features` (both sinks; sink check covers it). Errors: cruxc `E0005`, crux `PKG0001`
  (design said E0816 = sanitizer code). `[target.<alias>]` values never echoed; not lock inputs (build only).
  Not done: `native` (D-H5.4 host query) -> hardening-debt.

### H5.3a slice 2 (branch `h5-3a2`, 2026-11-24)
- Manifest: `[features]` entries `feature` | `dep/feature` (dep = `[dependencies]` key, `valid_alias`; one `/`);
  requirement `features = [..]` (<= 1024 names) + `default_features = <bool>`. `Dependency` gained both.
  Declaration digest gains `features` (table) / requirement `features` + `default_features` only when set.
- `resolve_features(graph, FeatureRequest)` (`src/project.hpp`): worklist of (package, feature) over sets;
  defaults requested once per package (root unless `--no-default-features`, each requirement unless
  `default_features = false`); `default` entries resolve like feature entries. Undeclared name -> PKG0001 naming
  the package + the (spelling-checked) name.
- Lock 2: `lock_format_version` + `check_lock_format` (`src/project.cpp`); `locked_graph` writes `features`
  (sorted default resolution) per package with any; `locked_selection` accepts the field, bounds it (array,
  <= 1024, `valid_build_name`; PKG0007, no echo) and the existing `data != locked_graph(graph)` check rejects a
  hand-edited set. Lane A (r6a-9e3) adds `[[c_import]]` rows to the same file without a bump: merge keeps
  both (one bump = this one). `examples/packages/vortex-packer/crux.lock` bumped by hand (no features).
- Plan 2 (`source_plan(graph, sets, profiles)`): per package `declared_features` + `features`, top-level
  `profiles` (custom chain only). cruxc (`src/source_plan.cpp`): schema 2 only, `profiles` 1..2 names ending in
  dev / release, per-package lists <= 1024 sorted unique spellings, `features` subset of declared.
  `BuildConfig::packages` + `for_package(id)`: the loader selects each module with its package's sets (a
  package the plan lacks, e.g. std: none, all checked).
- Keys: `target_config_key` (cpu / target features: option key, slot, every CGU) split from
  `build_conditions_key` (profile / features: plan-less cruxc no-op only, `request.conditions`). `select_target`
  records `Module::condition_inputs` in the E0804 walk; `cgu_keys` hashes them per unit when non-empty.
  Domains `crux-cgu-4`, `crux-input-4` (+ `conditions=`).
- Test graph (app -> lib, app -> mid -> lib): root-only `gpu` toggle -> 1 CGU built, 2 reused.
- Size: hello `--release` 155136 B before (sa-8 build) and after (Windows x64).
- Security review (manifest + lock + plan = untrusted / persisted): every new count bounded at parse
  (features / requirement list / lock row / plan list 1024; profile chain 2), names spelling-checked before
  use (64 bytes, one `/` level), bound + shape errors never echo the value (tests: 9 manifest, 4 lock rows,
  format 1), lock values cross-checked against the manifest resolution, resolution terminates on cycles (sets),
  no new path / file access. Plan fields come from crux but are re-checked by cruxc (same bounds).
- Left: `c enum` gated members. H5.5 done (section below). H5.3a done (slice 2 below).

### H5.5 phase end (branch `g2-c`, 2026-11-25)
- Security review (manifest `[features]`, `[profile.*]`, `[target.*]`, dependency `features`, lock rows):
  every count bounded at parse (features / entry lists / profiles 1024, target feature changes 256, lock rows
  1024), names spelling-checked before use, values never echoed. Finding fixed: four diagnostics echoed a raw
  untrusted key (unknown manifest section, unknown dependency field, invalid dependency key, unknown lock key):
  a quoted TOML key can hold terminal escapes / megabytes -> `shown_key` (`src/project.cpp`) shows only <= 64
  bytes of printable ASCII, else a fixed placeholder. Test `test_h55_manifest_bounds_and_hostile_keys` (each
  bound one past = PKG0001, at bound = accepted, escape / overlong keys never echoed; old crux echoed `\u001b`).
- Fuzz corpus: `tests/fuzz/config/seed-manifest-features` (features, custom + built-in profiles, target cpu /
  features / libraries) + `refuse-hostile-keys` (fuzz-replay-config).
- Formatter: `tests/formatter/conditions.{input,expected}.cx` (combinators, block statements, gated variants,
  gated arms); C++ and fmt-cx engines agree byte for byte. Grammars: same file is in the editor-grammars gate
  corpus (`tests/formatter/*.cx`). LSP: `test_inactive_blocks_variants_arms` (inactive-target hints on block,
  variant, arm lines; none on the active target).
- Manual 12-targets: the "cannot carry conditions" bullet was stale (blocks / variants / arms can); new section
  "Combining conditions, blocks, variants and arms" (doctested).

