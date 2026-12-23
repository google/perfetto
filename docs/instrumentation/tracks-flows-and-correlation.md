# Tracing async work with custom tracks, flows, and correlation IDs

Default thread tracks fit synchronous call stacks on one thread. Once work hops
across thread pools, async callbacks, or processes, combine three mechanisms:

| Mechanism | Purpose | How it looks in the Perfetto UI |
| --- | --- | --- |
| Custom / nested track | Own timeline row for an async operation or logical subsystem | Dedicated horizontal track (optionally grouped in a collapsible tree) |
| Flow (`FLOW` / `TERMINATING_FLOW`) | Causal link from a producing slice to a consuming slice | Curved arrows connecting slices on selection |
| Correlation ID | Non-causal grouping of events belonging to the same request or frame | Shared slice color and `correlation_id` argument |

## {#async-slices} Record async slices across threads

Emit `SLICE_BEGIN` on the starting thread and `SLICE_END` on the finishing thread. Pass the same custom track identifier on both calls.

<?tabs>

TAB: C

```c
// Thread A (starts the async request):
PERFETTO_TE(pipeline, PERFETTO_TE_SLICE_BEGIN("HandleRequest"),
            PERFETTO_TE_NAMED_TRACK("AsyncRequest", req_id,
                                    PerfettoTeProcessTrackUuid()));

// Thread B (finishes the same request later):
PERFETTO_TE(pipeline, PERFETTO_TE_SLICE_END(),
            PERFETTO_TE_NAMED_TRACK("AsyncRequest", req_id,
                                    PerfettoTeProcessTrackUuid()));
```

For hot paths with fixed tracks, register each track once with `PerfettoTeNamedTrackRegister`. Reference it with `PERFETTO_TE_REGISTERED_TRACK(&track)`.

<!-- TODO(sashwinbalaji): add support for static track names in PERFETTO_TE_NAMED_TRACK and a PERFETTO_TE_ASYNC_BEGIN/END convenience macro in te_macros.h. -->

TAB: Java

```java
// Thread A:
PerfettoTrace.begin(PIPELINE, "HandleRequest")
    .usingProcessNamedTrack(reqId, "AsyncRequest")
    .emit();

// Thread B:
PerfettoTrace.end(PIPELINE)
    .usingProcessNamedTrack(reqId, "AsyncRequest")
    .emit();
```

Use `.usingNamedTrack(id, name, PerfettoTrace.getGlobalTrackUuid())` for global tracks. If the track name is computed at runtime, use `*WithDynamicName`.

TAB: Rust

```rust
let parent = TrackEventTrack::process_track_uuid();

// Thread A:
track_event_begin!("pipeline", "HandleRequest", |ctx: &mut EventContext| {
    ctx.set_named_track("AsyncRequest", req_id, parent);
});

// Thread B:
track_event_end!("pipeline", |ctx: &mut EventContext| {
    ctx.set_named_track("AsyncRequest", req_id, parent);
});
```

</tabs?>

## {#nested-tracks} Build a nested track hierarchy with ordering and merging

Nested tracks group related timelines into collapsible parent/child rows in the Perfetto UI. You can also control two layout properties on each level:

- For child ordering, set the parent's `child_ordering` to `EXPLICIT` and give each child a `sibling_order_rank`. Lower numbers sort first, regardless of emission order. Other modes are `LEXICOGRAPHIC` and `CHRONOLOGICAL`.
- For sibling merging, sibling tracks with the same name merge into one UI row by default. Set `sibling_merge_behavior` to `NONE` to keep them separate. To collapse differently named worker tracks into one row, use `BY_SIBLING_MERGE_KEY` with a shared string or integer key.

<?tabs>

TAB: C (inline nested tracks)

List tracks from outermost parent to innermost target inside `PERFETTO_TE_NESTED_TRACKS(...)`. Chains start at the global root (`uuid = 0`). Lead with `PERFETTO_TE_NESTED_TRACK_PROCESS()`, `_THREAD()`, or `_REGISTERED()`. Otherwise, processes with the same name merge onto one global track:

```c
// GPU (rank 1) always sorts above CPU (rank 2) under RenderPipeline:
PERFETTO_TE(
    pipeline, PERFETTO_TE_SLICE_BEGIN("UploadTexture"),
    PERFETTO_TE_NESTED_TRACKS(
        PERFETTO_TE_NESTED_TRACK_PROCESS(),
        PERFETTO_TE_NESTED_TRACK_NAMED_ORDERED(
            "RenderPipeline", 0, 0, PERFETTO_TE_HL_CHILD_ORDERING_EXPLICIT),
        PERFETTO_TE_NESTED_TRACK_NAMED_ORDERED("GPU", 0, 1, 0)));

// Merge differently named worker tracks ("Worker-A", "Worker-B") into one row
// using a shared string merge key ("decode_pool"):
PERFETTO_TE(
    pipeline, PERFETTO_TE_SLICE_BEGIN("DecodePayload"),
    PERFETTO_TE_NESTED_TRACKS(
        PERFETTO_TE_NESTED_TRACK_PROCESS(),
        PERFETTO_TE_NESTED_TRACK_NAMED_MERGED(
            worker_label, req_id,
            PERFETTO_TE_HL_SIBLING_MERGE_BEHAVIOR_BY_SIBLING_MERGE_KEY,
            "decode_pool", 0)));
```

If you need explicit ordering and sibling merging on one track, choose either option. Register the track with `struct PerfettoTeNamedTrackParams` (whose `track` field holds both), or use `PERFETTO_TE_NESTED_TRACK_PROTO`.

<!-- TODO(sashwinbalaji): add support for PERFETTO_TE_NESTED_TRACK_NAMED_EX combining rank, ordering, and sibling merge fields in te_macros.h. -->

TAB: Java

Create immutable `static final PerfettoTrack` handles and pass them to `.usingTrack(...)` for slice and instant events. For counter events, use `usingCounterTrack*` instead. First use initializes the native descriptor lazily, and steady-state calls do not allocate.

```java
private static final PerfettoTrack RENDER_PIPELINE =
    PerfettoTrack.process("RenderPipeline")
        .setChildOrdering(PerfettoTrack.CHILD_ORDERING_EXPLICIT);

private static final PerfettoTrack GPU =
    RENDER_PIPELINE.child("GPU").setSiblingOrderRank(1);

private static final PerfettoTrack CPU =
    RENDER_PIPELINE.child("CPU").setSiblingOrderRank(2);

private static final PerfettoTrack WORKER_A =
    PerfettoTrack.process("Workers")
        .child(1, "Worker-A")
        .setSiblingMergeBehavior(
            PerfettoTrack.SIBLING_MERGE_BEHAVIOR_BY_SIBLING_MERGE_KEY)
        .setSiblingMergeKey("decode_pool");

// Emit onto a nested track:
PerfettoTrace.begin(PIPELINE, "UploadTexture").usingTrack(GPU).emit();
try {
  upload();
} finally {
  PerfettoTrace.end(PIPELINE).usingTrack(GPU).emit();
}
```

TAB: Rust

Pass `TrackEventNestedTracks` with `TrackEventNestedTrack` items from outermost to innermost:

```rust
track_event_begin!("pipeline", "UploadTexture", |ctx: &mut EventContext| {
    ctx.set_nested_tracks(&TrackEventNestedTracks {
        tracks: &[
            TrackEventNestedTrack::Process,
            TrackEventNestedTrack::Named("RenderPipeline", 0),
            TrackEventNestedTrack::Named("GPU", 0),
        ],
    });
});
```

In Rust, set `child_ordering`, `sibling_order_rank`, or `sibling_merge_behavior` using `TrackEventNestedTrack::Proto(id, &[...])` with `TrackDescriptorFieldNumber`.

<!-- TODO(sashwinbalaji): add support for ordering and sibling merge helpers on TrackEventNestedTrack::Named in contrib/rust-sdk. -->

</tabs?>

## {#flows} Connect causally linked events with flows

A flow links a sequence of causally connected slices across threads or processes. Attach `FLOW` to the starting slice and intermediate hops. Attach `TERMINATING_FLOW` to the final slice so the ID can be reused safely later.

<?tabs>

TAB: C

The C SDK provides four flow constructors:

- `PerfettoTeProcessScopedFlow(id)` and `PerfettoTeNamedProcessScopedFlow(id, "scope")` are scoped to the current process (XORed with the process track UUID and optional FNV-1a scope hash).
- `PerfettoTeGlobalFlow(id)` and `PerfettoTeNamedGlobalFlow(id, "scope")` are shared across processes (for example, pass a 64-bit RPC request ID over IPC). The named-scope variants produce the exact same flow IDs as the C++ SDK's `perfetto::Flow::Global(id, scope)` and `Flow::ProcessScoped(id, scope)`.

```c
// Hop 1 (producer on CPU track):
PERFETTO_TE(
    pipeline, PERFETTO_TE_SLICE_BEGIN("PrepareCommand"),
    PERFETTO_TE_FLOW(PerfettoTeNamedProcessScopedFlow(req_id, "request_flow")));

// Hop 2 (intermediate worker):
PERFETTO_TE(
    pipeline, PERFETTO_TE_SLICE_BEGIN("DecodePayload"),
    PERFETTO_TE_FLOW(PerfettoTeNamedProcessScopedFlow(req_id, "request_flow")));

// Hop 3 (final GPU stage terminates the flow):
PERFETTO_TE(
    pipeline, PERFETTO_TE_SLICE_BEGIN("UploadTexture"),
    PERFETTO_TE_TERMINATING_FLOW(
        PerfettoTeNamedProcessScopedFlow(req_id, "request_flow")));
```

<!-- TODO(sashwinbalaji): add support for a PerfettoTeGenerateFlowId() helper in track_event.h. -->

TAB: Java

Generate unique process-local IDs with `PerfettoTrace.getFlowId()` and attach them with `.addFlow(id)` and `.addTerminatingFlow(id)`:

```java
int flowId = PerfettoTrace.getFlowId();

PerfettoTrace.begin(PIPELINE, "PrepareCommand")
    .addFlow(flowId)
    .emit();

// Later on another thread:
PerfettoTrace.begin(PIPELINE, "UploadTexture")
    .addTerminatingFlow(flowId)
    .emit();
```

NOTE: Java SDK flows are always process-scoped (XORed with `PerfettoTrace.getProcessTrackUuid()`). Cross-process global flows are not yet exposed on `PerfettoTrackEventBuilder`.

<!-- TODO(sashwinbalaji): add support for global flows (addGlobalFlow / addTerminatingGlobalFlow) in PerfettoTrackEventBuilder.java. -->

TAB: Rust

Use `TrackEventFlow::process_scoped_flow(id)` or `TrackEventFlow::global_flow(id)` with `ctx.set_flow(&flow)` and `ctx.set_terminating_flow(&flow)`:

```rust
let flow = TrackEventFlow::process_scoped_flow(req_id);

track_event_begin!("pipeline", "PrepareCommand", |ctx: &mut EventContext| {
    ctx.set_flow(&flow);
});

// On the consuming thread (construct from the same u64 req_id):
let end_flow = TrackEventFlow::process_scoped_flow(req_id);
track_event_begin!("pipeline", "UploadTexture", |ctx: &mut EventContext| {
    ctx.set_terminating_flow(&end_flow);
});
```

<!-- TODO(sashwinbalaji): add support for named-scope flow variants in contrib/rust-sdk. -->

</tabs?>

## {#correlation-ids} Group non-causal events with correlation IDs

If multiple slices belong to one logical operation without a strict cause-and-effect chain, attach a correlation ID. The Perfetto UI colors all slices with the same correlation ID identically. It also shows `correlation_id` in the details panel.

<?tabs>

TAB: C

```c
// Integer correlation ID (stored as "tp:#<uint64>" in SQL args):
PERFETTO_TE(pipeline, PERFETTO_TE_SLICE_BEGIN("HandleRequest"),
            PERFETTO_TE_CORRELATION_ID(req_id));

// String correlation ID (stored verbatim):
PERFETTO_TE(pipeline, PERFETTO_TE_INSTANT("BatchDone"),
            PERFETTO_TE_CORRELATION_ID_STR("batch-alpha"));
```

TAB: Java

```java
// Integer correlation ID:
PerfettoTrace.begin(PIPELINE, "HandleRequest")
    .setCorrelationId(reqId)
    .emit();

// String correlation ID:
PerfettoTrace.instant(PIPELINE, "BatchDone")
    .setCorrelationId("batch-alpha")
    .emit();
```

TAB: Rust

Correlation ID helpers are not wrapped directly on `EventContext` yet. Until they are added, pass `TrackEvent` field `52` (`correlation_id`, varint) or `53` (`correlation_id_str`, cstr). Pass these via `ctx.set_proto_fields(...)`.

<!-- TODO(sashwinbalaji): add support for set_correlation_id / set_correlation_id_str on EventContext in contrib/rust-sdk. -->

</tabs?>

## Inspecting tracks, flows, and correlation IDs in the Perfetto UI

Request 1 slices are shaded purple (`correlation_id: tp:#1`), and request 2 slices are shaded green (`tp:#2`). `RenderPipeline` sorts `GPU` above `CPU`. `Worker-A` and `Worker-B` merge onto one row via `sibling_merge_key = "decode_pool"`. Clicking `DecodePayload` shows both its incoming (`PrepareCommand`) and outgoing (`UploadTexture`) causal flows:

![Perfetto UI showing RenderPipeline, merged Worker-A track, flow arrows, and correlation_id](/docs/images/sdk/tracks-flows-correlation-ui.png)

Step across `PrepareCommand`, `DecodePayload`, `UploadTexture`, and `HandleRequest`. Flow arrows follow the causal chain, while correlation colors link every stage of each request:

![Animated GIF stepping through flow arrows and correlation colors](/docs/images/sdk/flows-and-correlation.gif)

## {#verify-sql} Query flows and correlation IDs in PerfettoSQL

Query all slices with their track names and correlation IDs:

```sql
SELECT
  t.name AS track_name,
  s.name AS slice_name,
  EXTRACT_ARG(s.arg_set_id, 'correlation_id') AS corr_id
FROM slice s
JOIN track t ON s.track_id = t.id
ORDER BY s.ts;
```

Example output (note that integer correlation IDs format as `tp:#<uint64>`, while string correlation IDs appear verbatim):

```text
track_name    slice_name      corr_id
AsyncRequest  HandleRequest   tp:#1
CPU           PrepareCommand  tp:#1
Worker-A      DecodePayload   tp:#1
GPU           UploadTexture   tp:#1
AsyncRequest  HandleRequest   tp:#2
CPU           PrepareCommand  tp:#2
Worker-A      DecodePayload   tp:#2
GPU           UploadTexture   tp:#2
[NULL]        BatchDone       batch-alpha
```

Query the causal flow hops from the `flow` table:

```sql
SELECT
  s_out.name AS from_slice,
  s_in.name AS to_slice
FROM flow f
JOIN slice s_out ON f.slice_out = s_out.id
JOIN slice s_in ON f.slice_in = s_in.id;
```

Example output:

```text
from_slice      to_slice
PrepareCommand  DecodePayload
DecodePayload   UploadTexture
PrepareCommand  DecodePayload
DecodePayload   UploadTexture
```

## See also

- [Counters and state tracks](/docs/instrumentation/counters-and-states.md)
- [How the tracing SDKs work: Track UUIDs](/docs/instrumentation/sdk-architecture.md#track-uuids)
- [C SDK API and macro reference](/docs/reference/c-sdk-api.md)
