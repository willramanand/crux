# std::sql perf: match / beat rusqlite (design, 2026-12-04)

Scope: SQLite backend hot paths of `std::sql` (row read, decode, bind, stmt cache, mutex, pool, vendored
SQLite build). ODBC only where shared types change (`Row`, `SqlDecode`). Read-only investigation; no code
changed. Inputs: `sql-design-review.md` (B3, M11, m5, m6, m16, R2, R10), `benchmarks/sql/` twins.

Line refs = `fix/sql-correctness` @ `8d3393125` (tx guards + pool reset; builder still working there:
uncommitted `table.cx` dialect edits, ODBC W APIs / stmt cache = review R6 pending). Design sits on top:
no tx / dialect / ODBC-handle redesign here. ODBC row changes wait for R6 merge.

Re-check vs main `937023703` (fix/sql-correctness merged, R1-R8): cost model 2.1-2.9 unchanged (read /
bind / cache / pool code untouched by the merge); line refs drift by tens of lines -> treat as
approximate; `SqlEncode.to_sql_param` now `fails SqlError` (R8) -> 4.5 sketch updated; ODBC R6 merged
-> S10 unblocked.

## 1. Problem

Bench exists, numbers don't (host noisy). Only data point = reverted run `635891544` (host 5% -> 79% CPU,
spreads to 371%) -> indicative only:

| workload | Crux | rusqlite | Crux / Rust |
|---|---|---|---|
| scan_raw (1M rows -> structs) | 1.32 us | 385 ns | 3.4x slower (quiet smoke run: ~12x) |
| mem_select_pk | 2.17 us | 675 ns | 3.2x |
| mem_insert_bulk | 1.59 us | 580 ns | 2.7x |
| pool_read (4 thr) | 3.65 us | 2.57 us | 1.4x |
| aggregate (SQLite-bound) | 563 ms | 431 ms | 1.3x |
| insert_bulk / select_pk (file) | ~= | ~= | ~1.0-1.15x (I/O hides driver) |

Pattern -> driver overhead dominates wherever SQLite work per row is small (`:memory:`, scans). Cause =
allocation + copy count per cell, not SQLite, not codegen (sec 2.9). Goal: <= 1.0x rusqlite (defaults vs
defaults) on every workload, < 1.0x where Crux can skip work rusqlite does (STATIC binds, MEMSTATUS, no
API_ARMOR, cache hits without rehash/realloc). Public API unchanged; additions zero-cost.

## 2. Current cost model (evidence)

### 2.1 Per-cell read path: `read_current_row` (sqlite.cx:345-411)

Per cell, every row:
- column name: `sqlite3_column_name` -> `cstr_to_string` (sqlite.cx:78-96) = byte loop `push` into fresh
  `ArrayList<u8>` (1 alloc, MIN_CAPACITY 4 -> grows) + `String.from_utf8_lossy` (2nd alloc + copy) ->
  `Row.push` copies again `String.from(name)` (value.cx:226-228, 3rd alloc). Temp freed. **3 allocs + 2
  frees per cell for a name that never changes within the result set.**
- TEXT: byte-by-byte `push` loop (sqlite.cx:368-375); `ArrayList` doubles 4->8->16->32 = 1 alloc + 3
  reallocs for a 24-byte string (array_list.cx:26, 152-173), per-byte capacity check.
- BLOB: same loop (sqlite.cx:395-404); 32 bytes = 1 alloc + 3 reallocs.
- `Row.cells` grows 4 -> 8 for 5 columns (1 alloc + 1 realloc); `rows.push` grows outer list.
- Decode copies again: `String.from_sql` = `String.from(v.view())` (value.cx:510), `SqlBytes.from_sql`
  = new list + copy (value.cx:534-536). Owned `Row` then dropped -> frees everything.

Count, bench row `(id, i, s, r, b)`: ~15 (names) + 4 (text) + 4 (blob) + 2 (cells) + 2 (decode) = **~27
alloc/realloc + ~as many frees per row**; rusqlite `query_map` + `get::<String>` / `get::<Vec<u8>>` = **2**.
At ~20-40 ns per alloc+free pair (system heap, both sides) -> ~0.6-1.0 us/row = the measured gap.

### 2.2 Reflection decode: `decode_row<T>` (value.cx:597-671)

- Field lookup per field per row: `row.find_col(name)` linear scan + `same_sv` (len + `starts_with`)
  (value.cx:250-264, 633) -> O(fields x cols) compares per row (5x5 -> ~15 compares avg).
- `@DenyExtraColumns` check also per row O(cols x fields) (value.cx:601-622).
- Needs a materialized `Row` -> pays all of 2.1 first. `Uninit<T>` + `const for` + offset writes = good
  shape; keep.

### 2.3 Query shapes (conn.cx)

- `query<T>` = `query_rows_sv` (full `ArrayList<Row>`) then decode loop (conn.cx:210-224): peak memory 2x,
  two passes. Same `Statement.query` (conn.cx:670-680), `table::decode_rows` (table.cx:609).
- `query_one` / `scalar` / `scalar_opt` materialize every row to detect > 1 (conn.cx:295-349, 684-729);
  rusqlite `query_row` steps at most twice.
- `Rows.next_as<T>` = `next()` (full `Row`) + `decode_row` (conn.cx:761-767).
- `find<T>` rebuilds SQL text per call: `find_sql_for_pk` = String concat + 3 `quote_ident` allocs
  (conn.cx:226-277) -> then cache lookup by that fresh string.

### 2.4 Bind path (sqlite.cx:240-343)

- Every exec: `sqlite3_reset` + `sqlite3_clear_bindings` before bind + `reset` after (sqlite.cx:319-336,
  419-437, 657-660). `clear_bindings` redundant: count check (sqlite.cx:246-251) forces full rebind.
- TEXT / BLOB bound `SQLITE_TRANSIENT` (sqlite.cx:276-285, 294-302) -> SQLite `malloc` + `memcpy` per
  param (rusqlite also TRANSIENT). One-shot exec paths hold `params` borrowed through the whole step
  loop -> `SQLITE_STATIC` is sound there (sec 4.5).
- Caller side: `SqlParam.of_text` / `of_bytes` copy into owned `String` / `ArrayList` (value.cx:188-197);
  insert row with 1 text + 1 blob = 2 allocs + 2 frees in Crux + 2 malloc/free inside SQLite. rusqlite
  `params![]` borrows -> 2 (SQLite side only).

### 2.5 Statement cache (sqlite.cx:520-547, 551-601)

- Lookup = linear scan, full `String == StringView` compare per entry (sqlite.cx:521-528).
- Hit: `remove(i)` shifts tail; store: `String.from(sql)` alloc + `push` (m5). Every cached call = 1 alloc +
  1 free + 2 memmoves of up to 32 entries.
- Evict `remove(0)` shifts 31 entries (sqlite.cx:538-545).
- `is_cache_invalidating_sql` keyword scan every exec/query, hit or miss (sqlite.cx:469-518, 552, 579);
  DDL/PRAGMA clears whole cache (m6) - `prepare_v2` already re-prepares on schema change.
- `Connection.prepare` bypasses cache: fresh `prepare_v2` + `finalize` per call (sqlite.cx:635-640).

### 2.6 Mutex mode (M11)

All opens pass `SQLITE_OPEN_FULLMUTEX` (sqlite.cx:132, 172, 180) -> `db->mutex` enter/leave
(`EnterCriticalSection`, `MUTEX_W32`) around every API call: per select_pk ~20 calls (reset, clear,
param_count, bind, step, column_count, 4 x name/type/value/bytes). rusqlite default = `NO_MUTEX`; bench twin
forces `FULL_MUTEX` to match (rust/src/main.rs:37-39, README "Fairness") -> today's gap excludes this cost;
fix closes the default-vs-default gap.

Soundness of NOMUTEX: `SqliteConn` / `Connection` are `Transfer`, not `Share` (sqlite.cx:49, conn.cx:52);
every method that touches `db` is `&mut self` or `&self` on a non-`Share` type -> at most one thread inside
a connection at a time. `SqliteStmt` / `SqliteRows` borrow the conn (`from self`, sqlite.cx:604-664). Pool
moves whole `Connection`s through a `Mutex` (pool.cx:54-63) = happens-before edge between users.
`THREADSAFE=1` build keeps global mutexes (malloc, pcache, VFS) -> multi-thread mode = exactly rusqlite.
**Sound**, given invariant: never `impl Share` on `SqliteConn` / `Connection`, never hand raw `db` to
another thread. Error text read via `sqlite3_errmsg` right after failure on same thread = race-free (better
than FULLMUTEX, where another thread could overwrite errmsg between calls - not possible here anyway).

### 2.7 Vendored SQLite build (third_party/vendor/sqlite/recipe.toml, scripts/vendor_c.py:854)

clang `-O2`, sections, `-fno-exceptions`. Defines: `THREADSAFE=1 OMIT_LOAD_EXTENSION DQS=0
DEFAULT_FOREIGN_KEYS=1 ENABLE_COLUMN_METADATA OMIT_DEPRECATED` (+ win `OMIT_SEH`).
Recorded `PRAGMA compile_options` (run `635891544` JSON):

| option | Crux | rusqlite bundled (MSVC /O2) | modernc |
|---|---|---|---|
| compiler | clang-23 -O2 | msvc-1951 | gcc->Go |
| ATOMIC_INTRINSICS | 1 | 0 | 1 |
| ENABLE_API_ARMOR | - | yes (extra checks/call) | - |
| DEFAULT_MEMSTATUS | 1 (default) | 1 | **0** |
| LIKE_DOESNT_MATCH_BLOBS | - | - | yes |
| FTS3/FTS5/RTREE/STAT4/DBSTAT | - | yes | FTS5/RTREE/STAT4 |
| ENABLE_COLUMN_METADATA | yes (unused: no binding, bind.toml) | yes | yes |
| USE_URI / LOAD_EXTENSION | - | yes | - |

Already ahead: clang + atomics intrinsics, no API_ARMOR. Not yet: `DEFAULT_MEMSTATUS=1` -> every
`sqlite3_malloc` / `free` takes global `mem0.mutex` + stats update -> serializes all threads' SQLite
allocs (pool_read) and costs a lock per TRANSIENT bind / row buffer even single-threaded.
SQLite's recommended set (sqlite.org/compile.html "Recommended Compile-time Options") also lists
`OMIT_SHARED_CACHE`, `USE_ALLOCA`, `LIKE_DOESNT_MATCH_BLOBS`, `MAX_EXPR_DEPTH=0`, `OMIT_DECLTYPE`,
`OMIT_PROGRESS_CALLBACK`, `OMIT_AUTOINIT`, `DEFAULT_WAL_SYNCHRONOUS=1`, `STRICT_SUBTYPE=1`.

### 2.8 Pool hot path (pool.cx:87-111, 192-261)

Per acquire+release: `Instant.now()` (QPC) even on fast path; lock/unlock x2; `AtomicShared` clone +
drop (shared refcount line ping-pongs across 4 threads); `Connection` moved by value into/out of idle
list (`OdbcConn` variant makes the enum large); release `notify_one` unconditionally ->
`sys::futex_wake` (sync/mutex.cx:248-251) even with zero waiters (mpsc.cx:21 notes the same cost).
Lock-per-acquire itself = r2d2 / deadpool / Go `database/sql` shape; keep.
Also pool_read uses `query_rows_sv` -> pays 2.1 + 2.5 per lookup.

### 2.9 Is Crux codegen a limiter? No (evidence)

- R5.10b Map/Set vs Rust std (same SipHash-1-3): 1.0-1.4x, gap traced to hash/SWAR group width, not
  codegen (`git show 76cfb9886~1:docs/PERFORMANCE.md`, section R5.10b).
- H7 SIMD kernels vs C intrinsics twin ~ parity (same doc, H7 section).
- O2 = per-module CGUs with cross-unit `internal` copies of small callees <= 1 KB (`d60614c2f`) ->
  `ArrayList.push`, `extend_from_slice`, `String` helpers inline into `std::sql`.
- SQLite calls are plain external calls on both sides (rusqlite has no cross-language LTO either).
- Residual risks to check in profile: `Result<T, SqlError>` is large (`SqlError` carries `String detail`)
  -> returned via memory per column decode; `utf8::first_error` ASCII path byte-at-a-time
  (string/utf8.cx:127-142) vs Rust word-at-a-time (matters for long TEXT only).
Verdict: fix alloc/copy counts first; re-profile; codegen only if WPA shows Crux frames > rusqlite twin.

## 3. Targets (quiet host, paired, median of >= 9)

| workload | target vs rusqlite (defaults, NO_MUTEX) | main lever |
|---|---|---|
| scan_raw, scan_decode | <= 1.0x | 4.1-4.3 |
| select_pk, mem_select_pk | <= 0.95x | 4.1-4.4, 4.6 |
| insert_bulk, mem_insert_bulk | <= 0.9x (STATIC binds) | 4.5, 4.7 |
| pool_read | <= 1.0x vs rusqlite per-thread conns | 4.6-4.9 |
| aggregate | <= 1.0x | 4.7 (SQLite-bound) |
| allocs / row (scan, 5 cols, owned decode) | 2 (= rusqlite); 0 with `next_ref` views | 4.1-4.3 |

## 4. Approach (ranked by expected win)

### 4.1 Row: names once per result set, bulk copies (B3 part 1) - expected win: scan 2-3x, select_pk ~1.5x

- `Row { names: RowNames; vals: ArrayList<SqlValue> }`. `RowNames` = `shared { h: AtomicShared<ArrayList<String>> }`
  | `owned { v: ArrayList<String> }`. Cursor / `query_rows` builds header once per result (names from
  `sqlite3_column_name`, exact capacity), every row clones the `AtomicShared` (1 uncontended atomic inc,
  same thread). `AtomicShared` (not `Shared`) keeps `Row: Transfer` as today.
- `Row.push(name, val)` (pub, kept): on `shared` -> copy-on-write to `owned`, then push. `col_name`,
  `get_at`, `find_col`, `len` unchanged signatures. `NamedCell` stays pub (unused internally; deprecate
  later, nothing frozen).
- `vals` = `ArrayList.with_capacity(ncols)` (1 alloc, no regrow).
- TEXT / BLOB: `ArrayList.with_capacity(n)` + `extend_from_slice` from column pointer (1 alloc + memcpy),
  `utf8::first_error` on the slice before copy; `cstr_to_string` byte loop -> `strlen`-bounded slice +
  `push_utf8_lossy` (names only, once per result).
- ODBC `fetch_next_row` (odbc.cx:717-830) adopts the same header after R6 merges (it already has
  per-result `col_names`; only per-cell `row.push` copy goes).
Result: 27 -> ~5 allocs/row on `next()` (vals + text + blob + decode copies 2).

### 4.2 Direct typed decode, ColumnMap cached per statement (B3 part 2, R2) - expected: scan_decode / query<T> / query_one another ~1.5-2x; allocs/row -> 2

- New zero-cost interface default on `SqlDecode` (value.cx:267-270):
  ```crux
  pub interface SqlDecode {
      fn from_sql(val: &SqlValue): Self fails SqlError;
      /// Decodes straight from a result column. Default materializes one `SqlValue` (ODBC / user types).
      fn from_col(col: SqlCol): Self fails SqlError {
          let v = try col.to_value();
          return Self.from_sql(&v);
      }
  }
  /// Borrowed handle to one column of the current row (valid until next step).
  pub ref enum SqlCol {
      sqlite { stmt: sys::sqlite3_stmt*?; idx: c_int },
      value { v: &SqlValue },
  }
  ```
  std overrides for `bool`, ints, `f32`/`f64`, `String`, `SqlBytes`, `Option<T>`: read
  `sqlite3_column_type` + typed accessor; `String` = validate + 1 exact alloc; `SqlBytes` = 1 alloc.
  Existing user `SqlDecode` impls keep working via default.
- `ColumnMap`: per `(statement, TypeId)` (`std::reflect::type_id<T>()`, reflect.cx:461), array of column
  index per field (`u16`, len = field count, built with `const for` over `meta::fields<T>()` matching
  `@sql::Column` / field name against `sqlite3_column_name` C strings - no allocs). Also stores
  `deny_extra` verdict + `missing_column` error -> both checks once per map, not per row.
  Cached in the stmt-cache slot (4.6) and in `SqliteStmt`; invalidated when
  `sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_REPREPARE, 0)` changes (schema change re-prepare can
  rename columns) - one call per execution, not per row. Comptime part: field names, offsets, count,
  annotation lookups all fold (const for); only the name -> index match is runtime, once.
- `decode_cols<T>(cols: &ColumnMap, stmt)` = `decode_row` body with `F.from_col(SqlCol.sqlite{..})`
  instead of `find_col` + `from_sql`; same `Uninit` / partial-drop logic. `decode_row<T>(&Row)` stays
  (dynamic fallback, ODBC, user code) and builds a map once per call from `Row` names.
- Re-route (signatures unchanged): `Rows.next_as<T>`, `Statement.query/query_one/scalar/scalar_opt`,
  `Connection|Tx|Savepoint.query/query_one/scalar/scalar_opt`, `table::*.all/one`, `find<T>`: stream
  from cursor straight into `ArrayList<T>` / result; `query_one` / `scalar*` step max twice (second step
  only to detect `multiple_rows`, then reset). `scalar` decodes column 0 via `from_col`.
- `SqlExecutor` (conn.cx:39-46) gains `fn cursor_sv(...)`-style hook (or `query_into<T>`) so generic
  `table::` paths stream too. Interface change ok (autonomy: nothing frozen); coordinate name with R5.

### 4.3 Borrowed row views (R2 "views from rows") - expected: scan with views 0 allocs/row, beats rusqlite owned `get::<String>`

```crux
/// Lending row: borrows the cursor, so the next `next_ref` cannot run while it lives.
pub ref struct RowRef { ... }
pub fn Rows.next_ref(self: &mut Self): RowRef? fails SqlError from self;
pub fn RowRef.len(self: &Self): usize;
pub fn RowRef.name(self: &Self, idx: usize): StringView from self;          // sqlite3_column_name, no copy
pub fn RowRef.get<T: SqlDecode>(self: &Self, idx: usize): T fails SqlError; // = T.from_col
pub fn RowRef.text(self: &Self, idx: usize): StringView fails SqlError from self;   // validated, no copy
pub fn RowRef.bytes(self: &Self, idx: usize): Slice<u8> fails SqlError from self;
pub fn RowRef.value(self: &Self, idx: usize): SqlValueRef from self;        // like rusqlite ValueRef
pub fn RowRef.to_row(self: &Self): Row;                                      // owned escape hatch
pub fn RowRef.decode<T: meta::Record>(self: &Self): T fails SqlError;       // uses cached ColumnMap
```
`from self` = "valid until next step" enforced by borrow checker, no runtime check (Go `RawBytes`
documents it; Crux proves it). ODBC `RowRef` wraps a reused per-cursor `Row` buffer (vals cleared,
capacity kept) -> amortized 0 allocs for non-text cells.

### 4.4 Remove redundant per-exec work - expected: select_pk / pool_read 5-10%

- Drop `sqlite3_clear_bindings` from `exec_prepared_raw`, `query_rows_prepared_raw`, `SqliteStmt.cursor`
  (count check forces full rebind). Exception in 4.5.
- Single `reset` per execution: reset at end (and on drop of cursor) is enough; leading reset only when
  `sqlite3_stmt_busy` says the stmt was left mid-step (bind `sqlite3_stmt_busy`).
- `is_cache_invalidating_sql` only on cache miss (decides "don't cache DDL / PRAGMA"); no clear-all on
  DDL (m6). Keep `SQLITE_SCHEMA` retry.
- `find<T>` SQL: cache per `(conn, TypeId<T>)` in stmt cache key space (slot keyed by type id instead of
  text) -> no String build per call.

### 4.5 Bind: STATIC + borrowed args (M6 perf half) - expected: insert_bulk / mem_insert_bulk 20-40%, beats rusqlite

- One-shot paths (`exec`, `query_rows`, `query*`, `scalar*`) borrow `params` for the whole
  bind -> step -> reset sequence -> bind TEXT / BLOB with `SQLITE_STATIC` (null destructor), then
  `sqlite3_clear_bindings` only when a STATIC text/blob was bound (so no dangling pointer is ever stored
  in a cached stmt). Saves SQLite malloc + memcpy + free (+ MEMSTATUS lock) per text/blob param.
  rusqlite always TRANSIENT -> Crux wins here.
- `cursor(params)`: `SqliteRows` does not borrow `params` (sqlite.cx:656) -> keep TRANSIENT unless
  signature becomes `from self, params` (check every call site compiles: bench `select_pk` declares `p`
  before `cur` -> fine). Decide in step S5 by compile sweep.
- Borrowed args, no owned `SqlParam` copy: internal `ParamSink` (ref struct: stmt + index) + new
  `SqlEncode` default method:
  ```crux
  pub interface SqlEncode {
      fn to_sql_param(self: &Self): SqlParam fails SqlError;   // fails since fix/sql-correctness R8
      /// Binds without an owned copy. Default: owned `to_sql_param` (TRANSIENT).
      fn bind_to(self: &Self, sink: &mut ParamSink) fails SqlError {
          return sink.param(self.to_sql_param());
      }
  }
  ```
  std overrides: ints/floats direct, `String` / `StringView` / `SqlBytes` / `Slice<u8>` -> borrowed
  STATIC. `SqlParam` itself `impl SqlEncode` (binds its payload borrowed) -> today's `Slice<SqlParam>`
  path rides the same sink, so `of_text` copies remain only where the caller asked for owned params.
- New surface (shared with review R5, which owns naming): variadic borrowed args
  `st.exec_args(k, k * 7, text.view(), r, blob.as_slice())` = `params args: Slice<&SqlEncode>` (interface
  refs, no alloc). Open question: `params` + mixed-type interface refs supported? Fallback literal
  `&[&k, &v]`. Old `Slice<SqlParam>` signatures unchanged.

### 4.6 Statement cache: slots, hash, tick LRU, no realloc (m5, m6) - expected: pool_read / conn.query paths 10-20%

```crux
struct CachedSqliteStmt {
    hash: u64;          // FNV-1a/wyhash-style over SQL bytes (no SipHash: no DoS surface, 32 slots)
    sql: String;        // reused buffer on evict (clear + push_view, no free/alloc when it fits)
    stmt: sys::sqlite3_stmt*?;
    tick: u32;          // LRU stamp, bumped on hit; evict min tick
    in_use: bool;       // checked out (nested same-SQL query -> prepare uncached, like today)
    colmap: ColumnMapCache;   // 4.2, keyed by TypeId + reprepare count
}
stmt_cache: CachedSqliteStmt[32]   // or ArrayList with_capacity(32), never shifted
```
Hit = hash once + compare `(hash, len)` per slot + one `memcmp` -> mark `in_use`, return guard pointing at
slot; release clears `in_use`. No `remove`/`push`/`String.from` on hit. `Connection.prepare` /
`Tx.prepare` draw from + return to the cache (rusqlite `prepare_cached` semantics without new API;
`Statement` drop resets + releases instead of finalize). `MAX_STMT_CACHE` -> open option (4.8).

### 4.7 Vendored SQLite flags (R10) - expected: pool_read 10-30% (MEMSTATUS), inserts 3-8%, aggregate 0-5%

recipe.toml `defines` add:
- `SQLITE_DEFAULT_MEMSTATUS=0` - no global mem mutex per malloc. `sqlite3_memory_used` then reports 0
  (std exposes none). Biggest flag win; rusqlite keeps it on -> beat.
- `SQLITE_OMIT_SHARED_CACHE` - removes shared-cache checks in btree enter/leave (std never enables it).
- `SQLITE_USE_ALLOCA` - stack temp buffers in VDBE sorter / record paths.
- `SQLITE_LIKE_DOESNT_MATCH_BLOBS` - faster LIKE; semantic: `blob LIKE x` false. Document in std-index.
- Drop `SQLITE_ENABLE_COLUMN_METADATA` (no binding uses it, bind.toml) - pay-for-what-you-use, smaller.
- Rejected: `MAX_EXPR_DEPTH=0` (removes parser depth guard -> stack overflow on hostile SQL: security >
  perf); `OMIT_PROGRESS_CALLBACK` (R10 statement timeout needs progress handler); `OMIT_DECLTYPE` (future
  typed decode/diagnostics may use decltype); `DEFAULT_WAL_SYNCHRONOUS=1` as compile flag (durability
  policy -> open-options struct m16 instead: `synchronous=NORMAL` under WAL as opt-in default decision).
  `OMIT_AUTOINIT`: tiny win, needs `sqlite3_initialize` once-guard; later, measure first.
- Opt level: A/B `-O2` vs `-O3` for the sqlite recipe only (`flags` key, vendor_c.py:856 appends after
  `-O2`); keep winner if >= 3% on aggregate / insert_bulk and size gate passes.
- Stretch (unlimited-resources pick): clang PGO for the vendored archive - `-fprofile-generate` build,
  train on SQLite `speedtest1` + bench workloads, commit `.profdata`, `-fprofile-use` in recipe. Typical
  5-15% on SQLite-bound work (aggregate, file inserts). Needs `llvm-profdata` from the toolchain
  (`$CRUX_CLANG` dir; not on PATH today - never install). Reproducible: profile pinned by hash in MANIFEST.
- Rejected: LTO of SQLite into Crux CGUs - kills build-time goal (fast-builds core goal), ThinLTO already
  rejected (`d60614c2f`).

### 4.8 NOMUTEX + open options (M11, m16) - expected: every workload 5-15% (select_pk / mem most)

- `SQLITE_OPEN_NOMUTEX` replaces `FULLMUTEX` (sqlite.cx:132, 172, 180); SAFETY comments (sqlite.cx:47-48,
  conn.cx:50-51) rewritten to the 2.6 invariant. Regression guard: compile-fail test that
  `Connection` / `SqliteConn` are not `Share`.
- Open-options struct (m16) carries: busy timeout (default 5000 kept), stmt cache size, `synchronous`,
  `cache_size`, `mmap_size`, `foreign_keys`. `open_sqlite(path)` keeps defaults -> no caller change.
- Bench twin: Rust switches to rusqlite default flags (`OpenFlags::default()` = NO_MUTEX | URI) in the
  same step; README fairness note updated. Defaults vs defaults.

### 4.9 Pool trims - expected: pool_read 5-15%

- `Instant.now()` only after first failed pop (fast path no clock).
- Waiter count in `PoolState`; release calls `notify_one` only when `waiters > 0` (skips futex wake).
- Refcount: measure first (WPA: `AtomicShared` inc/dec share in pool_read). If >= 5%: zero-cost addition
  `Pool.lease(self: &Self): Lease fails SqlError from self` (ref struct, borrows pool, no refcount);
  `acquire()` unchanged for owned leases.
- Box large backend: keep `Connection` small by boxing `OdbcConn` in `Backend` (after R6) so idle-list
  moves copy ~3 words.

## 5. API before / after (ergonomics kept)

Unchanged code gets faster (bench `crux/main.cx` must compile untouched through S1-S8):
```crux
var cur = try st.cursor(&p);
if let row = try cur.next() {                     // Row: shared header, 1 alloc for vals
    let s = try col<String>(&row, 1);
}
while (true) {
    if let rec = try cur.next_as<Rec>() { out.push(move rec); } else { break; }   // direct decode
}
let one = try db.query_one<Player>("SELECT * FROM players WHERE id = ?", &p);  // 2 steps max
let n = try db.scalar<i64>("SELECT COUNT(*) FROM t", &empty);                  // no Row
```
Zero-cost additions (opt-in, nicer):
```crux
// borrowed views: 0 allocs/row, validity checked at compile time
while (true) {
    if let row = try cur.next_ref() {
        let id = try row.get<i64>(0);
        let name: StringView = try row.text(2);   // borrow ends before next next_ref
        let blob: Slice<u8> = try row.bytes(4);
    } else {
        break;
    }
}

// before: owned copies per param
let p: sql::SqlParam[3] = [sql::SqlParam.of_i64(k), sql::SqlParam.of_text(name.view()), sql::SqlParam.of_bytes(b.as_slice())];
discard try st.exec(&p);
// after (R5 names it): borrowed, STATIC bind, no copy anywhere
discard try st.exec_args(k, name.view(), b.as_slice());
```

## 6. File map

| file | change |
|---|---|
| stdlib/std/sql/value.cx | `Row` header (`RowNames`), `SqlCol`, `SqlValueRef`, `SqlDecode.from_col` default + std overrides, `SqlEncode.bind_to` default + overrides, `SqlParam impl SqlEncode`, `ColumnMap`, `decode_cols<T>` |
| stdlib/std/sql/sqlite.cx | bulk copies, header per result, slot cache, STATIC binds, `ParamSink`, no `clear_bindings`, NOMUTEX, `RowRef` backend, colmap cache, open options |
| stdlib/std/sql/conn.cx | query/query_one/scalar*/next_as stream; `Rows.next_ref`; `Statement` via cache; `SqlExecutor` stream hook; `exec_args` (with R5) |
| stdlib/std/sql/table.cx | `decode_rows`/`decode_one_row` -> stream (after builder's dialect edits merge) |
| stdlib/std/sql/pool.cx | clock off fast path, waiter count, optional `lease` |
| stdlib/std/sql/odbc.cx | shared header + reused row buffer (after R6 merge only) |
| stdlib/std/sys/vendor/sqlite.cx + third_party/vendor/sqlite/bind.toml | bind `sqlite3_stmt_status`, `sqlite3_stmt_busy`, `SQLITE_STMTSTATUS_REPREPARE`, `SQLITE_STATIC`-null destructor use |
| third_party/vendor/sqlite/recipe.toml | defines 4.7, opt A/B, later PGO |
| benchmarks/sql/run.py | `--crux-variant NAME=CRUXC` (A/B two Crux builds interleaved), alloc-count mode |
| benchmarks/sql/{crux,rust,go} | Rust twin NO_MUTEX default (S6); new `scan_ref` workload (Crux `next_ref`, Rust `get_ref`, Go `RawBytes`) |
| tests/test_compiler.py | `test_std_sql_*` additions per step |
| docs/std-index.md | NOMUTEX invariant, LIKE blob semantics, view validity |

## 7. Steps

Base = main after `fix/sql-correctness` merge (R1 + R6 in flight there; ODBC parts wait for R6).
Every step check = (a) `test_std_sql_*` tests in tests/test_compiler.py + new tests for the step,
(b) paired A/B `python benchmarks/sql/run.py --impls crux,crux_b --crux-variant crux_b=<worktree cruxc>
--repeats 9 --quiet-wait-min 20 --scratch C:\repos\tmp\sqlb` on a quiet host (Windows CPU check, never
WSL loadavg), (c) bench `check` checksums equal across impls. Win claimed only when spread < 25% and
paired median ratio moves past A/A noise band (record A/A once in S0).

| step | change | workloads that should move | extra check |
|---|---|---|---|
| S0 | run.py `--crux-variant` + A/A band; quiet-host baseline record (commit results); WPR CPU + heap profile of select_pk, scan_raw, mem_insert_bulk, pool_read; confirm 2.1 alloc count | none (baseline) | profile shows alloc/free + copy loops top; else re-rank |
| S1 | 4.1 Row header + bulk copies + exact capacities (SQLite side) | scan_raw, scan_decode, select_pk, mem_select_pk, pool_read, aggregate | alloc count/row <= 6 (heap trace); `Row.push` CoW test; invalid UTF-8 TEXT still errors |
| S2 | 4.4 drop `clear_bindings`, single reset, DDL scan on miss only, no clear-on-DDL | select_pk, mem_select_pk, pool_read | schema change test: ALTER/DROP then cached SELECT -> correct result / clean error |
| S3 | 4.6 slot cache + `Connection.prepare` via cache | pool_read, any `db.query` loop; add `conn_query_pk` workload (unprepared `db.query_one` loop) | nested same-SQL cursor test; eviction test (33 distinct SQL); no realloc on hit (heap trace) |
| S4 | 4.2 `from_col`, ColumnMap cache, streaming `query*`/`scalar*`/`next_as`, `query_one` 2 steps | scan_decode (target = scan_raw), select_pk via query_one, conn_query_pk | reprepare invalidation test (rename column); DenyExtraColumns/missing_column errors same text; user `SqlDecode` impl via default |
| S5 | 4.5 STATIC binds + `ParamSink` + `bind_to`; decide cursor `from params` | insert_bulk, mem_insert_bulk, insert_autocommit | ASan build of sql tests (vendor_c.py `sanitize`) for dangling binds; reuse-after-exec test |
| S6 | 4.8 NOMUTEX + open options; Rust twin -> default flags | all; mem_* most | not-`Share` compile-fail test; pool multi-thread stress test |
| S7 | 4.7 SQLite defines (+ O2/O3 A/B) | pool_read, inserts, aggregate | `PRAGMA compile_options` recorded; LIKE-on-blob test; binary size <= before |
| S8 | 4.3 `next_ref` / `RowRef` / `SqlValueRef` + `scan_ref` twins | scan_ref (new; target < rusqlite get_ref parity) | borrow test: holding `text()` across `next_ref` = compile error (expect-error) |
| S9 | 4.9 pool trims (lease only if S0/S6 profile shows refcount >= 5%) | pool_read | pool timeout / close tests unchanged |
| S10 | ODBC: shared header + reused row buffer + `from_col` via value (after R6) | none on SQLite bench; ODBC smoke + live tests when R3 CI exists | ODBC decode tests |
| S11 | stretch: SQLite PGO; utf8 word-at-a-time ASCII scan (std-wide step, own bench) | aggregate, inserts; long-TEXT scans | reproducible archive hash; utf8 conformance vectors |
| S12 | phase end: full run, record `results/<date>-windows.md` + Linux (WSL ext4) run, update README fairness notes | all | ratios table vs targets sec 3 |

Order rationale: S1-S4 = B3 (largest, internal, API-neutral); S5-S7 = beat-rusqlite levers; S8 = new API
after internals settle. S2/S3 touch `sqlite.cx` exec/cache only; avoid `conn.cx` tx code (R1 territory).

## 8. Profiling plan (host tools only; never install)

On host: `wpr.exe` (System32), `xperf.exe` + `wpa.exe` (Windows Kits 10 WPT), `cargo`, `go`. WSL Ubuntu:
`gprofng` (used for P3 profile, benchmarks/performance/p3-profile), no `perf`. No VTune / samply.

- Symbols: build bench with `cruxc build crux/main.cx --release --debug=lines` (CodeView/PDB; debug info
  never changes code, spec "Debug info and sanitizers" rule 2). Vendored SQLite archive has no debug
  info -> profiling-only scratch rebuild with recipe `flags = ["-gcodeview"]` via
  `scripts/vendor_c.py build sqlite --out C:\repos\tmp\sqlprof` (not committed). Rust twin: `debug = 1`
  in a scratch copy of Cargo.toml profile.
- CPU sampling: `wpr -start CPU -filemode` -> run one workload (`sql_bench select_pk <db> 1000000
  100000 1`) -> `wpr -stop C:\repos\tmp\sqlprof\select_pk.etl`. Text summary for agents:
  `xperf -i select_pk.etl -symbols -o select_pk.txt -a profile -detail` (grep top modules/functions;
  open WPA only for call stacks; image budget 2-3 screenshots).
- Allocation count: `xperf -start HeapSession -heap -PidNewProcess "<exe> scan_raw <db> 0 100000 1"
  -stackwalk HeapAlloc+HeapRealloc+HeapFree -BufferSize 1024 -MinBuffers 128` then
  `xperf -stop HeapSession -d heap.etl`; count HeapAlloc events per row (/100000). Same for Rust twin ->
  allocs/row table in S0 and each B3 step.
- Linux cross-check (phase end / disputed results): run twins in WSL on ext4 scratch; `gprofng collect
  app` + `gprofng display text -functions`.
- Noise: shared host -> Windows CPU load check before run (run.py records start/end), `--quiet-wait-min`,
  paired interleaved A/B, CPU time not wall when in doubt; same gate failing twice -> incident-doctor.
- Remove temp instrumentation after; keep only run.py features.

## 9. Risks / open questions

- `params` + interface refs (`Slice<&SqlEncode>`) of mixed concrete types: unverified -> S5 spike first;
  fallback `&[&a, &b]`.
- Interface default bodies on static methods (`from_col` default calling `Self.from_sql`): verify early
  (S4 spike); fallback = separate `SqlDecodeCol` interface with blanket use in `decode_cols`.
- `AtomicShared` header per row: 1 atomic inc/dec per row; if visible, `Rows`-owned header + `Row` holding
  `Shared` would break `Transfer` -> keep atomic, measure.
- STATIC binds: soundness rests on "borrow covers step + clear on exit"; ASan + test guard. Cursor path
  stays TRANSIENT unless `from params` lands.
- `LIKE_DOESNT_MATCH_BLOBS` semantic change; `DEFAULT_MEMSTATUS=0` loses memory stats (unused by std).
- Builder on `fix/sql-correctness` may move line numbers / touch `table.cx`, `odbc.cx`: rebase S-steps after
  merge; ODBC work strictly after R6.
- Bench fairness: modernc reports `MUTEX_NOOP`; Rust twin flips to NO_MUTEX in S6 - record both in JSON.

## 10. Findings log (filled by S0 / later steps)

- S0 (2026-12-05): `run.py --crux-variant NAME=CRUXC` builds extra Crux variants (own exe + cache) and
  runs them interleaved with every other impl per round; JSON `paired` + md table = median / min / max of
  per-round ratios vs `crux`; per-round Windows CPU load recorded. Baseline = main `937023703` cruxc
  (`C:\repos\tmp\sqlperf\bb`, stdlib of a main worktree); branch cruxc reads the worktree stdlib.
- Host never quiet: another agent's builds / HTTP bench kept Windows CPU at 36-100% per round through a
  20 min quiet wait -> every cell NOISY (spread 40-700%). A/A band (`crux_a` = same baseline binary,
  9 rounds): paired medians 0.81x-1.44x (select_pk 0.83, scan_decode 0.81, pool_read 1.44, rest
  0.92-1.05). Rule used below: a step counts as a win only when its paired median sits outside the A/A
  median for that workload by > 10 points and min-max moves with it; else "inconclusive (noise)".
- Profiling: `wpr.exe` / xperf present but the session is not elevated (kernel CPU + heap providers
  need admin) -> no WPR traces; alloc counts below are from code reading (2.1), checked against the A/B
  ratios. Re-profile on an elevated quiet host at S12.
- Results: `benchmarks/sql/results/2026-12-05-windows-s0-baseline.{json,md}`.

### Results (paired median ratio vs baseline `crux`; < 1 = faster; host load per run)

| step | insert_bulk | insert_autocommit | select_pk | scan_raw | scan_decode | aggregate | pool_read | mem_insert_bulk | mem_select_pk | load |
|---|---|---|---|---|---|---|---|---|---|---|
| A/A (S0) | 1.00 | 1.01 | 0.83 | 0.92 | 0.81 | 1.05 | 1.44 | 0.97 | 1.04 | 36-100% NOISY |
| S1 | 0.74 | 1.01 | 0.67 | **0.41** | **0.48** | 0.96 | 1.24 | 0.93 | **0.50** | 36-100% NOISY |
| S2 vs S1 | 1.00 | 0.99 | 0.94 | - | - | - | 1.01 | 0.97 | 1.04 | NOISY |
| S2+S3 vs S1 (2 runs) | 1.04 | 1.06 | 1.43 / 0.84 | - | - | - | 1.01 / 1.02 | 0.93 | 1.10 / 0.93 | 90-100% NOISY |

- S2 alone sat inside the A/A band (0.94-1.04) -> folded into the S3 commit (rework, not kept as its own
  step). S2+S3: no regression outside noise; select_pk / mem_select_pk use one prepared stmt so expected
  gain is small; pool_read (main target) inconclusive under load. Step A/Bs use reduced sizes (200k ops,
  300k scan rows, `C:\repos\tmp\sqlperf\ab.sh`), prebuilt exes via `run.py --crux-exe`.

| step | scan_decode | scan_raw | select_pk | load |
|---|---|---|---|---|
| S4 vs S2+S3 (9 rounds) | **0.65** [0.25-1.07] | 1.01 | 1.18 [0.23-1.83] (path untouched -> noise) | 60-100% NOISY |

- S4 as built: owned-row decode (`decode_row_take`) moves TEXT / BLOB buffers into `String` /
  `SqlBytes` fields and finds columns by field position first (`Row.col_index` hint); used by
  `query` / `query_one` / `next_as` / table finds. Deferred: `from_col` straight off the statement,
  ColumnMap cache and streaming `query*` (no materialized `ArrayList<Row>`) -> after S8 (`RowRef`
  gives the borrowed column view they need).

| step | insert_bulk | mem_insert_bulk | insert_autocommit | select_pk | load |
|---|---|---|---|---|---|
| S5 vs S4 (9 rounds) | 1.01 | 0.95 | 0.97 | 0.91 (no TEXT param; noise) | 16-100% NOISY |
| S5 vs S4 rerun (13 rounds) | 0.96 | 0.99 | - | - | 20-100% NOISY |

- S5 as built: exec / query_rows bind TEXT / BLOB `SQLITE_STATIC`, cursors keep `SQLITE_TRANSIENT`
  (they step after `cursor()` returns; `from params` on cursors would be an API change -> not done).
  `ParamSink` / `bind_to` (bind typed args without building `SqlParam`s) deferred with `exec_args` (R5).
  Result inconclusive: every cell inside the A/A band, direction 0.95-1.01 (bench TEXT / BLOB params are
  24 / 32 bytes and `SqlParam.of_text` / `of_bytes` already copy them on the caller side, so the saved malloc + copy is a few % of an insert). Kept as its own commit (sound, no
  regression, fewer allocations); open call for the lead: drop the commit if the rule is read strictly.

| step | select_pk | mem_select_pk | mem_insert_bulk | pool_read | scan_raw | load |
|---|---|---|---|---|---|---|
| S6 vs S5 (9 rounds) | 0.98 | **0.87** [0.80-1.21] | 0.90 [0.80-2.87] | 0.95 [0.75-1.10] | **0.74** [0.23-0.76] | 1-100% (5 quiet rounds) |

- S6 as built: NOMUTEX on all three opens, SAFETY comments carry the 2.6 proof, guard
  `test_std_sql_connection_not_share` (E0863 on `&Connection` into a scoped thread, plus an 8-thread
  pool stress + moved connection). Open-options struct (m16) not done (API addition, no perf effect at
  the current defaults) -> backlog. Rust twin now `OpenFlags::default()` (NO_MUTEX | URI); Rust / Go
  numbers before S6 used FULL_MUTEX on both sides.

| step | pool_read | aggregate | select_pk | scan_raw | insert_bulk | mem_insert_bulk | load |
|---|---|---|---|---|---|---|---|
| S7 vs S6 (9 rounds) | 1.14 [0.92-2.77] | 1.10 [0.88-4.13] | 1.11 [0.28-2.98] | 0.89 | 0.99 | 1.00 | 1-100% NOISY |
| S7 vs S6 rerun (13 rounds) | 1.00 [0.40-3.84] | 0.96 [0.18-2.93] | 1.08 [0.63-2.61] | 1.01 | - | - | 100% every round NOISY |

- S7 tried + **reverted** (not committed): recipe defines `+SQLITE_DEFAULT_MEMSTATUS=0`,
  `+SQLITE_OMIT_SHARED_CACHE`, `+SQLITE_USE_ALLOCA`, `-SQLITE_ENABLE_COLUMN_METADATA=1`
  (`LIKE_DOESNT_MATCH_BLOBS` left out on purpose: changes LIKE on BLOBs). Behaviour guard was ready
  (compile_options, blob LIKE / GLOB, foreign_keys, DQS=0 error, sort round-trip; 18 sql tests OK) and
  the archive shrank 2136250 -> 2117866 B (bench exe -6 KB). But the target never moved: pool_read
  1.14 / 1.00, select_pk 1.11 / 1.08 across two runs -> rule "no target gain -> revert". Re-test on a
  quiet host in S12 (MEMSTATUS=0 removes the per-malloc stats mutex, a win only visible without
  host contention); landing it also needs every toolchain's `vendor-stage/sqlite` restaged.

| step | scan_raw | scan_decode | select_pk | load |
|---|---|---|---|---|
| S8 vs S6 (9 rounds, regression check of the `advance()` split) | 1.08 [0.34-3.19] | 0.92 | 0.91 | 100% every round NOISY |

| S8 scan_ref (300k rows, 9 rounds) | Crux | Rust rusqlite `get_ref` | Go `sql.RawBytes` | load |
|---|---|---|---|---|
| ns/row (median) | 284 | 252 (0.89x Crux) | 1460 (5.14x) | 100% NOISY |
| same run, scan_raw (owned) | 737 | 423 (0.57x) | 1440 (1.95x) | |

- S8 as built: `Rows.next_ref()` -> `RowRef` (`ref struct`, borrows the cursor `from self`):
  `len` / `name` / `is_null` / `text` / `bytes` (views into SQLite's buffer, no copy) / `get<T>` /
  `to_row` / `decode<T>`; SQLite backend reads cells on demand (`SqliteRowRef`), ODBC backend lends
  a reused owned `Row` buffer. Same error kinds as the owned path. Guard
  `test_std_sql_row_ref_borrowed_reads`: holding `text()` across `next_ref()` = E0202; reads, errors
  and escape hatches agree on cxx + clynx. `scan_ref` twins: Rust `get_ref` + `as_str` / `as_blob`,
  Go `sql.RawBytes`. Crux scan_ref = 2.6x its own scan_raw, within noise of rusqlite (0.89x).
  `SqlValueRef` (enum view) not added: `text` / `bytes` / `get<T>` / `is_null` cover the cases.

| step | pool_read | select_pk (control) | load |
|---|---|---|---|
| S9 vs S8 (13 rounds) | 0.95 [0.53-1.37] | 1.01 | 82-100% NOISY |

- S9 as built: acquire reads the clock only once it has to wait (lock-acquire time before the first
  wait no longer counts toward `acquire_timeout`); `PoolState.waiters` (changed under the lock) gates
  `notify_one` on release / failed open, so an uncontended release does no futex wake. Guard
  `test_std_sql_pool_waiter_wakes` (max_size 1, helper blocked in acquire must wake on drop, 20
  rounds) fails (rc 1, 5 s timeout) when the release skips the wake. Result inconclusive (inside the
  A/A band, direction 0.95); kept: no regression, one syscall less per uncontended release. Pool
  `lease()` (no refcount) not done: no profile shows refcount cost (no elevated WPR), API addition.

- S10 as built (no SQLite-bench effect; ODBC not in the bench): ODBC result sets build one
  `RowHeader` per query (query_rows / cursor) instead of copying every column name into every row;
  `OdbcRows.next_into` refills one row per cursor (`Row.clear_values`, value buffer kept) so
  `Rows.next_ref` on ODBC allocates the row once per cursor. Guard
  `test_std_sql_odbc_localdb_row_ref` (live LocalDB, cxx + clynx): names, per-row values, NULLs,
  decode / to_row through the reused buffer; fails (rc 1) if the refill skips clearing. `from_col`
  via value (R6) not done: waits for the S4-deferred `from_col` / ColumnMap work.
- S11 (stretch: SQLite PGO / -O3, utf8 word-at-a-time) deferred: host at 100% CPU in every round of
  every A/B since S7, so a compile-flag change cannot be shown to win (S7 precedent); utf8 scan is a
  std-wide step with its own bench.

### Final: tip `a131ce4a5` vs main `937023703` (full sizes, 7 rounds, host 100% every round -> NOISY)

Results: `benchmarks/sql/results/2026-12-05-windows-tip.{json,md}` (`crux_base` = main's bench +
stdlib, prebuilt; it has no `scan_ref`, hence that skip and run.py rc 1).

| workload | main / tip (paired median [min-max]) | tip / rusqlite | tip / Go | target (sec 3) |
|---|---|---|---|---|
| insert_bulk | 1.20x [1.11-1.42] | 0.97 | 0.36 | <= 0.9 missed |
| insert_autocommit | 1.04x [0.99-1.11] | 0.98 | 0.70 | - |
| select_pk | 1.25x [1.10-2.05] | 0.99 | 0.50 | <= 0.95 missed (noise) |
| mem_select_pk | 2.59x [2.36-2.81] | 1.60 | 0.32 | <= 0.95 missed |
| scan_raw | 3.67x [3.32-4.31] | 1.65 | 0.60 | <= 1.0 missed |
| scan_decode | 4.25x [3.43-4.44] | (rusqlite n/a; 0.84 of tip scan_raw) | - | <= 1.0 vs rusqlite scan_raw missed |
| scan_ref (new) | - | 1.07 | 0.30 | parity (noise) |
| aggregate | 1.04x [0.89-1.16] | 0.94 | 0.50 | met |
| pool_read | 1.13x [0.88-2.69] | 0.83 | 0.38 | met |
| mem_insert_bulk | 1.23x [1.17-1.26] | 1.47 | 0.36 | <= 0.9 missed |

- Tip beats main on every workload (paired, min > 1 on 6 of 9) and beats Go everywhere; at or under
  rusqlite on file-DB inserts / select_pk / aggregate / pool_read. Remaining gaps vs rusqlite are the
  in-memory and owned-scan paths (mem_select_pk 1.60, scan_raw 1.65, mem_insert_bulk 1.47): per-row
  owned `Row` / `SqlParam` building that the deferred work targets (S4 `from_col` + ColumnMap +
  streaming `query*`, S5 `ParamSink` / `bind_to`). Re-run on a quiet host (and S7 flags) before
  trusting the absolute ratios.

### sql2: deferred gap closers (branch `perf/sql2`)

As built:
- Direct typed decode (`5316f889d`): `SqlDecode.from_col(&SqlCol)` (default = materialize once +
  `from_sql`, so user impls are unchanged; std overrides for `i64` / `f64` / `String` / `SqlBytes` /
  `Option` read SQLite's buffer in place, UTF-8 still validated). `SqlCol` reads through the
  std-internal `ColReader` interface implemented in sqlite.cx (`StmtCells`): value.cx must not
  import `std::sys::vendor::sqlite`, since vendored libs link per used module (main.cpp
  `module_vendor_links`) and ODBC-only programs would then link SQLite (`test_std_sql_odbc_smoke`
  caught it). Per-statement field -> column map cached by `TypeId` in `StmtMeta`, dropped when the
  header is rebuilt (re-prepare / ALTER). `query` / `query_one` / `scalar` / `scalar_opt` /
  `next_as` / `RowRef.get|decode` stream-decode on SQLite; ODBC keeps the `Row` path.
- `exec_args(sql, &a, &b, ..)` (`920a14edf`): variadic `params Slice<&SqlEncode>`, bound through
  `SqlEncode.bind_to(&mut ParamSink)` (also a std-internal interface, `StmtSink` in sqlite.cx):
  numbers direct, `String` / `StringView` / `SqlBytes` / `SqlParam` text + bytes `SQLITE_STATIC`
  under the existing call-scoped bind invariant, user types via default (`to_sql_param`, copied).
  Count check, exactly-one-bind check, `clear_bindings` on any failure. Gap: `Option<T>` does not
  coerce to `&SqlEncode` (generic conformance -> interface reference, both frontends) -> pass
  `SqlParam.null_val`; compiler follow-up.
- `SqliteOptions` (`623be0d7d`): read_only, busy timeout, foreign_keys, wal, synchronous,
  cache_size_kib, mmap_size, stmt_cache_size; one PRAGMA batch inside the open. Default open runs
  no SQL (foreign keys already on via `SQLITE_DEFAULT_FOREIGN_KEYS=1`). Pool opens through it.
- Pool lease: not built. Profile of pool_read (4 threads, all-thread sampler): ~93% of samples in
  SQLite file I/O + locking syscalls (`NtReadFile`, `NtLockFile` / `NtUnlockFile`,
  `NtQueryInformationFile`, waits); `AtomicShared` clone/drop + `PooledConn` drop < 0.2% -> far
  under the 5% bar of sec 4.9. pool_read is at rusqlite parity.
- S11 PGO: not built. `scripts/vendor_c.py` has no profile-generate / profile-use support and the
  toolchain has no pinned `.profdata` flow; adding one is a build-system step (recipe key, pinned
  profile hash, reproducibility), not a clean flag. Stays deferred.

A/B per step (paired, NOISY host): decode step scan_raw 1.39x, scan_decode 1.23x, mem_select_pk
1.14x; exec_args step mem_insert_bulk 1.84x, insert_bulk 1.08x.

Final: tip vs main `88437313a` (`benchmarks/sql/results/2026-12-05-windows-sql2.{json,md}`, 7
rounds, host load 5-96% -> NOISY; `crux_base` = main's bench + stdlib):

| workload | main / tip (paired median [min-max]) | tip / rusqlite (was) |
|---|---|---|
| insert_bulk | 1.10x [1.01-1.52] | 0.92 (0.97) |
| select_pk | 0.99x [0.43-1.65] | 1.02 (0.99) noise |
| mem_select_pk | 1.15x [0.58-1.25] | 1.34 (1.60) |
| scan_raw | 1.43x [1.33-1.54] | 1.07 (1.65) |
| scan_decode | 1.25x [0.31-1.32] | 1.01 of rusqlite scan_raw |
| scan_ref | 1.04x [0.45-7.74] | 0.98 (1.07) |
| aggregate | 0.94x [0.53-2.37] | 0.90 (0.94) noise |
| pool_read | 1.12x [0.56-4.82] | 1.00 (0.83 noisy) |
| mem_insert_bulk | 1.82x [0.95-1.96] | 0.85 (1.47) |

- Beats rusqlite on both insert paths now; scans within ~7% (scan_raw: one `String` + one
  `SqlBytes` alloc per row like rusqlite, rest is per-cell dyn `ColReader` calls + `from_col`
  checks). Remaining gap: mem_select_pk (1.34): per-call prepare-cache lookup + cursor setup +
  `first_row` on a 1-row result; next lever = a `Statement`-held typed `query_one` fast path, or
  profile on a quiet host first.
- Behaviour changes: typed decode errors carry the column name (incl. invalid UTF-8); undecoded
  extra columns are no longer UTF-8 validated (never read); streaming queries report a decode error
  of row k without reading rows > k.
