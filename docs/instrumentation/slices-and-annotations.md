# Recording slices, instants, annotations, and callstacks

Prerequisites: initialize the SDK and register at least one category. If you
have not done that yet, start with the
[C SDK](/docs/getting-started/c-sdk.md),
[Java SDK](/docs/getting-started/java-sdk.md), or
[Rust SDK](/docs/getting-started/rust-sdk.md) guide.

## {#sync-slices} Record a synchronous slice

A synchronous slice measures an operation that starts and ends on the same thread. Nested slices on one thread form a callstack-like timeline in the Perfetto UI.

<?tabs>

TAB: C

```c
void DrawPlayer(uint64_t player_number) {
  PERFETTO_TE(rendering, PERFETTO_TE_SLICE_BEGIN("DrawPlayer"),
              PERFETTO_TE_ARG_UINT64("player_number", player_number));
  // ... work ...
  PERFETTO_TE(rendering, PERFETTO_TE_SLICE_END());
}
```

<!-- TODO(sashwinbalaji): add support for a pure-C scoped cleanup macro (using __attribute__((cleanup))) and auto-named __func__ slices in te_macros.h. -->

TAB: Java

Java has no RAII destructors, so wrap the slice body in `try` / `finally`.
Otherwise an uncaught exception skips `end()` and leaves an open slice on the
thread stack:

```java
void drawPlayer(long playerNumber) {
  PerfettoTrace.begin(RENDERING, "DrawPlayer")
      .addArg("player_number", playerNumber)
      .emit();
  try {
    // ... work ...
  } finally {
    PerfettoTrace.end(RENDERING).emit();
  }
}
```

Kotlin callers use the same Java API directly. You can wrap `begin` / `end` in a small local `inline` helper.

<!-- TODO(sashwinbalaji): add support for an AutoCloseable or scoped helper in dev.perfetto.sdk. -->

TAB: Rust

Use `scoped_track_event!` for automatic end-on-drop slices, or `track_event_begin!` / `track_event_end!` for manual boundaries. You can also use `#[tracefn("category")]` from `perfetto-sdk-derive` to trace a function and its arguments:

```rust
use perfetto_sdk::{scoped_track_event, track_event::*};
use perfetto_sdk_derive::tracefn;

fn draw_frame(frame_id: u64) {
    scoped_track_event!("rendering", "DrawFrame", |ctx: &mut EventContext| {
        ctx.add_debug_arg("frame_id", TrackEventDebugArg::Uint64(frame_id));
    });
    draw_player(1, 12.5);
}

#[tracefn("rendering")]
fn draw_player(player_number: u64, x: f64) {
    // Emits a "draw_player" slice with debug.player_number and debug.x.
}
```

TAB: C++ (C SDK)

When the enclosing scope exits in C++17 files using `perfetto_c.h` (or `perfetto/public/te_macros.h`), `PERFETTO_TE_SCOPED` emits `PERFETTO_TE_SLICE_END()` automatically:

```cpp
void DrawPlayer(uint64_t player_number) {
  PERFETTO_TE_SCOPED(rendering, PERFETTO_TE_SLICE("DrawPlayer"),
                     PERFETTO_TE_ARG_UINT64("player_number", player_number));
  // ... work ...
}
```

WARNING: Do not pass a custom track extra (`PERFETTO_TE_NAMED_TRACK`,
`PERFETTO_TE_REGISTERED_TRACK`, or `PERFETTO_TE_NESTED_TRACKS`) to
`PERFETTO_TE_SCOPED`. The begin event goes to your custom track, and the
destructor emits `PERFETTO_TE_SLICE_END()` on the default thread track. That
closes an unrelated slice. Use paired `PERFETTO_TE_SLICE_BEGIN` /
`PERFETTO_TE_SLICE_END` calls with the same track extra instead.

<!-- TODO(sashwinbalaji): add support for track parameters and __COUNTER__ in PERFETTO_TE_SCOPED in te_macros.h. -->

</tabs?>

## {#instants} Record an instant event

Use an instant event to mark a zero-duration milestone such as a VSync, cache eviction, or dropped packet.

<?tabs>

TAB: C

```c
PERFETTO_TE(rendering, PERFETTO_TE_INSTANT("VSync"),
            PERFETTO_TE_ARG_UINT64("vsync_id", vsync_id));
```

TAB: Java

```java
PerfettoTrace.instant(RENDERING, "VSync")
    .addArg("vsync_id", vsyncId)
    .emit();
```

TAB: Rust

```rust
track_event_instant!("rendering", "VSync", |ctx: &mut EventContext| {
    ctx.add_debug_arg("vsync_id", TrackEventDebugArg::Uint64(vsync_id));
});
```

</tabs?>

## {#debug-args} Attach debug annotations

Debug annotations attach ad-hoc key-value pairs to any slice or instant event. They appear under **Arguments -> debug** in the Perfetto UI and in the `args` table with a `debug.` prefix.

<?tabs>

TAB: C

The C SDK provides six typed argument macros (`BOOL`, `INT64`, `UINT64`, `DOUBLE`, `STRING`, `POINTER`):

```c
PERFETTO_TE(rendering, PERFETTO_TE_SLICE_BEGIN("SubmitDraw"),
            PERFETTO_TE_ARG_BOOL("wireframe", false),
            PERFETTO_TE_ARG_INT64("bias", -2),
            PERFETTO_TE_ARG_UINT64("vertices", 4096),
            PERFETTO_TE_ARG_DOUBLE("scale", 1.5),
            PERFETTO_TE_ARG_STRING("shader", "pbr_lit"),
            PERFETTO_TE_ARG_POINTER("mesh_ptr", (uintptr_t)mesh));
```

<!-- TODO(sashwinbalaji): add support for type-generic PERFETTO_TE_ARG and length-delimited string/bytes debug args in te_macros.h. -->

TAB: Java

`PerfettoTrackEventBuilder.addArg` accepts `long`, `double`, `boolean`, and `String`:

```java
PerfettoTrace.begin(RENDERING, "SubmitDraw")
    .addArg("wireframe", false)
    .addArg("vertices", 4096L)
    .addArg("scale", 1.5)
    .addArg("shader", "pbr_lit")
    .emit();
```

<!-- TODO(sashwinbalaji): add support for uint64 and pointer debug args in PerfettoTrackEventBuilder.java. -->

TAB: Rust

`EventContext::add_debug_arg` accepts all six variants of `TrackEventDebugArg`:

```rust
track_event_begin!("rendering", "SubmitDraw", |ctx: &mut EventContext| {
    ctx.add_debug_arg("wireframe", TrackEventDebugArg::Bool(false));
    ctx.add_debug_arg("bias", TrackEventDebugArg::Int64(-2));
    ctx.add_debug_arg("vertices", TrackEventDebugArg::Uint64(4096));
    ctx.add_debug_arg("scale", TrackEventDebugArg::Double(1.5));
    ctx.add_debug_arg("shader", TrackEventDebugArg::String("pbr_lit"));
    ctx.add_debug_arg("mesh_ptr", TrackEventDebugArg::Pointer(mesh_ptr as usize));
});
```

</tabs?>

![Selected DrawPlayer slice in the Perfetto UI showing debug.player_number and debug.player_name under Arguments](/docs/images/sdk/c-sdk-tutorial-ui.png)

NOTE: Debug annotations attach to slices, instants, state events, and counter
samples. In C, Java, and Rust, Trace Processor imports counter debug args onto
`counter.arg_set_id` under `debug.*`. For high-frequency events or fields queried
by automated metrics, use
[typed protobuf fields](/docs/instrumentation/custom-data-sources-and-protos.md#typed-proto-fields).

## {#dynamic-names} Emit dynamic event names safely

Keep slice names static whenever possible and put variable IDs in debug args or
typed proto fields. Baking dynamic values into event names breaks SQL
`GROUP BY name` aggregations and makes trace points harder to grep in code.

By default, the C and Rust SDKs intern event name strings in a per-thread
`InternMap`. Repeated static names then cost only a small integer ID on the
wire.

WARNING: If you pass unique strings (like `"HandleReq#42"` or URLs) as event
names without disabling interning, `InternMap` grows without bound. That can
cause multi-second rehash stalls in long sessions. Put variable data in a debug
arg, or pass `PERFETTO_TE_NO_INTERN()` / `ctx.set_no_intern()`.

<?tabs>

TAB: C

```c
char dyn_name[64];
snprintf(dyn_name, sizeof(dyn_name), "HandleReq#%u", req_id);
PERFETTO_TE(app, PERFETTO_TE_INSTANT(dyn_name), PERFETTO_TE_NO_INTERN());
```

TAB: Java

With `experimental_raw_proto_events: true`, the Java SDK writes event names inline
without per-thread interning. That option will soon become the default wire
format. Keep event names static and put variable IDs in `.addArg(...)` so SQL
`GROUP BY name` stays clean.

TAB: Rust

```rust
let dyn_name = std::ffi::CString::new(format!("HandleReq#{}", req_id)).unwrap();
track_event!(
    "app",
    TrackEventType::Instant(dyn_name.as_ptr()),
    |ctx: &mut EventContext| {
        ctx.set_no_intern();
    }
);
```

</tabs?>

In long ring-buffer traces, configure periodic incremental state clearing in
`TraceConfig` to bound intern tables for semi-dynamic names:

```protobuf
incremental_state_config {
  clear_period_ms: 5000
}
```

## {#dynamic-categories} Emit events with a runtime category name (C SDK)

When category names are known only at runtime (from a script engine or plugin), pass `PERFETTO_TE_DYNAMIC_CATEGORY` with `PERFETTO_TE_DYNAMIC_CATEGORY_STRING(name)`:

```c
PERFETTO_TE(PERFETTO_TE_DYNAMIC_CATEGORY,
            PERFETTO_TE_INSTANT("DynEvent"),
            PERFETTO_TE_DYNAMIC_CATEGORY_STRING("dynamic.plugin"));
```

WARNING: Dynamic categories have two limits in the C SDK. First, `PERFETTO_TE_DYNAMIC_CATEGORY_STRING` cannot attach category tags. Second, the per-thread dynamic category cache holds 20 entries. After a thread emits more than 20 distinct dynamic categories, lookups take a recursive mutex on every event.

<!-- TODO(sashwinbalaji): add support for dynamic categories with tags in te_macros.h and dynamic categories in dev.perfetto.sdk and Rust perfetto-sdk. -->

## {#source-locations} Attach source file, function, and line numbers

Attach `TrackEvent.source_location` (field 33) using `PERFETTO_TE_PROTO_FIELDS` in C or `set_proto_fields` in Rust. Trace Processor automatically parses `source_location.file_name`, `source_location.function_name`, and `source_location.line_number` into `args`.

<?tabs>

TAB: C

```c
PERFETTO_TE(
    app, PERFETTO_TE_INSTANT("Checkpoint"),
    PERFETTO_TE_PROTO_FIELDS(PERFETTO_TE_PROTO_FIELD_NESTED(
        perfetto_protos_TrackEvent_source_location_field_number,
        PERFETTO_TE_PROTO_FIELD_CSTR(2, __FILE__),
        PERFETTO_TE_PROTO_FIELD_CSTR(3, __func__),
        PERFETTO_TE_PROTO_FIELD_VARINT(4, __LINE__))));
```

<!-- TODO(sashwinbalaji): add support for a PERFETTO_TE_SOURCE_LOCATION() convenience macro and generated source_location.pzc.h in include/perfetto/public/. -->

TAB: Rust

```rust
use perfetto_sdk::protos::trace::track_event::{
    source_location::SourceLocationFieldNumber,
    track_event::TrackEventFieldNumber,
};

track_event_instant!("app", "Checkpoint", |ctx: &mut EventContext| {
    ctx.set_proto_fields(&TrackEventProtoFields {
        fields: &[TrackEventProtoField::Nested(
            TrackEventFieldNumber::SourceLocation as u32,
            &[
                TrackEventProtoField::Cstr(
                    SourceLocationFieldNumber::FileName as u32,
                    file!(),
                ),
                TrackEventProtoField::VarInt(
                    SourceLocationFieldNumber::LineNumber as u32,
                    line!() as u64,
                ),
            ],
        )],
    });
});
```

</tabs?>

## {#callstacks} Capture inline and weighted callstacks

You can attach a callstack and an optional additive weight (such as bytes allocated) to a track event. The Perfetto UI displays the stack trace in the selection panel and builds a weighted flamegraph for area selections.

WARNING: Unwinding a stack trace (such as `Thread.currentThread().getStackTrace()`) and encoding it is much slower than emitting a plain event. Reserve inline callstacks for low-frequency diagnostics or debug builds.

<?tabs>

TAB: C

Pass `TrackEvent.callstack` (field 55, `InlineCallstack`) and optionally
`TrackEvent.callstack_weight` (field 57, `double`) via
`PERFETTO_TE_PROTO_FIELDS`:

```c
PERFETTO_TE(
    app, PERFETTO_TE_INSTANT("AllocSample"),
    PERFETTO_TE_PROTO_FIELDS(
        PERFETTO_TE_PROTO_FIELD_DOUBLE(
            perfetto_protos_TrackEvent_callstack_weight_field_number, 4096.0),
        PERFETTO_TE_PROTO_FIELD_NESTED(
            perfetto_protos_TrackEvent_callstack_field_number,
            PERFETTO_TE_PROTO_FIELD_NESTED(
                1 /* frames */,
                PERFETTO_TE_PROTO_FIELD_CSTR(1 /* function_name */, "main"),
                PERFETTO_TE_PROTO_FIELD_CSTR(2 /* source_file */, "app.c"),
                PERFETTO_TE_PROTO_FIELD_VARINT(3 /* line_number */, 42)))));
```

<!-- TODO(sashwinbalaji): add support for PERFETTO_TE_INLINE_CALLSTACK and PERFETTO_TE_CALLSTACK_WEIGHT convenience macros in te_macros.h. -->

TAB: Java

```java
// Unweighted callstack:
PerfettoTrace.expensiveDebugCallStack(
        RENDERING, "SlowPath", Thread.currentThread().getStackTrace())
    .emit();

// Weighted callstack (for example bytes allocated). Set weight on all events of
// a track or none of them; weighted and unweighted samples are not mixed.
PerfettoTrace.expensiveDebugCallStack(
        RENDERING, "TextureAlloc", Thread.currentThread().getStackTrace(), 4096.0)
    .addArg("frame_id", frameId)
    .emit();
```

TAB: Rust

Use `ctx.set_proto_fields` with `TrackEventFieldNumber::Callstack` (55) and
`TrackEventProtoField::{Nested, Cstr, VarInt}` (`1 = function_name`,
`2 = source_file`, `3 = line_number`) for unweighted inline callstacks. To
attach `callstack_weight` (57, `double`), use `trace_for_category!` and
`TrackEvent::set_callstack_weight`. `TrackEventProtoField` does not expose a
`Double` variant yet.

</tabs?>

Clicking an event with an inline callstack shows its frames directly in the Perfetto UI:

![TextureAlloc event selected in the Perfetto UI showing Java stack frames under Callstack](/docs/images/sdk/java-callstack-ui.png)

Area-selecting a track containing weighted callstacks opens the Track Event Callstacks flamegraph tab:

![Weighted inline callstack flamegraph in the Perfetto UI](/docs/images/synthetic-track-event-callstack-weight.png)

## {#verify-sql} Verify slices, annotations, and callstacks in SQL

Query slices with debug annotations and source locations:

```sql
SELECT
  s.name,
  s.category,
  a.key,
  a.display_value AS val
FROM slice s
LEFT JOIN args a ON s.arg_set_id = a.arg_set_id
ORDER BY s.ts, a.key;
```

Example output:

```text
name          category        key                             val
SubmitDraw    rendering       debug.bias                      -2
SubmitDraw    rendering       debug.mesh_ptr                  0x7ffd5b71f9d4
SubmitDraw    rendering       debug.scale                     1.5
SubmitDraw    rendering       debug.shader                    pbr_lit
SubmitDraw    rendering       debug.vertices                  4096
SubmitDraw    rendering       debug.wireframe                 false
HandleReq#42  app             [NULL]                          [NULL]
DynEvent      dynamic.plugin  [NULL]                          [NULL]
Checkpoint    app             source_location.file_name       app.c
Checkpoint    app             source_location.function_name   EmitCheckpoint
Checkpoint    app             source_location.line_number     42
```

Query weighted inline callstack records and resolved frame names:

```sql
SELECT
  s.name AS event_name,
  c.weight,
  f.name AS leaf_frame
FROM __intrinsic_track_event_callstacks c
JOIN slice s ON c.slice_id = s.id
JOIN stack_profile_callsite cs ON c.callsite_id = cs.id
JOIN stack_profile_frame f ON cs.frame_id = f.id;
```

## See also

- [C SDK API and macro reference](/docs/reference/c-sdk-api.md)
- [Java / Android SDK API reference](/docs/reference/java-sdk-api.md)
- [Rust SDK API reference](/docs/reference/rust-sdk-api.md)
- [Typed protobuf fields and custom data sources](/docs/instrumentation/custom-data-sources-and-protos.md)
