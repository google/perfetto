# Rust SDK API reference

NOTE: The Rust SDK is community-maintained by
[David Reveman](https://github.com/dreveman) and other Meta engineers and
published on crates.io as [`perfetto-sdk`](https://crates.io/crates/perfetto-sdk).
It wraps the official Perfetto C SDK (`libperfetto_c`) and requires Rust 1.85+
(edition 2024).

## {#crates} Crates and Cargo features

| Crate | Path and purpose |
| --- | --- |
| `perfetto-sdk` | `/contrib/rust-sdk/perfetto`. Safe Rust API for producers, tracing sessions, track events, custom data sources, and ProtoZero encoding/decoding. |
| `perfetto-sdk-sys` | `/contrib/rust-sdk/perfetto-sys`. Low-level `unsafe` FFI bindings to `libperfetto_c`. |
| `perfetto-sdk-derive` | `/contrib/rust-sdk/perfetto-derive`. `#[tracefn]` proc macro for automatic function tracing and parameter capture. |
| `tracing-perfetto-sdk` | `/contrib/rust-sdk/tracing-perfetto`. `tracing-subscriber` Layer bridging Rust's `tracing` crate to Perfetto. |
| `perfetto-sdk-protos-gpu` | `/contrib/rust-sdk/perfetto-protos-gpu`. GPU counter, render stage, Vulkan, and `gpu_api` TrackEvent extension bindings. |
| `perfetto-sdk-protos-trace-processor` | `/contrib/rust-sdk/perfetto-protos-trace-processor`. Trace Processor protobuf bindings. |

### Cargo features (perfetto-sdk)

- `vendored` (enabled by default): compiles and statically links bundled
  `perfetto_c` with no external system libraries. To link an external
  `libperfetto_c` instead, set `default-features = false` and export
  `PERFETTO_SYS_LIB_DIR` and `PERFETTO_SYS_INCLUDE_DIR`.
- `intrinsics` (disabled by default, nightly Rust): enables
  `core::intrinsics::{likely, unlikely}` branch hints on the disabled fast path.

## {#producer} Producer (perfetto_sdk::producer)

| Symbol | Details |
| --- | --- |
| `Backends` | Bitflags `Backends::IN_PROCESS` and `Backends::SYSTEM` (combine with `\|`). |
| `ProducerInitArgsBuilder` | `.new()`, `.backends(b)`, `.shmem_size_hint_kb(kb)` (multiple of 4 KiB, max 32 MiB), `.machine_id(id)`, `.build()`. |
| `Producer::init(&args)` | Initializes global Perfetto producer backends. |
| `Producer::activate_trigger(name, ttl)` | Returns `Result<(), ProducerError>`. Activates a named trigger on all connected backends. |

## {#track-event} TrackEvent categories and macros (perfetto_sdk::track_event)

### Initialization and category macros

- `TrackEvent::init()` initializes the `track_event` data source (idempotent).
- `TrackEvent::publish_categories()` publishes manual category updates.
- `track_event_categories! { pub mod my_cats { ("name", "desc", ["tag1"]), ... } }`
  generates `register() -> Result<(), TrackEventError>`, `unregister()`,
  `category_index(&str)`, `is_category_enabled(usize)`, and
  `set_category_callback(usize, cb)`. Alias the module into scope as
  `use my_cats as perfetto_te_ns;`.
- `track_event_category_enabled!("cat")` runs a relaxed atomic check returning
  `bool`.
- `track_event_set_category_callback!("cat", move |inst_id, enabled, global_changed| { ... })`
  registers a category state callback.

### Emission macros

| Macro | Details |
| --- | --- |
| `track_event_instant!` | `("cat", "name"[, \|ctx\| { ... }])`. Emits an instant event. |
| `track_event_begin!` | `("cat", "name"[, \|ctx\| { ... }])`. Begins a duration slice. |
| `track_event_end!` | `("cat"[, \|ctx\| { ... }])`. Ends the innermost slice on the track. |
| `scoped_track_event!` | `("cat", "name"[, begin_cb[, end_cb]])`. Emits begin immediately and end via ScopeGuard on drop. When using a custom track, pass matching track setup in `end_cb`. |
| `track_event_counter!` | `("cat", \|ctx\| { ... })`. Emits a counter sample (call `ctx.set_track` and `ctx.set_counter`). |
| `track_event!` | `("cat", TrackEventType::..., \|ctx\| { ... })`. Generic emission macro (useful for dynamic `CString` names). |
| `trace_for_category!` | `("cat", \|ctx: &mut TraceContext\| { ... })`. Low-level TrackEvent iterator (`track_seen`, `intern`, `add_packet`). |

### EventContext methods

| Method | Signature |
| --- | --- |
| `add_debug_arg` | `(&mut self, name: &str, arg: TrackEventDebugArg) -> &mut Self` (`Bool`, `Uint64`, `Int64`, `Double`, `String(&str)`, `Pointer(usize)`) |
| `set_counter` | `(&mut self, counter: TrackEventCounter) -> &mut Self` (`Int64(i64)`, `Double(f64)`) |
| `set_track` | `(&mut self, track: &TrackEventTrack) -> &mut Self` |
| `set_named_track` | `(&mut self, name: &'static str, id: u64, parent_uuid: u64) -> &mut Self` |
| `set_named_track_with_dynamic_name` | `(&mut self, name: &str, id: u64, parent_uuid: u64) -> &mut Self` |
| `set_nested_tracks` | `(&mut self, tracks: &TrackEventNestedTracks) -> &mut Self` (`Process`, `Thread`, `Named(&str, u64)`, `Registered(&TrackEventTrack)`, `Proto(u64, &[TrackEventProtoField])`) |
| `set_proto_track` | `(&mut self, track: &TrackEventProtoTrack) -> &mut Self` |
| `set_proto_fields` | `(&mut self, fields: &TrackEventProtoFields) -> &mut Self` (`Nested`, `VarInt`, `Cstr`, `Bytes`) |
| `set_flow` / `set_terminating_flow` | `(&mut self, flow: &TrackEventFlow) -> &mut Self` |
| `set_timestamp` | `(&mut self, ts: TrackEventTimestamp) -> &mut Self` (`now()`, `Monotonic`, `Boot`, `Incremental`, `Absolute`, `Custom { id, value }`) |
| `set_flush` / `set_no_intern` | `(&mut self) -> &mut Self` |

### TrackEventTrack and TrackEventFlow

- `TrackEventTrack::process_track_uuid() -> u64`
- `TrackEventTrack::named_track_uuid(name, id, parent_uuid) -> u64`
- `TrackEventTrack::counter_track_uuid(name, parent_uuid) -> u64`
- `TrackEventTrack::register_named_track` / `register_named_track_with_dynamic_name`
- `TrackEventTrack::register_counter_track` / `register_counter_track_with_dynamic_name`
- `TrackEventTrack::uuid(&self) -> u64`
- `TrackEventFlow::process_scoped_flow(id: u64)` and `global_flow(id: u64)` (non-`Copy`)

### Current C-to-Rust parity gaps

These newer C SDK features are not yet exposed as high-level Rust helpers:

- State tracks (`PERFETTO_TE_TYPE_STATE`).
- `EventContext` helpers for `correlation_id` / `correlation_id_str` (pass
  TrackEvent field 52/53 via `set_proto_fields` in the meantime).
- Named-scope flow helpers (`PerfettoTeNamedGlobalFlow` /
  `PerfettoTeNamedProcessScopedFlow`).
- `Double` / `Fixed64` variant on `TrackEventProtoField` (unweighted inline
  callstacks work via `set_proto_fields`, while `callstack_weight` uses
  `trace_for_category!` and `TrackEvent::set_callstack_weight`).
- Structured `CounterTrackParams` / `TrackParams` on `register_*_track` (use
  `TrackEventProtoTrack` / `TrackEventNestedTrack::Proto` in the meantime).

<!-- TODO(sashwinbalaji): add support for state tracks, correlation IDs, named-scope flows, TrackEventProtoField::Double, and TrackParams/CounterTrackParams in contrib/rust-sdk. -->

## {#data-source} Custom data sources (perfetto_sdk::data_source)

- `DataSource::new()` / `new_with_incremental_state_type()` exposes
  `.register(name, args)`, `.is_enabled()`, and
  `.trace(|ctx: &mut TraceContext| { ... })`.
- `DataSourceArgsBuilder::new()` configures `.on_setup(cb)`, `.on_start(cb)`,
  `.on_stop(cb)`, `.on_flush(cb)`, `.buffer_exhausted_policy(p)`,
  `.buffer_exhausted_policy_configurable(bool)`, `.will_notify_on_stop(bool)`,
  `.handles_incremental_state_clear(bool)`, `.supports_tracing_v2(bool)`, and
  `.build()`.
- `OnStopArgs::postpone() -> StopGuard` keeps the instance alive until
  `StopGuard` is dropped.
- `OnFlushArgs::postpone() -> FlushGuard` postpones the flush ack until
  `FlushGuard` is dropped.
- `TraceContext` exposes `.add_packet(|pkt: &mut TracePacket| { ... })`,
  `.flush(cb)`, `.instance_index()`, and
  `.with_incremental_state(|ctx, state| { ... })`.
- `DataSourceBufferExhaustedPolicy` values are `Drop`, `StallAndAbort`, and
  `StallAndDrop`.

## {#tracing-session} Tracing sessions (perfetto_sdk::tracing_session)

- `TracingSession::in_process()` / `TracingSession::system() -> Result<TracingSession, TracingSessionError>`
- `session.setup(cfg: &[u8])`
- `session.start_async()` / `session.start_blocking()`
- `session.stop_blocking()`
- `session.flush_async(timeout: Duration, cb)` / `session.flush_blocking(timeout: Duration)`
- `session.read_trace_blocking(cb: impl Fn(&[u8], bool) + Send + Sync + 'static)`
- Drops and destroys the native session automatically on `Drop`.

## {#derive-tracing-gpu} Derive, tracing bridge, and GPU crates

- `perfetto-sdk-derive` provides `#[tracefn("cat")]` (with optional
  `prefix = "..."` and `flush = true`). It wraps the function body with
  begin/end slices and records each parameter via `Debug` as a debug arg.
- `tracing-perfetto-sdk` provides `init()`, `init_in_process()`,
  `init_system()`, and `PerfettoLayer::new()` for
  `tracing_subscriber::registry().with(...)`. Events emit under `"tracing"`.
- `perfetto-sdk-protos-gpu` extends `TracePacket` via `TracePacketExt`
  (`set_gpu_counter_event`, render stages, Vulkan events) and exposes
  `TrackEventExtFieldNumber::GpuApi` + `GpuApi::*` for GPU TrackEvent
  extensions.
