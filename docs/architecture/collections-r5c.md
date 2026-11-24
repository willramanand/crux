# R5c-R5e General collections, slice algorithms, iteration, collection literals

Status: step 0 plan (planner 2026-11-23). Roadmap `ROADMAP.md` R5 row "Map/Set ... new phase R5c" (`:1029-1032`).
User ask 2026-11-23: "when do we get maps, sets and other general data structures?" + Guava / C# 12 model (approved
adaptations = D-R5c.1-8 DECIDED) + "every collection super fast + smooth" (bar below, D-R5c.9 DECIDED). Not redone
here: R5.10a Hash, R5.10b Map, R5.10c Set, R5.11 Store, R5.12 bytes (the bar applies to them too, D-R5c.9).

## Problem
- Std collections today = `ArrayList<T>` (`stdlib/std/collection.cx:36`), `String`, `Arena`, `Shared`. `std::slice`
  = `swap`, `copy_from`, `fill`, `copy_within` only. No sort, search, deque, heap, ordered map, bit set, inline list,
  iterator chains, collection literals. ArrayList perf bench was deferred at R5.4b (ROADMAP `:1002`).
- Std cannot put methods on built-in types: view methods are a compiler table (`array_method`
  `src/checker.cpp:7542-7579`: `len`, `slice`, `as_ptr`). `find_method` `:5943` reaches non-struct types only through
  conformance statements (`impl_target` `:5955`), hence the D827 free fns.
- A method cannot bound its owner's `T` (friction-log 2026-11-23 R5.4a; E0419 `:13074` / `:14670`). There is no
  conditional conformance (spec §11 "later addition"), so list `==` is the free fn `collection::equal`
  (`collection.cx:322`, D835).
- Container header cost: `ArrayList` = {ptr, count, room, `AllocRef` 2 words} = 40 B vs Rust `Vec` / `std::vector`
  24 B (D950). This matters for nested containers (`Map<K, ArrayList<V>>`).
- Already there: `ops::Order` + `Ordering` (`stdlib/std/ops.cx:127`), built-in integer `Order`, closures + `Fn`
  bounds (R4d), `const N` on types (D484), V0 `params`.
- Missing pieces this plan depends on: L1 `Iterator`, L2 tuples, L7 default bodies, DF.3b s2 (`Fn..` implies
  `ref`), DF.3c `split_first` / `split_at`, DF.5a/b (const params in bodies / methods), H7.1 popcount / ctz.

## Approach
- Std written in Crux; compiler work only in R5c.1 (sealed built-in methods, bounded members, conditional
  conformance, misuse hints) and R5d.2 (collection expressions). Every container keeps the R5a conventions:
  `AllocRef` field, `.new()` = Heap, `.using(a)`, plain growth stops with P0009 on OOM (D830), a `try_` twin
  `fails AllocError`, `testing::Failing` k-sweep + `Counting` leak check, ASan, O0 / O2 on Win + Linux.
- Borrowing: `iter()` / `range()` / `drain()` return `ref struct`s holding a loan on the container. Items are
  `&T from self.<field>` (DF.3b: not lending). Mutating while an iterator lives = E0202 with a fix hint (X2).
  `iter_mut` goes through the DF.3c split. Leaking a `Drain` is safe: length is set before the first yield.
- Algorithms are written once on `Slice<T>` / `SliceMut<T>` as sealed std methods (D-R5c.10). Containers expose
  views (`list.as_mut_slice().sort()`; D955: no Deref, no forwarding).
- Code bloat (C1): each container keeps a non-generic core over erased {size, align} (grow / realloc / memmove /
  B-tree node alloc; Rust `RawVec` inner shape). Only element-typed code is instantiated per T / K / V.
- Panics abort (spec §8): the sort / B-tree ports need no unwind guards (simpler than Rust, same algorithms).
- Ports keep upstream notices: Rust core sort (MIT / Apache-2.0), pdqsort (zlib); absl btree / Swiss = design
  reference only (Apache-2.0). Notice header per file + std-standards.md supply-chain row.
- Names follow Rust / C# where the meaning matches; never `Vec`; `Map` stays the hash map.

## Perf + DX bar (every structure step; each step's `Bar:` line names refs + numbers; D-R5c.9 DECIDED)
- P1 throughput: `scripts/bench_collections.py` (R5.10c creates it, else R5c.2 does), paired interleaved runs, quiet
  host (memory `shared-bench-host`).
  - Inputs: sizes 8 / 64 / 10^3 / 10^5 / 10^7; element types u32, u64, 32 B struct, String.
  - Refs: `benchmarks/collections/` twins = Rust project with pinned `Cargo.lock` (std, hashbrown, bitvec, smallvec,
    arrayvec) and C++ twins (MSVC STL via clang++ Win, libstdc++ via g++ WSL). absl / pdqsort sources are fetched
    pinned to `C:\repos\tmp\bench-ref\` (bench-only, no system install); libc++ via clang 18 in WSL (`clang++ -stdlib=libc++`, user installed 2026-11-23).
  - Target <= 1.00x the best ref median. A miss = named cause in `docs/PERFORMANCE.md` + a follow-up ROADMAP row.
- P2 O2 codegen (`scripts/ir_snapshot.py`):
  - Bounds checks hoisted out of `for` / iterator loops; no calls in hot loops except the allocator on growth paths.
  - Closure / iterator chains = hand loop: no indirect calls, bench within 5%.
- P3 allocations: `Counting` per op script == ref twin (counting global allocator). Growth policy stated in the
  module doc (ArrayList D830: max(len + n, 2 * cap, 4)).
- P4 memory: header `size_of` + bytes per element (Counting peak / len at 10^3, 10^6) vs ref; diffs named (AllocRef
  +16 B header, D950).
- P5 layout: contiguous / node-blocked as the ref does (B-tree keys apart from values, ring no chunk map); layout
  written in the module doc.
- P6 small-size fast path: rows n = 0 / 1 / 8 / 16 each meet P1 (insertion sort <= 20, InlineList / SmallList inline,
  FrozenMap <= 8 linear scan).
- X1 manual: `docs/manual/19-collections.md` section with doctested common tasks (`tests/test_doc_examples_std.py`),
  Crux / Rust / Go each, Crux <= 1.2x Rust lines (rule 9(a)).
- X2 misuse diagnostics (machinery R5c.1, a pinned-text test per structure):
  - Iterator invalidation = E0202 + note naming the live borrow ("`iter()` at L:C borrows `xs`") + a fix naming the
    method (`retain`, `drain`, `extend` after the loop, index loop).
  - Missing bound = E0414 + hint "add `struct X impl ops::Order` + `fn X.compare`" (Hash / Eq alike; Crux has no
    derive).
- X3 LSP: hover + completion show `///` docs + signature for every pub method (`tests/test_lsp.py` row).
- X4 debugger: natvis + lldb + gdb views (`runtime/debug/crux.natvis`, `crux_lldb.py`, `crux_gdb.py`), a
  `tests/test_debugger.py` case (like R5.4c / R5.5c).
- X5 names: one table = `len`, `is_empty`, `get`, `get_mut`, `insert`, `remove`, `contains`, `iter`, `iter_mut`,
  `clear`, `reserve`, `drain`, `retain`, `extend`, `try_*`. `tests/std_collections/test_names.py` checks every
  container exports the rows that apply, with identical signatures shape.
- C1 code size: object bytes added per new instance (each K / V pair) vs Rust twin rlib + C++ object.
  Target <= ref.
- C2 compile time: 100-instance generated project (`scripts/bench_generics.py` shape), CPU ratio vs mono twin
  <= G9 budget (D739); phase_bench G9 no regression.

## File map
- Compiler (R5c.1): `src/checker.cpp:5943` `find_method` (sealed std methods on `Slice` / `SliceMut` /
  `StringView` / ints / floats), `:7542` `array_method` (built-ins win; no shadowing), `:13074` + `:14670` E0419
  (re-spelled owner only to add bounds), `:1682` `builtin_operator_conformance`, conformance registry (conditional),
  E0202 / E0414 notes (`src/borrowing.cpp`, checker), module-interface hash, `src/lsp/` hover / completion.
- Compiler (R5d.2): `src/parser.cpp:1994` `[` literal (+ `..e`, `k: v`), `src/checker.cpp:10140` ArrayLiteral typing,
  `src/lowering/expressions.cpp`, loop warning; `tools/fmt-cx/*.cx` + C++ formatter, `editors/tree-sitter-crux`
  (Zed re-pin), `editors/vscode`.
- Std: `stdlib/std/slice.cx` -> facade (D834) over `slice/{search,sort,iter}.cx`; `stdlib/std/ops.cx`
  (`Ordering.reverse / then / then_with`, `Reverse<T>`, `min / max / clamp`); new `stdlib/std/iter.cx`;
  `stdlib/std/collection.cx` -> facade over `collection/{raw,array_list,deque,binary_heap,inline_list,small_list,
  bit_set,ordered_map,ordered_set,frozen,multi}.cx` (`raw` = erased core, C1; user paths flat, D967; cache keys hit
  leaves, D833).
- Tests: `tests/test_compiler.py` (language + diagnostic text), `tests/std_collections/` (Crux programs, digest vs
  twins, `test_names.py`), `benchmarks/collections/{rust,cpp}/`, `tests/test_sanitizers.py`,
  `tests/fuzz/regressions/` seeds, `tests/test_debugger.py`, `tests/test_lsp.py`.
- Docs: spec §11 (bounded members, conditional conformance, sealed built-in methods), §4 / §10 (collection
  expressions); manual ch 19 + ch 11; `docs/std-index.md`; `docs/PERFORMANCE.md` "R5c" / "R5d".

## Steps
[S] = fully written down, [O] = judgement. {G1} = first Rhift use (the G1 triangle strictly needs none: R5-1/3/4 met
at R5.7; record paths want InlineList + sort). {G2} = Rhift G2 (retire queue, frame-graph sets). {S2} = self-hosted
compiler. Order: R5c before G1, R5d before S2 (may run beside G1), R5e after G1 (D-R5c.19). Every step: `Bar:`
line + O0 / O2 Win + Linux + ASan + Failing sweep on `try_` + drop log.

### R5c - language seam, slice algorithms, core containers (8 steps)
- R5c.1 [O] {G1} [L] Language seam (slices a / b / c):
  - (a) Sealed std methods on built-in types (D-R5c.10).
  - (b) Bounded members `fn SliceMut<T: ops::Order>.sort(self: Self)` + conditional conformance
    `ArrayList<T: ops::Eq> impl ops::Eq;` (D-R5c.11; D835 closed).
  - (c) X2 notes / hints.
  - Shared with S1.9b (StringView / `Slice<T: Eq>` helpers): whichever lands first builds it. Deps: none.
  - Check: user `fn Slice.m` -> E0415; bounded member without its bound -> E0414 + hint text; `a == b` on lists; grep
    0 `collection::equal`; `CRUX_INTERNAL_RECHECK_INSTANCES=1` clean; LSP lists sealed methods; a bound edit rekeys
    importers; tests fail on old code.
  - Bar: C2 (checker time on a 10k-call bounded-member project <= +2% vs main); X2 text pinned.
- R5c.2 [O] {G1} Slice + Order basics + ArrayList perf debt:
  - Searching: `reverse`, `rotate_left/right`, `contains`, `ends_with`, `rfind`, `position(pred)`,
    `binary_search(_by, _by_key): Search`, `partition_point`, `first` / `last` (`starts_with` / `find` / `eq` from
    S1.9b if landed).
  - Iterators: `iter` / `iter_mut`, `chunks`, `chunks_exact`, `windows`, `split(pred)` (`chunks_mut` = GE.1 a2).
  - Order: `ops` helpers, `f32` / `f64` `.total_compare`, lexicographic `Slice<T: Order> impl Order`.
  - ArrayList: `retain`, `dedup(_by_key)`, `drain(a..b)`, `split_off`, `append`.
  - Deps R5c.1, L1, DF.3b s2, DF.3c.
  - Check: 10^5 seeded ops, digest == Rust twin; edge vectors (empty, len 1, rotate 0 / len, `chunks(0)` -> P0009);
    push while `iter()` lives -> E0202 + hint.
  - Bar:
    - P1: ArrayList push / pop / index / extend / retain vs Rust `Vec` + `std::vector`; binary_search vs Rust; `iter`
      / `windows` sum vs Rust iterator.
    - P2: `for (x in xs.iter())` = index loop, one hoisted bounds check.
    - P3: 0 allocs in slice ops; P4: ArrayList 40 B vs 24 B named (D950, follow-up D-R5c.20); X1, X3, X5; C1.
- R5c.3 [O] {G1} Sort family (D-R5c.12):
  - API: `sort` / `try_sort` (driftsort), `sort_unstable(_by, _by_key)` (ipnsort), `sort_by(F: Fn(&T, &T):
    Ordering)`, `sort_by_key<K: Order>(F: Fn(&T): K)`, `select_nth_unstable(_by)`, `is_sorted(_by)`. Deps 2.
  - Check: stability vectors; all permutations n <= 8; patterns (sorted, reversed, sawtooth, organ pipe, few-unique,
    random) to 10^7 vs Rust (stable = same order; unstable = sorted + same multiset).
  - Check: inconsistent-comparator fuzz (seeded 10^7) -> no ASan hit, multiset kept.
  - Bar:
    - P1 vs Rust `sort` / `sort_unstable` + pdqsort + C++ `std::sort` / `stable_sort` (u32, u64, String, 32 B
      struct).
    - P2: comparator closure inlined (no call in partition loop).
    - P3: unstable 0 allocs, stable <= 1 alloc of <= n/2 elements (Rust driftsort rule).
    - P6: n <= 20 path; X1; C1: one instance per (T, comparator), size <= Rust twin.
- R5c.4 [O] {G2} `Deque<T>` ring (D-R5c.13):
  - API: `push_front/back`, `pop_front/back`, `front/back(_mut)`, `get(_mut)`, index, `iter` / `iter_mut` /
    `drain`, `as_slices(): (Slice<T>, Slice<T>)`, `make_contiguous`, `reserve` / `try_*`, `rotate`, `clear`,
    `contains`. Deps 2, L2.
  - Check: 10^5-op model == Rust `VecDeque` twin at every wrap position.
  - Bar:
    - P1 vs `VecDeque` + `std::deque` (queue, stack, random index, iterate).
    - P2: index = one mask-free wrap compare, no div.
    - P3 == VecDeque growth; P4 bytes/elem == VecDeque; X1-X5; C1.
- R5c.5 [O] `BinaryHeap<T: Order>` max-heap + `ops::Reverse<T>` (D-R5c.14):
  - API: `push`, `pop`, `peek`, `replace_top`, `push_pop`, `from(move list)` O(n), `into_sorted`, `drain`, `iter`,
    `len`, `clear`, `reserve`. Deps 2, 3.
  - Check: heap invariant per op vs Rust twin; heapify compares <= 2n.
  - Bar:
    - P1 vs Rust `BinaryHeap` + `std::priority_queue` (push / pop 10^6, Dijkstra kernel).
    - P2: sift loop = hole technique (Rust), no swaps; P3; X1-X5; C1.
- R5c.6 [O] {G1} `InlineList<T, const N: usize>`: fixed capacity, never allocates (D-R5c.15). Deps DF.5a/b, 2.
  - Check: full `push` -> P0009, `try_push` fails `Full`; drop order; `size_of` vectors.
  - Bar:
    - P1 vs arrayvec + C++26 `inplace_vector`-shape twin.
    - P2: IR has no allocator symbol, push = store + inc.
    - P3 = 0; P4 header = N * size_of T + one `u32` or `usize` (smallest fitting N, arrayvec rule); X1-X5.
    - C1: per-N instance size vs arrayvec.
- R5c.7 [O] {G2} `BitSet` (growable) + `FixedBitSet<const BITS: usize>` (D-R5c.16). Deps 2, H7.1 optional.
  - Check: bits 0 / 63 / 64 / N-1; model vs Rust `Vec<u64>` twin; ascending iteration.
  - Bar:
    - P1 vs bitvec + fixedbitset + `std::bitset` / `vector<bool>` (insert, contains, count, union, iter).
    - P2: count = popcnt per word, union autovectorizes; P4 = 1 bit / elem + header; X1-X5.
- R5c.8 [O] R5c phase end: `scripts/phase_end.ps1` gates, security review (below), bar re-run on tip (PERFORMANCE.md
  "R5c" table: every P / C row met or named + row), X1 corpus re-score, capabilities `slice_algorithms` /
  `conditional_conformance`, phase_bench, patch bump.

### R5d - iteration, collection expressions, ordered + frozen, Map ergonomics (8 steps)
- R5d.1 [O] `std::iter` adaptors (D-R5c.4): `Iterator` default bodies (L7) `map`, `filter`, `enumerate`, `zip`,
  `take`, `skip`, `take_while`, `chain`, `rev` (`DoubleEnded.next_back`), `fold`, `count`, `any`, `all`, `find`,
  `min` / `max(_by)`. Deps L1, L7, DF.3b s2.
  - Check: borrowing closure in an adaptor -> ref struct rules.
  - Bar:
    - P2: O2 IR of `iter().filter(f).map(g)` sum == hand `while` loop (same blocks, no indirect call); P1 within 5%
      of hand loop and Rust chain.
    - C1 / C2: 4-deep chain instance bytes + check time vs Rust twin; X1, X3.
- R5d.2 [O] [L] Collection expressions (D-R5c.1). Deps R5c.4-7, R5d.1, L2.
  - Check: const duplicate key -> error; `try [..]` under Failing -> AllocError; literal in a loop -> warning + fix
    (fail on old); InlineList > N -> error; no expected type -> E0103-style; fmt idempotent (C++ + fmt-cx corpus
    diff 0), tree-sitter corpus.
  - Bar:
    - P3: exactly 1 alloc per allocating literal (C# / hand `with_capacity` parity).
    - P2: lowering = `with_capacity` + stores (no per-element growth check).
    - X2: misuse texts; X3 hover names the target and allocator.
- R5d.3 [O] {S2} `OrderedMap<K: Order, V>` B-tree core (D-R5c.17):
  - API: `insert`, `get(_mut)`, `remove`, `contains`, `len`, `iter` (in order), `first` / `last`, `pop_first` /
    `pop_last`, `clear`. Deps R5c.2, L1.
  - Check: 10^6 seeded ops, digest every 1k ops == Rust `BTreeMap` twin; test-only `check_invariants()`; Failing at
    a split -> map unchanged.
  - Bar:
    - P1 vs `BTreeMap` + absl `btree_map` + `std::map` (insert, lookup hit / miss, iterate, remove).
    - P4 bytes / entry vs `BTreeMap`; P5 keys apart from values per node.
    - X1-X5; C1: node code erased over {key size, value size} where it pays.
- R5d.4 [O] {S2} `range(Bound, Bound)`, `OrderedSet<K>`, set algebra for `Set` + `OrderedSet` (`union`,
  `intersection`, `difference`, `symmetric_difference` iterators, `is_subset` / `is_superset` / `is_disjoint`).
  Deps 3, R5.10c.
  - Check: every Bound combination incl. empty; lower > upper -> P0009; algebra vs Rust twin.
  - Bar:
    - P1 range scan + algebra vs `BTreeSet` / `HashSet` + absl.
    - P3: iterators 0 allocs; X1-X5.
- R5d.5 [O] {S2} Lookup + bulk on `Map` + `OrderedMap` (D-R5c.3): `entry(k)` (`or_insert`, `or_insert_with`,
  `and_modify`, `insert`, `remove`, `try_or_insert*`), `get_or`, `retain`, `drain`, `extend`. Deps R5.10b, 3.
  - Check: grow inside `or_insert` keeps the slot right (model); live `Entry` blocks map use (E0202 + hint); drain
    dropped mid-way -> no double drop.
  - Bar:
    - P1: word-count kernel (`entry().or_insert(0) += 1`) vs hashbrown entry + absl `try_emplace`.
    - P2: 1 hash per entry op (counting Hasher); X1, X2, X5.
- R5d.6 [O] {S2} `SmallList<T, const N>` (inline, spills to `AllocRef`; LLVM SmallVector / absl InlinedVector
  shape). Deps R5c.6.
  - Check: model vs ArrayList.
  - Bar:
    - P1 vs smallvec + `llvm::SmallVector` (`third_party/llvm`) + absl InlinedVector.
    - P3: 0 allocs <= N, 1 at spill; P4 header vs smallvec; P6; X1-X5; C1.
- R5d.7 [O] `.freeze()` -> `FrozenList<T>`, `FrozenSet<K>`, `FrozenMap<K, V>` (D-R5c.2). Deps R5.10b/c, 5.
  - Check: lookups == source map on 10^6 seeded sets; hostile key sets -> bounded build (fallback, test);
    `Shared<FrozenMap>` read via two holders.
  - Bar:
    - P1: lookup >= 1.3x faster than `Map` on hits and >= absl `flat_hash_map` (else named cause); build cost
      recorded.
    - P4 <= Map bytes / entry; P6 <= 8 linear; X1-X5.
- R5d.8 [O] R5d phase end: gates, security review, bar table "R5d", X1 re-score, capabilities `collection_literals`
  / `iterator_adaptors` / `ordered_collections` / `frozen_collections`, phase_bench, patch bump.

### R5e - Guava extras (after G1, low priority; refresh before starting; bar applies)
- R5e.1 [O] `MultiMap<K, V>` (Map<K, ArrayList<V>> + entry; `get(&k): Slice<V>` empty when absent). Check: model.
  - Bar: P1 vs `HashMap<K, Vec<V>>` + entry twin; P3 no extra allocs vs twin; X1-X5.
- R5e.2 [O] `MultiSet<K>` (`add(k, n)`, `count`, `remove`, `most_common(n)`). Check: model + order vectors.
  - Bar: P1 vs Rust counting-map twin; X1-X5.
- R5e.3 [O] `BiMap<K, V>` (two maps; duplicate value -> P0009 / `try_insert`). Check: inverse consistent per op.
  - Bar: P1 vs two-map twin; P4 = two maps, no more; X1-X5.
- R5e.4 [O] `Table<R, C, V>` (`Map<(R, C), V>` + row / column views). Check: model; live view blocks insert (E0202).
  - Bar: P1 vs tuple-key hashbrown twin; X1-X5.
- R5e.5 [O] phase end: gates, security review, bar table, manual, bump.

## Verification
- Tiers per memory `test-tiers`. Differential twins on one seeded stream, digest equality. Guards fail on old code.
- Fuzz: seeded op-sequence differentials (10^6-10^7) + `tests/fuzz/regressions` seeds. libFuzzer harnesses are C++
  only (R5.5b note), so a Crux std libFuzzer entry is debt for HX.
- Bar evidence = `docs/PERFORMANCE.md` tables per phase (P1-P6, C1-C2 rows); link size unchanged
  (`tests/vendor/test_link_size.py`).

## Bump + security
- Formats: R5c.1 bumps the module-interface hash tag (next free `crux-deep-N`) and adds `crux api` manifest entries
  (additive, no schema bump). R5d.2 changes grammar only (Zed re-pin). Capabilities additive (`src/main.cpp:107`).
  Patch bump at R5c.8, R5d.8, R5e.5.
- R5c.8 review covers:
  - Sort unsafe moves under an inconsistent comparator; Deque wrap / capacity overflow; InlineList bounds.
  - BitSet index -> word overflow; erased `raw` core size / align math; spoofed sealed module -> E0415.
- R5d.8 review covers:
  - B-tree node unsafe ops; an inconsistent `Order` (no UB); entry slot after growth; drain leak.
  - Literal size sum (checked); frozen perfect-hash build on untrusted keys (bounded time, seeded, HashDoS).
- Each mitigation gets one named test.

## Calls (D-R5c.1-9 DECIDED by user 2026-11-23; D-R5c.10+ = planner defaults, user may overrule; [L] = language)
- D-R5c.1 [L] DECIDED: C# 12 collection expressions `[1, 2, ..xs]`, map form `["a": 1]`, target-typed.
  - The target type shows the allocation; it uses that type's default (Heap, D952). One sized allocation (n =
    constants + Σ spread lengths, checked add).
  - `try [..]` lowers to the `try_` path; without `try`, OOM stops with P0009.
  - An allocating literal in a loop body = warning + fix "hoist + `clear()` + `extend`". Non-allocating targets
    (arrays, InlineList, FixedBitSet, Simd) are exempt.
  - Targets = sealed std list; a user-type protocol comes later (rule 6).
  - `..view` copies (`T: Copy`); `..move c` drains; `..iter` grows (= collect). Duplicate keys: constant -> error,
    runtime -> later wins.
  - Custom allocator: `X.using(a)` + `extend`.
- D-R5c.2 DECIDED: `.freeze()` (consumes; `try_freeze`; same AllocRef) -> `FrozenList` (exact block), `FrozenSet` /
  `FrozenMap`.
  - Layout: minimal perfect hash (PtrHash-class pilots over keyed SipHash13, bounded seed retry, then a displacement
    fallback); <= 8 keys linear.
  - Read-only `get` / `get_or` / `contains` / `len` / `iter`. Sharing = `Shared<FrozenMap>`; `Share` after H4.1.
- D-R5c.3 DECIDED: `get(&k): &V?` + `if let` (no TryGetValue out-param); `get_or(&k, default: V): V` for `V: Copy`
  (bounded member); non-Copy uses `?? &fallback`.
  - Entry = get-or-add with one hash: `entry(k): Entry from self` is a `ref struct` (`ref enum` R4-13 pending).
- D-R5c.4 DECIDED: lazy `map` / `filter` chains as `Iterator` default bodies, zero cost by P2.
  - Adaptor types `iter::{Mapped, Filtered, Zipped, ...}` (no clash with `collection::Map`). Collect = `[..it]`.
- D-R5c.5 DECIDED: no `ImmutableList` / `ImmutableMap` (`let` + `&Map` are read-only). Copy-of =
  `[..xs.as_slice()]`.
- D-R5c.6 DECIDED: no builders (containers + literals, then `.freeze()`).
- D-R5c.7 DECIDED: MultiMap / MultiSet / BiMap / Table = R5e, after G1, low priority.
- D-R5c.8 DECIDED: no `of(params ..)` factories (literals = one way).
- D-R5c.9 DECIDED: Perf + DX bar per structure step, not a later phase; applies to R5.10b / R5.10c too.
  - The lead amends their checks: refs absl `flat_hash_map` + hashbrown, P2-P6, X1-X5, C1-C2.
- D-R5c.10 [L] Sealed std methods on built-in types (`Slice`, `SliceMut`, `StringView`, ints, floats), only from
  shipped std units, recognized by path (D838 style); user code -> E0415; built-in table names not redefinable.
  Alt: free fns (D827).
- D-R5c.11 [L] Bounded members: re-spelling owner params is legal only to add bounds (all params, in order, same
  names), else E0419. Same spelling as conditional conformance `ArrayList<T: Eq> impl Eq;`.
  Alt: `where` (spec excludes).
- D-R5c.12 Stable `sort()` scratch: 4 KiB on the stack, then Heap <= n/2 (Rust); `try_sort`, `sort_in(a)`;
  `sort_unstable` never allocates.
  - An inconsistent comparator never causes UB (order unspecified, elements kept, may stop with P0009).
  - Alt: alloc-free stable block sort as `sort` (~1.5x slower, fails P1).
- D-R5c.13 `Deque` = contiguous ring, any capacity (Rust `VecDeque` >= 1.67); not a C++ chunked deque (stable
  addresses = `Store`).
- D-R5c.14 `binary_search` -> `Search { found { index }, missing { insert_at } }` (not-found is not an error).
  BinaryHeap: max + `Reverse<T>`; no PeekMut (`replace_top` / `push_pop`).
- D-R5c.15 `InlineList` = fixed capacity (arrayvec); `try_push` fails `Full` and drops the value (D830). The spilling
  form = `SmallList` (R5d.6).
- D-R5c.16 `FixedBitSet<const BITS>` stores `u64[(BITS + 63) / 64]` if DF.5 allows, else a words param; popcount /
  ctz via H7.1, portable loop until then (named P1 cause).
- D-R5c.17 B-tree = Rust shape (B = 6, <= 11 keys / node, linear in-node search); absl byte-sized nodes if P1 misses
  absl. Ranges = `range(Bound<&K>, Bound<&K>)` (`ops::Range` is integer-only, D628).
- D-R5c.18 Map-like items = R5.10b shape (tuple `(&K, &V)` after L2); `iter_rev()` on Deque / OrderedMap until
  `rev()` (R5d.1).
- D-R5c.19 Placement: R5c before G1; R5d before S2, may run beside G1; R5e after G1.
  Alt: everything before G1 (ROADMAP wording; about 8 more steps ahead of G1).
- D-R5c.20 Proposal (R5c.8 decides): shrink `AllocRef` to 1 word (vtable in the `Shared` block header; Heap =
  null), so ArrayList goes from 40 B to 32 B (P4 gap to `Vec`'s 24 B named). Alt: keep 2 words (D950 as is).

## Implementation notes

### R5c.1 slice a (branch r5c-1, D-C292)
- Sealed std methods on built-in types: `adopt_owner_generics` gives `fn Slice.m` / `fn SliceMut.m` the
  element param `T` and replaces `Self` by the parser's view spelling (reference to `T[]`); scalar owners
  (ints, floats, `StringView`) replace `Self` by the type. The signature pass sets `Function::sealed_builtin`
  + `method_type` = self's type with references stripped; a non-std unit -> E0415, a built-in accessor name
  (`len`, `slice`, `as_ptr`, `as_mut_ptr`, `bytes`, `byte_len`) -> E0101. `Checker::sealed_method` answers
  `v.m()` before the struct lookup; `generic_call` binds `T` from the receiver (D476 path).
- D-C292 (planner default, user may overrule): sealed methods answer from any loaded std unit (the module
  holding them must be imported somewhere, e.g. `import std::slice`), not an always-on prelude; `Slice` and
  `SliceMut` owners share one name space (first match wins; mutability is checked as the receiver argument).
- First methods: `Slice.is_empty` / `first` / `last`, `SliceMut.swap` / `reverse` (`stdlib/std/slice.cx`).
- Not done (slice 2): (b) bounded members + conditional conformance, (c) X2 notes / hints, sized-array receiver
  auto-view (friction-log 2026-11-24 R5c.1), S1.9b free fn flip, LSP sealed listing, rekey + recheck checks, C2.

### R5c.1 slice 2 (branch r5c-1b, D-C293)
- Slice a nits: `Program::sealed_methods` (name -> sealed fns, filled by the signature pass) replaces the
  per-call scan; precedence = sealed before conformance / enum methods, a scalar sealed method sharing a
  conformance method's name is E0416 at the call; receiver / loan refusals pinned in `test_sealed_builtin_methods`.
- Bounded members (D-R5c.11): the parser reads `fn Owner<T: B>.m` (a `:` at depth 1 of the owner args) into
  `Function::owner_bounds`; `merge_owner_bounds` (in `adopt_owner_generics`) checks all params, in order, same
  names (else E0419) and appends the bounds to the method's owner params, so `generic_call`'s bound loop gives
  E0414 for an instance that misses them. Works on generic structs / enums and sealed views.
- X2 missing-bound hint: `missing_bound_hint` ends E0414 for a struct / enum with
  "; add `struct P impl ops::Eq` and `fn P.eq(..)`" (call bounds and instance bounds).
- S1.9b flip: `Slice<T: ops::Eq>.eq / contains / starts_with / ends_with / find` (value by `&T`, Rust shape).
- Sized-array auto-view: `sealed_method` answers any array; `generic_call` unifies it as its view;
  `receiver()` borrows the array (`&` / `&mut` by owner) and `consume_view`s it.
- Review fix: a bounded member that serves an interface requirement (`struct Box<T> impl I`; a statement cannot name a generic owner) is
  E0419 "a bounded member cannot implement I.m; conditional conformance is R5c.1 slice 3" (`bounded_requirement_fails`):
  a bound dispatch skipped the added bounds (silent accept, late E0901 / E9000 ICE on the body).
- Rekey: `interface_text` prints each pub fn's generic bounds; tag `crux-deep-10` (test fails on old printer).
  `CRUX_INTERNAL_RECHECK_INSTANCES=1` clean on the bounded-member + auto-view probes (manual run, no ctest row).
- D-C293 (planner default, user may overrule): a re-spelled owner head with no bound stays E0419 (one
  spelling, D727); the S1.9b free fns stay beside the methods (fmt-cx + `std::string` call them).
- Left (slice 3): conditional conformance `ArrayList<T: ops::Eq> impl ops::Eq;` (only markers today, H4.1b)
  + `a == b` on lists + grep 0 `collection::equal`; X2 iterator-invalidation note (E0202 naming the live
  `iter()` + fix method); LSP lists sealed / bounded methods (completion on a view); C2 bench (10k-call
  bounded-member project, checker time <= +2% vs main); scalar sealed method + test.

### R5c.1 slice 3 (branch r5c-1c, D-C294)
- Conditional conformance: `Box<T: ops::Eq> impl ops::Eq;` in Box's own module (`conditional_conformance`, from
  register_marker_overrides) turns the bounded statement into a list item of Box (owner set, statement cleared);
  `register_conditions` resolves the head bounds into `Program::conformance_conditions` ((interface, key) ->
  per-param interfaces; root forget erases them). `satisfies_interface` checks an instance's args against them
  (recursive: `ArrayList<ArrayList<i64>>`), so `==`, generic bounds and nested lists all follow.
- `bounded_requirement_fails` now passes a bounded member whose added bounds the head names; else E0419 with
  the conditional spelling ("make the conformance conditional: `Box<T: Copy> impl Show;`").
- std: `ArrayList<T: ops::Eq> impl ops::Eq;` + `fn ArrayList<T: ops::Eq>.eq`; `collection::equal` removed
  (String.eq uses `==`). Scalar sealed methods: `u8.is_ascii_*` / `to_ascii_*` (std::ascii, free fns stay).
- X2: E0202 adds a note when the loan came from `xs.iter()` / `xs.iter_mut()` (`iterator_note`, by source text).
- LSP: member completion on any array / view / scalar lists the sealed std methods (`sealed_members`).
- D-C294 (planner default, user may overrule): a conditional head lives only in the type's own module, names
  every param in order, interface bounds only (marker / closure conditions E0901); a foreign type's
  conditional statement waits.
- Fix on the way: `a == b` on a generic instance (`generic_call` from an operator, `generic_operator`) passes
  `b` as `&b` like the plain operator path (was E0102 "expected &Box<u32>"); a conditional conformance's
  instance missing the head bound is E0414 at the operator.
- fmt agreement: the C++ parser (layout mode only) re-reads a plain `fn Owner<T>.m` owner head as type args
  instead of skipping its tokens, so `crux fmt` keeps it as written, like fmt-cx (layout snippet
  `plain-owner-args`, `conditional-conformance`).
- Left (slice 4): C2 bench (10k-call bounded-member project, checker time <= +2% vs main, host_lease, paired
  CPU time) deferred to R5c phase end (lead 2026-11-24: shared host, timing noisy now); then tick R5c.1.
- Slice 3 nits (fixed on sa-6): Order-requires-Eq (D732) asks `satisfies_interface` for named types too, so a
  conditional `Box<T: ops::Eq> impl ops::Eq` + unconditional Order refuses `<` on `Box<P>` (P not Eq); LSP test
  covers scalar sealed completion (`c.` on a `u8`, std::ascii).

### SA.6 name checks -> declarations (branches sa-6, sa-6b; simplicity audit SA.2 #6, #8-#10)

- Slice 1 (sa-6): `Cell.get` name check gone -> `fn Cell<T: Copy>.get` (call-site Copy bound reads a parameter
  argument's own Copy / Plain bound). Nit (sa-6b): the lost "use replace / into_inner" hint is back as a general
  mechanism: a `/// help: <text>` line in a function's doc block is appended to its unmet-bound message
  (`declared_bound_help`); `T: Plain` accept + `T: Copy`-not-Plain reject rows in `test_cell_get_copy_bounded_param`.
- Slice 3 (sa-6b, D-C296): `std::memory` intrinsics are bodiless `@runtime::builtin` declarations in
  `std::memory::core` (re-exported by the facade); the checker binds a call by the marker on the resolved
  declaration (`declares_builtin`), `is_memory_operation` gone from the checker. Per-op semantics stay compiler
  code (audit **J**). Annotation row `runtime::builtin` (new target `Function`), shipped std only (E0801), no body
  (E0603); parser / checker / borrow / lowering skip the empty body like `extern C fn`. `Uninit.write` (D589
  E0830) keys on the receiver's never-drop marker + a by-value Linear argument, not the name. Test
  `test_runtime_builtin_std_only`. Spec section 16 rule 4 bullet.
- D-C296 (lead call, user may overrule): `@runtime::builtin` = same `runtime` namespace as lane A's planned
  `@runtime::lang_item` (D780); bodiless std decls, binding by declaration, `Uninit` rule = never-drop marker.
- D-C295 (lead call, user may overrule): handler-typed `print`. The handler type is picked by conformance to one
  std marker interface (`fmt::Handler`, also replacing the `std.fmt.Buffer` / `std.io.Printer` names in
  `interpolation_handler`); the parameter type cannot also carry the stream (no const generics, overloads or
  default args), so each print fn declares its stream kind by a `@runtime::` annotation argument on the fn
  (`Printer.to(kind)` protocol). Built in slice 2 (sa-6c).
- Slice 2 (sa-6c, D-C295 build): `pub interface Handler {}` in `std::fmt` (marker); `Buffer` and `io::Printer`
  conform. `interpolation_handler` keys on `satisfies(target, fmt::Handler)` (`handler_marker`), the
  `std.fmt.Buffer` / `std.io.Printer` names are gone. `print_statement` resolves the callee
  (`module_member`), reads `@runtime::print("stdout" | "stdout_line" | "stderr" | "stderr_line")` on its
  declaration (`print_stream`, kind = choice index = `Printer.to` arg) and picks the callee module's one
  `fmt::Handler` conformance (`print_handler_type`; none or two -> plain call); the `print` / `println` /
  `eprint` / `eprintln` leaf list and the `std.io` module check are gone. Hidden alias `$print_homeU` (U = unit
  index) replaces `$io` so a future second print module cannot collide. Annotation row `runtime::print`
  (`Choice` over `print_streams`, target `Function`), shipped std only (E0801); fmt-cx row 12 (`arg_stream`).
  Test `test_runtime_print_std_only` (E0801 user decl, E0802 bad kind); `test_io_print` /
  `test_fmt_buffer_interpolation` unchanged. Spec section 16 rule 4 bullet.
- Left: LSP `memory::` completion still reads the `memory_operations` table (switch to declarations);
  `offset_of<T>()` declared without its `.field` path arg.
- Surviving std-name checks in checker.cpp: `Uninit` / `InteriorMut` struct names (never-drop / interior
  markers), per-op intrinsic dispatch by name (J), `layout_query_name`, `std.atomic` (`Atomic`, `MemoryOrder`,
  fences), `std.fmt.Handler` marker interface name (`handler_marker`, one marker like `Uninit`),
  `std.string.String` text hole (SA.7 Describe), `Arena.create` / `try_create` fresh loan, `memory::replace`
  store-through, `std.ops` Range / Result.
