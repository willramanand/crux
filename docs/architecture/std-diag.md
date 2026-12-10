# `std::diag` Design (G1.5)

Status: design + implementation target (`stdlib/std/diag.cx` and `stdlib/std/diag/{value,metric,trace,listener}.cx`).
Model: `.NET System.Diagnostics` (`Meter` / instruments / `MeterListener`, `ActivitySource` / `Activity` / `ActivityListener`) adapted to Clynx idioms (`fails`/`try`, RAII `drop fn`, `ref struct` borrows, explicit `&SpanContext?` propagation without thread-locals, `Share + Transfer` concurrency, and pay-for-what-you-use module layering).

---

## 1. Goals & Non-Goals

- **Vendor-neutral instrumentation API in `std`**: HTTP servers, SQL drivers, task runtimes, and packages can emit metrics and trace spans using canonical std types without depending on any exporter, serialization format, or network transport (OTLP, Prometheus, OpenMetrics, StatsD, etc. live in packages such as `tally`).
- **Zero-cost no-op default**: When no `MetricListener` is registered, counter/gauge/histogram recording performs a single atomic load + predicted-not-taken branch and returns with **zero heap allocations** (target `<= 2-3 ns` in Release `-O2`). When no `TraceListener` is registered, `Tracer.start_span` returns an inert **zero-alloc** `Span` without reading clocks or OS CSPRNG.
- **Explicit context propagation (C6)**: Consistent with `docs/architecture/std-context.md` §10 C6, there is no Go-style `Context` value bag and no hidden thread-local ambient span stack. Callers pass `parent: &SpanContext?` explicitly.
- **Safe listener lifecycle**: Registering a `MetricListener` or `TraceListener` returns an RAII `ListenerGuard` whose `drop fn` unregisters the listener and waits for any in-flight invocation on other threads to finish (matching `std::context::DoneHook` lifetime safety), while allowing same-thread self-drop without deadlocking.
- **Backward compatibility**: `std::log` (`JsonLogger`, `Level`, `Field`) remains unchanged and independent.

---

## 2. Module Structure & Pay-For-What-You-Use

```text
stdlib/std/diag.cx              # facade: re-exports public types and functions (Layer: os)
stdlib/std/diag/value.cx        # ValueKind, Value, Tag, OwnedValue, OwnedTag (Layer: coll)
stdlib/std/diag/metric.cx       # Meter, InstrumentKind, InstrumentInfo, MetricValue, Counter/Gauge/Histogram (Layer: coll + atomics)
stdlib/std/diag/trace.cx        # TraceId, SpanId, SpanContext, W3C traceparent, SpanKind, SpanStatus, SpanEvent, SpanRecord, Tracer, Span (Layer: os)
stdlib/std/diag/listener.cx     # MetricListener, TraceListener, ListenerGuard, register_* (Layer: os)
```

### Dependency DAG & Linkage Isolation

```text
value  <--  metric  <--  listener  <--  diag (facade)
  ^                         ^
  +-------  trace  ---------+
```

- `std::diag::value` depends only on `std::fmt`, `std::ops`, and `std::string`.
- `std::diag::metric` depends only on `std::atomic`, `std::fmt`, `std::ops`, `std::string`, `std::sync::arc`, and `std::diag::value`. Programs that instrument metrics without registering listeners or using tracing pull **zero** `std::random::os` (OS CSPRNG), `std::time::Instant`, `std::sync::{Mutex, Condvar, Once}`, or `std::thread` linkage.
- `std::diag::trace` depends on `std::atomic`, `std::collection`, `std::fmt`, `std::hash`, `std::io`, `std::memory`, `std::ops`, `std::random::os`, `std::string`, `std::sync::arc`, `std::time::{Duration, Instant}`, and `std::diag::value`.
- `std::diag::listener` imports `metric` and `trace`, maintains the lazy `Once<Registry<...>>` listener tables, and publishes dispatch function pointers into `metric` and `trace` atomics when the first listener is registered—avoiding any circular module dependencies.

---

## 3. Attributes / Tags (`std::diag::value`)

Hot-path metric and span tag sites should never allocate on the heap when passing stack arrays of key-value pairs.

```crux
pub enum ValueKind: u8 impl ops::Eq, fmt::Describe {
    i64 = 0,
    u64 = 1,
    f64 = 2,
    bool = 3,
    str = 4,
}

/// Borrowed attribute value; `str` borrows a `StringView` so stack `Slice<Tag>`
/// instrumentation performs zero heap allocations.
pub ref enum Value impl ops::Eq {
    i64 { pub value: i64 },
    u64 { pub value: u64 },
    f64 { pub value: f64 },
    bool { pub value: bool },
    str { pub value: StringView },
}

/// Stack-slice friendly attribute key-value pair.
pub ref struct Tag impl ops::Eq {
    pub key: StringView;
    pub value: Value;
}
```

Convenience constructors on `Tag` tie borrows cleanly via `from`:
- `Tag.of(key: StringView, value: Value): Tag from key, value`
- `Tag.i64(key: StringView, value: i64): Tag from key`
- `Tag.u64(key: StringView, value: u64): Tag from key`
- `Tag.f64(key: StringView, value: f64): Tag from key`
- `Tag.bool(key: StringView, value: bool): Tag from key`
- `Tag.str(key: StringView, value: StringView): Tag from key, value`

For spans and async exporters that retain tags past the caller's stack frame, `value.cx` provides owned counterparts (`Share + Transfer`):

```crux
pub enum OwnedValue impl ops::Eq {
    i64 { pub value: i64 },
    u64 { pub value: u64 },
    f64 { pub value: f64 },
    bool { pub value: bool },
    str { pub value: String },
}

pub struct OwnedTag impl ops::Eq {
    pub key: String;
    pub value: OwnedValue;
}
```

Conversions: `Value.to_owned(&self): OwnedValue`, `Tag.to_owned(&self): OwnedTag`, `OwnedValue.as_value(&self): Value from self`, `OwnedTag.as_tag(&self): Tag from self`.

---

## 4. Metrics (`std::diag::metric`)

### 4.1 Types

```crux
pub enum InstrumentKind: u8 impl ops::Eq, fmt::Describe {
    counter_u64 = 0,
    counter_f64 = 1,
    gauge_i64 = 2,
    gauge_f64 = 3,
    histogram_f64 = 4,
}

pub struct InstrumentInfo {
    pub meter_name: String;
    pub meter_version: String;
    pub name: String;
    pub unit: String;
    pub description: String;
    pub kind: InstrumentKind;
}

pub enum MetricValue impl ops::Eq {
    counter_u64 { pub delta: u64 },
    counter_f64 { pub delta: f64 },
    gauge_i64 { pub value: i64 },
    gauge_f64 { pub value: f64 },
    histogram_f64 { pub value: f64 },
}
```

`Meter` holds `AtomicShared<MeterInfo>` (`name`, `version`) and constructs instruments holding `AtomicShared<InstrumentInfo>`:

- `Meter.new<ref N: Text, ref V: Text>(name: N, version: V): Meter`
- `Meter.counter<ref N: Text, ref U: Text, ref D: Text>(self: &Self, name: N, unit: U, description: D): Counter`
- `Meter.counter_f64<ref N: Text, ref U: Text, ref D: Text>(self: &Self, name: N, unit: U, description: D): CounterF64`
- `Meter.gauge<ref N: Text, ref U: Text, ref D: Text>(self: &Self, name: N, unit: U, description: D): Gauge`
- `Meter.gauge_f64<ref N: Text, ref U: Text, ref D: Text>(self: &Self, name: N, unit: U, description: D): GaugeF64`
- `Meter.histogram<ref N: Text, ref U: Text, ref D: Text>(self: &Self, name: N, unit: U, description: D): Histogram`

All instrument handles (`Counter`, `CounterF64`, `Gauge`, `GaugeF64`, `Histogram`) are `Share + Transfer` and `.clone()`-able (refcount bump only).

Recording methods:
- `Counter.add(self: &Self, delta: u64, tags: Slice<Tag>)` (plus `Counter.inc(self: &Self, tags: Slice<Tag>)`)
- `CounterF64.add(self: &Self, delta: f64, tags: Slice<Tag>)` (ignores negative or `NaN` deltas to preserve counter monotonicity)
- `Gauge.set(self: &Self, value: i64, tags: Slice<Tag>)`
- `GaugeF64.set(self: &Self, value: f64, tags: Slice<Tag>)`
- `Histogram.record(self: &Self, value: f64, tags: Slice<Tag>)` (ignores `NaN` values)

### 4.2 No-Op Fast Path

`metric.cx` keeps a cache-line aligned atomic counter:

```crux
@layout::align(64)
static METRIC_ENABLED: Atomic<u32> = Atomic.new(0);
```

Each recording method checks `if (METRIC_ENABLED.load_explicit(.acquire) == 0) { return; }` before touching `self.info` or calling the cold dispatch helper. On x86-64 this compiles to a single `mov` + `test` + predicted-not-taken branch (~1 ns, 0 allocations). When listeners are active, `dispatch_metric` receives `&InstrumentInfo`, `MetricValue`, and the caller's `Slice<Tag>` directly without copying tags to the heap.

---

## 5. Tracing (`std::diag::trace`)

### 5.1 Identifiers & W3C Trace Context

- `TraceId`: 16-byte identifier (`u8[16]`), `Eq`, `Hash`. Invalid if all 16 bytes are zero (`is_valid()`).
  - `TraceId.zero()`, `TraceId.from_bytes(u8[16])`, `TraceId.random()` (OS CSPRNG via `std::random::os::fill`, rejecting all-zero), `TraceId.from_hex`, `TraceId.to_hex`, `TraceId.write_hex`.
- `SpanId`: 8-byte identifier (`u8[8]`), `Eq`, `Hash`. Invalid if all 8 bytes are zero (`is_valid()`).
  - `SpanId.zero()`, `SpanId.from_bytes(u8[8])`, `SpanId.random()`, `SpanId.from_hex`, `SpanId.to_hex`, `SpanId.write_hex`.
- `SpanContext`:
  ```crux
  pub const TRACE_FLAG_SAMPLED: u8 = 1;

  pub struct SpanContext impl ops::Eq {
      pub trace_id: TraceId;
      pub span_id: SpanId;
      pub trace_flags: u8;
      pub is_remote: bool;
  }
  ```
- **W3C Trace Context (`traceparent`)**:
  - `SpanContext.parse_traceparent<ref S: Text>(header: S): SpanContext fails TraceContextError`
    - Enforces W3C `traceparent` format `00-<32 lowercase hex>-<16 lowercase hex>-<2 lowercase hex>` (55 ASCII bytes).
    - Rejects wrong length, missing `'-'` delimiters, uppercase or non-hex bytes (`invalid_hex`), version `"ff"` or non-`"00"` (`unsupported_version`), all-zero `trace-id` (`zero_trace_id`), and all-zero `span-id` (`zero_span_id`).
    - Sets `is_remote = true`.
  - `SpanContext.format_traceparent(self: &Self): String` & `SpanContext.write_traceparent<ref W: io::Write>(self: &Self, w: &mut W) fails io::Error` format `"00-{32-hex}-{16-hex}-{2-hex}"`.

### 5.2 Spans & RAII Lifecycle

```crux
pub enum SpanKind: u8 impl ops::Eq, fmt::Describe {
    internal = 0,
    server = 1,
    client = 2,
    producer = 3,
    consumer = 4,
}

pub enum SpanStatusCode: u8 impl ops::Eq, fmt::Describe {
    unset = 0,
    ok = 1,
    error = 2,
}

pub struct SpanStatus impl ops::Eq {
    pub code: SpanStatusCode;
    pub message: String;
}
```

- `Tracer.new<ref N: Text, ref V: Text>(name: N, version: V): Tracer`
- `Tracer.start_span<ref N: Text>(self: &Self, name: N, parent: &SpanContext?, kind: SpanKind): Span`
- `Tracer.start_span_with_tags<ref N: Text>(self: &Self, name: N, parent: &SpanContext?, kind: SpanKind, tags: Slice<Tag>): Span`

**Inert vs Active `Span`:**
- When `TRACE_ENABLED.load_explicit(.acquire) == 0`:
  - `start_span` returns `Span { record: null, context: parent_if_valid ?? SpanContext.invalid() }`.
  - **Zero heap allocations, zero OS RNG calls, zero clock reads.**
  - `span.is_recording()` returns `false`.
  - `span.set_tag`, `span.set_tags`, `span.add_event`, `span.set_status`, `span.set_ok`, `span.set_error`, `span.end`, and `drop fn Span` all check `self.record == null` and return immediately (0 alloc even if `set_error("...")` is called).
- When a `TraceListener` is registered (`TRACE_ENABLED != 0`):
  - `start_span` allocates a `SpanRecord` on the heap (`record: SpanRecord*?`), generates `SpanId.random()` (and `TraceId.random()` if `parent` is `null` or invalid; otherwise inherits `parent.trace_id` and records `parent_span_id`), captures `start_time = Instant.now()`, and marks `context.trace_flags = TRACE_FLAG_SAMPLED`.
  - `span.set_tag` / `set_tags` / `add_event` / `set_status` mutate the owned `SpanRecord` (copying tags into `OwnedTag`, so caller string borrows need not outlive the span).
  - `span.end()` (or `drop fn Span` on scope exit / early return / `try` propagation) takes `self.record`, captures `end_time = Instant.now()`, dispatches `&SpanRecord` to all active `TraceListener`s, and frees the `SpanRecord`. Calling `end()` explicitly disarms `drop fn Span` so a span is never emitted twice.

---

## 6. Listeners & `ListenerGuard` (`std::diag::listener`)

```crux
pub interface MetricListener {
    fn on_metric(self: &Self, info: &InstrumentInfo, value: MetricValue, tags: Slice<Tag>);
}

pub interface TraceListener {
    fn on_span_end(self: &Self, span: &SpanRecord);
}
```

Registration functions:
- `register_metric_listener<L: MetricListener + Share + Transfer>(listener: L): ListenerGuard`
- `register_metric_listener_shared<L: MetricListener + Share + Transfer>(listener: AtomicShared<L>): ListenerGuard`
- `register_trace_listener<L: TraceListener + Share + Transfer>(listener: L): ListenerGuard`
- `register_trace_listener_shared<L: TraceListener + Share + Transfer>(listener: AtomicShared<L>): ListenerGuard`

### Thread-Safe Registration, Dispatch, and `ListenerGuard` Drop Contract

Each registry (`METRIC_REG`, `TRACE_REG`) is lazily initialized via `Once<Registry<...>>` and protected by `Mutex` + `Condvar`:
- Each slot stores `{ gen: u32, in_free: bool, listener: AtomicShared<ErasedListener>?, active_tids: ArrayList<(tid: u64, gen: u32)> }`.
- **Dispatch**:
  1. Under `mu`, snapshot `(slot, gen, listener.clone())` for every occupied slot and append `(thread::current_id().as_u64(), gen)` to each snapshotted slot's `active_tids` (stack-fast-path for 1 active listener avoids heap allocation for the snapshot).
  2. Release `mu` and invoke every snapshotted listener outside the lock.
  3. Re-acquire `mu`, remove one matching `(tid, gen)` from each snapshotted slot's `active_tids`, recycle `slot` into `free` if `listener == null && active_tids.len() == 0 && !in_free`, and call `cv.notify_all()`.
- **`drop fn ListenerGuard`**:
  1. If `self.slot == NO_SLOT` (detached or already dropped), return.
  2. Under `mu`, if `slots[slot].gen == self.gen` and `slots[slot].listener != null`: take the `AtomicShared` out, bump `gen` (ABA prevention), and update `METRIC_ENABLED` / `TRACE_ENABLED` (`.release`).
  3. Wait on `cv` while `slots[slot].active_tids` contains any entry with `tid != current_tid && entry.gen == self.gen`.
     - **Cross-thread safety**: If another thread is currently inside the listener callback for that generation, `drop fn ListenerGuard` blocks until that thread finishes and removes its `(tid, gen)`, guaranteeing no invocation runs on another thread after the guard is dropped.
     - **Same-thread self-drop**: If the callback itself drops its own `ListenerGuard`, its own `tid` equals `current_tid`, so the wait condition does not block and avoids self-deadlock; the slot is NOT pushed to `free` until the in-flight dispatch finishes and removes `(current_tid, self.gen)`, and the in-flight `AtomicShared` clone on the call stack keeps the listener object alive until the callback returns.
  4. Once the wait loop finishes, push `slot` to `free` only if `listener == null && active_tids.len() == 0 && !in_free` (otherwise the last finishing `dispatch` recycles it).
  5. Drop the taken `AtomicShared` outside `mu` so listener destructors may freely acquire locks or register/unregister other listeners.
- `ListenerGuard.detach(var self: Self)` disarms the guard so the listener stays registered for the rest of the process lifetime.

---

## 7. Relationship to `std::log` & Integration with `tally`

### `std::log` Compatibility

`std::log` (`JsonLogger`, `Level`, `Field`) is unchanged and remains a standalone structured JSON-lines logger. Callers correlating logs with traces pass trace/span hex strings as fields explicitly (`Field.of("trace_id", trace_hex.view())`), keeping `std::log` decoupled from `std::diag`.

### How `tally` (OTLP Exporter Package) Plugs In

`tally` implements `std::diag::MetricListener` and `std::diag::TraceListener` in user/package space without any `std` dependency on HTTP, gRPC, or protobuf:

```crux
// Inside package `tally`:
// 1. Implement `MetricListener`: aggregate `MetricValue` + `tags` into OTLP metric points
//    keyed by `(info.meter_name, info.name, tags)`.
// 2. Implement `TraceListener`: push cloned/moved `SpanRecord` snapshots into a bounded
//    ring/channel drained by a background OTLP HTTP/gRPC exporter thread.
// 3. Register on startup and store `ListenerGuard`s inside `tally::TelemetryHandle`:
//      let m_guard = diag::register_metric_listener_shared(metric_exporter.clone());
//      let t_guard = diag::register_trace_listener_shared(trace_exporter.clone());
// 4. On `TelemetryHandle` drop / shutdown, drop the `ListenerGuard`s first (waiting for
//    any in-flight instrumentation callbacks to finish), then flush and close the exporters.
```

---

## 8. Performance Measurements (Release `-O2`)

Measured via `cruxc build benchmarks/diag/diag_bench.cx --bench --release` on Windows (`windows-x64`, 25 samples per benchmark):

| Operation | Mode / Condition | Median (ns/op) | Min (ns/op) | Heap Allocs | Target |
|---|---|---|---|---|---|
| `Counter.add` (empty tags) | No listener (no-op) | `2.26` | `1.39` | 0 | `<= 2-3 ns` |
| `Counter.add` (2 stack `Tag`s) | No listener (no-op) | `2.51` | `1.13` | 0 | `<= 2-3 ns` |
| `Gauge.set` (2 stack `Tag`s) | No listener (no-op) | `2.51` | `1.33` | 0 | `<= 2-3 ns` |
| `Histogram.record` (2 stack `Tag`s) | No listener (no-op) | `2.51` | `2.51` | 0 | `<= 2-3 ns` |
| `Tracer.start_span` + `drop` | No listener (no-op) | `6.36` | `6.09` | 0 | `<= 3-10 ns` |
| `Tracer.start_span` + `set_tag` + `drop` | No listener (no-op) | `8.09` | `5.68` | 0 | `<= 3-10 ns` |
| `Counter.add` (2 stack `Tag`s) | Active `MetricListener` (1) | `72.47` | `70.71` | 0 (hot path) | — |
| `Tracer.start_span` + `set_tag` + `drop` | Active `TraceListener` (1) | `712.10` | `689.07` | span + tags | — |
