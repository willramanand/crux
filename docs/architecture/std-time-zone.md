# G1.2 + V8 + V30 Design: `std::time::{clock, civil, zone}`

Status: design (2026-12-10). Scope: `stdlib/std/time/clock.cx`, `stdlib/std/time/civil.cx`,
`stdlib/std/time/zone.cx`, `stdlib/std/time/zone/{tzif,tzdb,tzdb_data,zoned}.cx`,
`stdlib/std/time/instant.cx`, `stdlib/std/time/system.cx`, `stdlib/std/time.cx`, and
`scripts/gen_tzdata.py`.

Vocabulary targets: V8, V23, V28, V30, G1.2.

---

## 1. Motivation & Layering

Previously `std::time` provided `Duration`, `Instant`, `SystemTime`, and `DateTime` (with a raw
`utc_offset_secs: i32` field and OS-local conversion only via `SystemTime.to_local()`):

- No `Clock` abstraction existed for deterministic testing (`V30`), forcing consumers to define
  their own `Clock` / `FakeClock` interfaces and custom timestamp wrappers.
- Civil date/time components (`Date`, `TimeOfDay`, `LocalDateTime`) and a validated `UtcOffset`
  type (`V8`) did not exist in `std::time`.
- Named IANA time zones (`America/New_York`, `Europe/Berlin`, `Asia/Kolkata`, `Australia/Sydney`),
  DST-correct civil vs instant arithmetic, disambiguation of spring-forward gaps and fall-back
  folds, TZif parsing, and RFC 9557 (`[ZoneId]`) support were absent (`G1.2`).

### Dependency & Layering Rules

- `std::time::civil` (`UtcOffset`, `Date`, `TimeOfDay`, `LocalDateTime`): `Layer: coll` (imports
  only `std::collection::ArrayList`, `std::fmt`, `std::hash`, `std::io`, `std::ops`,
  `std::string`, `std::time::duration`). Zero OS/filesystem/network linkage.
- `std::time::zone::tzif` (bounded TZif v1/v2/v3 + POSIX TZ footer parser and evaluator):
  `Layer: coll`. Pure in-memory parsing with zero OS/filesystem linkage.
- `std::time::clock` (`Clock`, `SystemClock`, `ManualClock`): `Layer: os` (reads `Instant.now()`,
  `SystemTime.now()`, and uses `std::sync::Mutex` + `std::sync::AtomicShared` for thread-safe
  `ManualClock`).
- `std::time::zone::tzdb` & `std::time::zone::zoned`: `Layer: os` (queries `TZDIR` /
  `/usr/share/zoneinfo` / `/etc/localtime` on POSIX, `GetDynamicTimeZoneInformation` on Windows,
  and embeds a compact IANA tzdb snapshot in `tzdb_data.cx`). Dead-code elimination ensures
  binaries that only use `Duration`, `Instant`, `Date`, `TimeOfDay`, `UtcOffset`, or
  `TimeZone.utc()` / `TimeZone.fixed()` / `TimeZone.from_tzif()` do not link the embedded tzdb
  tables or OS timezone queries.
- `fmt::Display` note: `std::fmt` currently provides `fmt::Describe` (`&Self -> StringView`),
  while `fmt::Display` is scheduled for Phase 3 (`V28`). Enums and error types implement
  `fmt::Describe`, while value types (`UtcOffset`, `Date`, `TimeOfDay`, `LocalDateTime`,
  `ZonedDateTime`) provide `to_string()`, `format_to(&mut String)`, `write_to<ref W: io::Write>`,
  and `string::Parse`.

---

## 2. V30: `std::time::clock` (`Clock`, `SystemClock`, `ManualClock`)

```crux
pub interface Clock {
    fn now_instant(self: &Self): Instant;
    fn now_system(self: &Self): SystemTime;
}

pub struct SystemClock impl Clock { }
pub fn SystemClock.new(): SystemClock
pub fn SystemClock.now_instant(self: &Self): Instant
pub fn SystemClock.now_system(self: &Self): SystemTime

pub struct ManualClock impl Clock {
    state: AtomicShared<Mutex<ManualState>>;
}
pub fn ManualClock.new(instant: Instant, system: SystemTime): ManualClock
pub fn ManualClock.from_system(system: SystemTime): ManualClock
pub fn ManualClock.zero(): ManualClock
pub fn ManualClock.clone(self: &Self): ManualClock
pub fn ManualClock.advance(self: &Self, span: Duration)
pub fn ManualClock.try_advance(self: &Self, span: Duration): bool
pub fn ManualClock.advance_instant(self: &Self, span: Duration)
pub fn ManualClock.set_instant(self: &Self, instant: Instant)
pub fn ManualClock.set_system(self: &Self, system: SystemTime)
pub fn ManualClock.now_instant(self: &Self): Instant
pub fn ManualClock.now_system(self: &Self): SystemTime
```

Design notes:
- `Clock` methods take `self: &Self` so both stateless `SystemClock` and thread-safe
  shared `ManualClock` can be used through `&Clock` or `<C: Clock>`.
- `ManualClock` stores `AtomicShared<Mutex<ManualState>>`, so cloning a `ManualClock` creates a
  shared handle to the same deterministic clock across threads (`Share` + `Transfer`).
- `advance(span)` updates both `instant` and `system` atomically under the mutex (saturating at
  type limits if overflow occurs; `try_advance` reports overflow as `false`).
- `std::time::instant` exposes `pub(std) fn Instant.from_nanos(nanos: u64): Instant` and
  `pub(std) fn Instant.as_nanos(self: &Self): u64` for internal clock initialization.

---

## 3. V8: Civil Time & `UtcOffset` (`std::time::civil` + `DateTime` Bridge)

### 3.1 `UtcOffset`

Represents a fixed offset east of UTC in seconds (`-86399..=86399`, supporting `±23:59:59`,
covering RFC 3339 offsets as well as historical IANA LMT sub-minute offsets).

```crux
pub struct UtcOffset impl ops::Eq, ops::Order, hash::Hash, string::Parse {
    seconds: i32;
}
```

- Constructors & accessors:
  - `UtcOffset.utc(): UtcOffset` (`0` seconds)
  - `UtcOffset.from_seconds(seconds: i32): UtcOffset?`
  - `UtcOffset.from_hm(hours: i8, minutes: i8): UtcOffset?`
  - `UtcOffset.from_hms(hours: i8, minutes: i8, seconds: i8): UtcOffset?`
    (all non-zero components must have the same sign: e.g. `from_hm(-5, -30)` or `from_hm(-5, 0)`
    for `-05:30` / `-05:00`, `from_hm(0, -30)` for `-00:30`; mixed signs return `null`)
  - `total_seconds(self: &Self): i32`
  - `is_utc(self: &Self): bool`
  - `whole_hours(self: &Self): i8`
  - `minutes_past_hour(self: &Self): i8`
  - `seconds_past_minute(self: &Self): i8`
- Formatting & parsing (`TimeParseError`):
  - `parse(text: StringView): UtcOffset fails TimeParseError` (and `string::Parse`): accepts `Z`,
    `z`, `±HH:MM`, `±HHMM`, `±HH:MM:SS` (`-00:00` parses as UTC `0`).
  - `parse_rfc3339(text: StringView): UtcOffset fails TimeParseError`: strict `Z`, `z`, or `±HH:MM`.
  - `format_rfc3339(self: &Self): String`: emits `"Z"` for `0`, else `"±HH:MM"`.
  - `to_string(self: &Self): String`: `"Z"`, `"±HH:MM"`, or `"±HH:MM:SS"` when `seconds % 60 != 0`.
  - `format_to(self: &Self, out: &mut String)` / `write_to<ref W: io::Write>(self: &Self, out: &mut W): void fails io::Error`.

### 3.2 `Date`, `TimeOfDay`, `LocalDateTime`

- `Date` (`impl ops::Eq, ops::Order, hash::Hash, string::Parse`):
  - Proleptic Gregorian calendar date (`year: i32` within `-999999..=999999`, `month: 1..=12`,
    `day: 1..=days_in_month(year, month)`).
  - `Date.new(year: i32, month: u8, day: u8): Date?`, `from_days_since_epoch(days: i64): Date?`,
    `to_days_since_epoch(self: &Self): i64`, `year()`, `month()`, `day()`, `weekday()`,
    `day_of_year()`, `is_leap_year()`, `add_days(i64): Date?`, `add_months(i32): Date?`,
    `add_years(i32): Date?` (month/year arithmetic clamps day to target `days_in_month`),
    `days_since(Date): i64`, `format_iso()`, `to_string()`, `parse_iso(StringView): Date fails TimeParseError`.
- `TimeOfDay` (`impl ops::Eq, ops::Order, hash::Hash, string::Parse`):
  - Wall-clock time of day (`hour: 0..=23`, `minute: 0..=59`, `second: 0..=59`,
    `nanosecond: 0..=999_999_999`).
  - `TimeOfDay.new(hour, minute, second, nanosecond): TimeOfDay?`, `from_hms(hour, minute, second): TimeOfDay?`,
    `midnight()`, `from_nanos_since_midnight(u64): TimeOfDay?`, `secs_since_midnight()`,
    `nanos_since_midnight()`, `format_iso()`, `to_string()`, `parse(StringView): TimeOfDay fails TimeParseError`.
- `LocalDateTime` (`impl ops::Eq, ops::Order, hash::Hash, string::Parse`):
  - Zoneless `(Date, TimeOfDay)` pair.
  - `LocalDateTime.new(date: Date, time: TimeOfDay): LocalDateTime`,
    `from_ymd_hms(year, month, day, hour, minute, second, nanosecond): LocalDateTime?`,
    `date()`, `time()`, `year()`..`nanosecond()`, `weekday()`, `day_of_year()`,
    `with_offset(offset: UtcOffset): DateTime`, `add_days(i64): LocalDateTime?`,
    `add_months(i32): LocalDateTime?`, `add_years(i32): LocalDateTime?`,
    `add_duration(Duration): LocalDateTime?`, `sub_duration(Duration): LocalDateTime?`,
    `format_iso()`, `to_string()`, `parse_iso(StringView): LocalDateTime fails TimeParseError`.

### 3.3 Integration with Existing `DateTime` (`std::time::system`)

Existing `DateTime` preserves all public fields (`year`, `month`, `day`, `hour`, `minute`,
`second`, `nanosecond`, `utc_offset_secs`) so existing `std::sql`, `std::archive::zip`,
`std::http::message`, and downstream callers continue working without breakage. New bridge methods
are added on `DateTime`:

- `DateTime.from_local_offset(local: LocalDateTime, offset: UtcOffset): DateTime`
- `DateTime.offset(self: &Self): UtcOffset`
- `DateTime.date(self: &Self): Date`
- `DateTime.time(self: &Self): TimeOfDay`
- `DateTime.local(self: &Self): LocalDateTime`
- `DateTime.with_offset(self: &Self, offset: UtcOffset): DateTime` (same instant, adjusted wall clock)

---

## 4. G1.2: `std::time::zone`

### 4.1 Errors & Disambiguation

```crux
pub enum ZonedError impl ops::Eq, fmt::Describe {
    ambiguous_local_time,
    nonexistent_local_time,
    unknown_zone,
    invalid_tzif,
    invalid_format,
    limit_exceeded,
    out_of_range,
    io_error,
}

pub enum Disambiguation impl ops::Eq, fmt::Describe {
    /// Gaps advance by the gap length into the later offset; folds pick the earlier occurrence.
    compatible,
    /// Gaps step backward into the earlier offset; folds pick the earlier occurrence.
    earlier,
    /// Gaps advance into the later offset; folds pick the later occurrence.
    later,
    /// Gaps fail `nonexistent_local_time`; folds fail `ambiguous_local_time`.
    reject,
}
```

### 4.2 Bounded TZif v1 / v2 / v3 + POSIX TZ Parser (`tzif.cx`)

Parses RFC 8536 / RFC 9636 binary TZif streams:
1. **Header validation**: verifies 4-byte magic `"TZif"`, version (`\0`, `'2'`, `'3'`), and six
   big-endian `u32` counts (`isutcnt`, `isstdcnt`, `leapcnt`, `timecnt`, `typecnt`, `charcnt`).
2. **DoS / resource bounds** (checked with overflow-safe `u64` math prior to allocation):
   - `MAX_TZIF_BYTES = 1_048_576` (1 MiB)
   - `MAX_TRANSITIONS = 16_384`
   - `MAX_TYPES = 256` (`1 <= typecnt <= 256`)
   - `MAX_CHARS = 8_192` (`1 <= charcnt <= 8_192`)
   - `MAX_LEAPS = 256`
   - `MAX_POSIX_TZ_LEN = 256`
   - `isutcnt` and `isstdcnt` must be `0` or equal to `typecnt`.
   - Every `type_idx` must satisfy `< typecnt`.
   - Every `ttinfo.utoff` must satisfy `-86399 <= utoff <= 86399`, `isdst` in `0..=1`, and
     `abbrind < charcnt` with a NUL terminator found within `charcnt`.
   - Transitions must be non-decreasing (strictly ascending in valid TZif; unsorted input fails
     `invalid_tzif`).
3. **v1 vs v2/v3**:
   - v1 (`\0`): parses 32-bit big-endian signed transition timestamps.
   - v2/v3 (`'2'` / `'3'`): skips the validated v1 block, verifies the second `"TZif"` header with
     matching version, parses 64-bit big-endian transition timestamps, and parses the trailing
     `\n<POSIX_TZ>\n` footer string.
4. **POSIX TZ footer parser & evaluator**:
   - Handles unquoted alphabetic (`EST`, `EDT`) and `<...>` quoted (`<+0530>`, `<-03>`)
     abbreviations.
   - Handles inverted POSIX offset signs (`EST5` = `-05:00`, `IST-5:30` = `+05:30`) with optional
     minutes and seconds.
   - Handles optional DST rule with `M m.n.d[/time]`, `Jn[/time]`, and `n[/time]` (0-based Julian),
     including negative and extended transition hours (`-167..=+167`, e.g. `/-1`, `/24`, `/26`,
     `/50`) and southern-hemisphere rules where DST start occurs later in the calendar year than
     DST end (`M10.1.0,M4.1.0/3`).
   - Evaluates the active rule for `[year - 1, year, year + 1]` and selects the last transition
     `<= instant`, uniformly supporting northern, southern, and year-boundary transitions.

### 4.3 Embedded tzdb Snapshot + System Loader + `TimeZone.local()` (`tzdb.cx`)

- **Reproducible snapshot**: `scripts/gen_tzdata.py` compiles/packs slimmed RFC 8536/9636 TZif
  v2/v3 payloads for all IANA zones (canonical + link aliases deduplicated by payload hash) and the
  Windows `TimeZoneKeyName` -> IANA ID table into `stdlib/std/time/zone/tzdb_data.cx`.
- **Zone ID validation (`validate_zone_id`)**:
  - Length `1..=255`, ASCII `[A-Za-z0-9_+\-/]` only.
  - Rejects leading/trailing `/`, empty segments (`//`), `.` or `..` segments, `\`, `:`, and NUL.
- **Lookup order (`TimeZone.get(id)`)**:
  1. `"UTC"` / `"Z"` fast path -> `TimeZone.utc()`.
  2. Validate `id` via `validate_zone_id` (traversal attempts fail `.unknown_zone` before any FS call).
  3. On POSIX, if `TZDIR` env var is set, non-empty, NUL-free, and resolves via `fs::canonical`,
     attempt confined load from `$TZDIR/<id>`.
  4. Check embedded compact IANA snapshot (O(log N) binary search over sorted names, zero syscalls).
  5. Fallback to POSIX `/usr/share/zoneinfo/<id>` for any zone added on the host outside the
     embedded snapshot.
- **System file confinement**:
  - `File.final_path()` is checked against `fs::canonical(root_dir)` to ensure symlinks cannot
    escape the zoneinfo root directory.
  - File metadata must report a regular file, and reading is bounded to `MAX_TZIF_BYTES + 1` bytes
    (failing `.limit_exceeded` if oversized).
- **`TimeZone.local()`**:
  - **Windows**: calls `GetDynamicTimeZoneInformation` (`kernel32.dll`), maps `TimeZoneKeyName`
    through the embedded Windows->IANA table to `TimeZone.get(iana_id)`; if unmapped or disabled,
    synthesizes a rule/fixed `TimeZone` from `Bias` / `StandardBias` / `DaylightBias` /
    `StandardDate` / `DaylightDate`.
  - **POSIX**: checks `TZ` env var (safe zone ID, `:zone`, or POSIX TZ string); otherwise reads
    `/etc/localtime` (extracting the zone ID if it is a symlink into `zoneinfo/`), falling back to
    UTC if unavailable.

### 4.4 `ZonedDateTime`, DST-Correct Arithmetic, RFC 3339 / RFC 9557 (`zoned.cx`)

- **Local -> Instant resolution**:
  Inspects all constant-offset intervals `(prev_utc, next_utc, offset)` overlapping
  `[local_secs - 90_000, local_secs + 90_000]` (covering both TZif historical transitions and
  POSIX TZ future rules):
  - 1 matching interval -> unique instant.
  - >= 2 matching intervals -> ambiguous fold (`.earlier`/`.compatible` pick earliest instant,
    `.later` picks latest instant, `.reject` fails `.ambiguous_local_time`).
  - 0 matching intervals -> nonexistent gap (`.compatible`/`.later` shift forward by gap size
    into post-transition offset, `.earlier` shifts backward into pre-transition offset, `.reject`
    fails `.nonexistent_local_time`).
- **Arithmetic**:
  - Instant arithmetic (`add_duration`, `sub_duration`, `duration_since`): operates on `SystemTime`
    and projects back into `zone`, preserving exact elapsed physical time across DST transitions.
  - Civil arithmetic (`add_days`, `add_months`, `add_years`): operates on `LocalDateTime` and
    re-resolves in `zone` with `Disambiguation`, preserving wall-clock time-of-day across DST.
- **RFC 3339 / RFC 9557**:
  - `parse_rfc9557(text)` / `parse(text)` (`string::Parse`): accepts
    `YYYY-MM-DD[T|t| ]HH:MM:SS[.frac](Z|z|±HH:MM)[[[!]ZoneId]|[[!]key=val]...]` (and pure
    RFC 3339 without `[ZoneId]` -> `UTC` or fixed-offset `TimeZone`). When both an explicit
    numeric offset (`±HH:MM`) and `[ZoneId]` are present, verifies the offset matches the zone's
    offset at that UTC instant (allowing e.g. `-04:00[America/New_York]` vs
    `-05:00[America/New_York]` to disambiguate fall-back folds and rejecting mismatched offsets).
    Rejects unknown critical extensions (`[!key=val]`) and malformed brackets with `.invalid_format`.
  - `format_rfc9557()` / `to_string()`: formats `YYYY-MM-DDTHH:MM:SS[.frac](Z|±HH:MM)[ZoneId]`.
  - `format_rfc3339()`: formats `YYYY-MM-DDTHH:MM:SS[.frac](Z|±HH:MM)` without bracketed zone.

---

## 5. Verification & Performance Targets

- Multi-target `cruxc check` on `windows-x64`, `linux-x64`, and `macos-arm64`.
- `fmt-cx.exe --check`, `cruxc doc`, `cruxc check --doc-check` (0 `E*` diagnostics in `stdlib/std/time/`), and `gen_std_index.py --check`.
- Release `-O2` throughput benchmarks (Windows x64, `--release`):
  - `TimeZone.get("America/New_York")` (embedded tzdb binary search + TZif parse): **3,496 ns/op** (**285,965 ops/sec**)
  - `TimeZone.offset_at(SystemTime)`: **58 ns/op** (**17,052,595 ops/sec**)
  - `ZonedDateTime.from_system_time`: **1,187 ns/op** (**841,881 ops/sec**)
  - `ZonedDateTime.from_local` (civil -> instant with DST resolution): **1,755 ns/op** (**569,764 ops/sec**)
  - `ZonedDateTime.format_rfc9557`: **517 ns/op** (**1,932,680 ops/sec**)
  - `ZonedDateTime.parse_rfc9557` (includes `TimeZone.get`): **3,525 ns/op** (**283,650 ops/sec**)
