# Tracking counters and state tracks

Use counter tracks for numeric time series (FPS, throughput, queue depth, memory). Use state tracks for components that move through named states (connection, codec, lifecycle). Choose the primitive that fits your data:

| Primitive | Best for | Behavior between emissions | SQL table |
| --- | --- | --- | --- |
| Counter track | Continuous numeric metrics (FPS, bytes, queue depth) | Holds last numeric value and plots as a step chart | `counter` + `counter_track` |
| State track | Discrete named states (`IDLE`, `CONNECTING`, `CONNECTED`) | Holds current label, next state closes the previous one, and `NULL` / `""` clears to idle | `state` + `track` |
| Slice | Nested timed operations with begin/end call stacks | Requires explicit balanced end call | `slice` + `track` |

## {#basic-counters} Plot an integer or floating-point counter

A counter track displays numeric samples over time. Both `int64` and `double` values are supported.

<?tabs>

TAB: C (registered track, recommended)

Register the track once at startup with `PerfettoTeCounterTrackRegister`. Reference it on hot paths with `PERFETTO_TE_REGISTERED_TRACK`. Unregister it after use to free its descriptor buffer.

```c
static struct PerfettoTeRegisteredTrack queue_depth_track;

void InitTracks(void) {
  struct PerfettoTeCounterTrackParams params =
      PerfettoTeCounterTrackParamsDefault();
  params.track.is_name_static = true;
  PerfettoTeCounterTrackRegister(&queue_depth_track, "QueueDepth",
                                 PerfettoTeProcessTrackUuid(), params);
}

void RecordQueueDepth(int64_t items) {
  PERFETTO_TE(net, PERFETTO_TE_COUNTER(),
              PERFETTO_TE_REGISTERED_TRACK(&queue_depth_track),
              PERFETTO_TE_INT_COUNTER(items));
}

void ShutdownTracks(void) {
  PerfettoTeRegisteredTrackUnregister(&queue_depth_track);
}
```

Use `PERFETTO_TE_DOUBLE_COUNTER(val)` for floating-point values.

TAB: C (inline track)

For low-frequency counters, you can omit upfront registration and describe the track inline with `PERFETTO_TE_COUNTER_TRACK(name, parent_uuid)`:

```c
PERFETTO_TE(net, PERFETTO_TE_COUNTER(),
            PERFETTO_TE_COUNTER_TRACK("QueueDepth", PerfettoTeProcessTrackUuid()),
            PERFETTO_TE_INT_COUNTER(items));
```

TAB: Java

`PerfettoTrace.counter(category, value, trackName)` emits onto a process-scoped counter track with a compile-time constant name (or use `counterWithDynamicName` for runtime names):

```java
// Integer (long) counter on a process-scoped track:
PerfettoTrace.counter(NET, queueItems, "QueueDepth").emit();

// Floating-point (double) counter:
PerfettoTrace.counter(NET, 59.8, "Framerate").emit();
```

TAB: Rust

Register a counter track with `TrackEventTrack::register_counter_track` and emit samples with `track_event_counter!`:

```rust
let queue_track = TrackEventTrack::register_counter_track(
    "QueueDepth",
    TrackEventTrack::process_track_uuid(),
)?;

track_event_counter!("net", |ctx: &mut EventContext| {
    ctx.set_track(&queue_track);
    ctx.set_counter(TrackEventCounter::Int64(queue_items));
});

// Floating-point counter:
track_event_counter!("net", |ctx: &mut EventContext| {
    ctx.set_track(&fps_track);
    ctx.set_counter(TrackEventCounter::Double(59.8));
});
```

</tabs?>

## {#counter-scope} Scope counters to a process, thread, or global track

Pass a parent UUID to control where the counter row sits in the Perfetto UI track tree:

- Process scope (under the current process track)
  - C: `PerfettoTeProcessTrackUuid()`
  - Java: `.usingProcessCounterTrack("Name")`
  - Rust: `TrackEventTrack::process_track_uuid()`
- Thread scope (under a specific thread track)
  - C: `PerfettoTeThreadTrackUuid()`
  - Java: `.usingThreadCounterTrack(tid, "Name")`
  - Rust: `TrackEventTrack::process_track_uuid() ^ tid`
- Global scope (top-level track shared across processes)
  - C: `PerfettoTeGlobalTrackUuid()` (`0`)
  - Java: `.usingCounterTrack(PerfettoTrace.getGlobalTrackUuid(), "Name")`
  - Rust: `0`

WARNING: Counter events must target a counter track, not a named slice track.
In Java, do not pass a `PerfettoTrack` to `PerfettoTrace.counter(...).usingTrack(...)` because it drops the sample silently. Use `usingProcessCounterTrack`, `usingThreadCounterTrack`, or `usingCounterTrack`. In C, start `PERFETTO_TE_NESTED_TRACKS` with `PERFETTO_TE_NESTED_TRACK_PROCESS()` or `_THREAD()` before `PERFETTO_TE_NESTED_TRACK_COUNTER(NAME)`. Otherwise processes with the same counter name merge onto one global track.

## {#counter-units} Configure units, multipliers, incremental deltas, and shared Y-axes

Counter tracks become easier to compare in the UI with units (`"KB/s"`, `"fps"`, or `CounterDescriptor_Unit`). You can also scale integers with `unit_multiplier` or link counters onto one Y-axis (`y_axis_share_key`).

<?tabs>

TAB: C

Fill out `struct PerfettoTeCounterTrackParams` before calling `PerfettoTeCounterTrackRegister`:

```c
// Two counters sharing a single Y-axis scale ("net_throughput"):
struct PerfettoTeCounterTrackParams rx_params =
    PerfettoTeCounterTrackParamsDefault();
rx_params.track.is_name_static = true;
rx_params.unit_name = "KB/s";
rx_params.y_axis_share_key = "net_throughput";
PerfettoTeCounterTrackRegister(&rx_track, "Network Rx",
                               PerfettoTeProcessTrackUuid(), rx_params);

struct PerfettoTeCounterTrackParams tx_params =
    PerfettoTeCounterTrackParamsDefault();
tx_params.track.is_name_static = true;
tx_params.unit_name = "KB/s";
tx_params.y_axis_share_key = "net_throughput";
PerfettoTeCounterTrackRegister(&tx_track, "Network Tx",
                               PerfettoTeProcessTrackUuid(), tx_params);

// Memory counter reporting KiB samples scaled by 1024 into bytes:
struct PerfettoTeCounterTrackParams mem_params =
    PerfettoTeCounterTrackParamsDefault();
mem_params.track.is_name_static = true;
mem_params.unit = perfetto_protos_CounterDescriptor_UNIT_SIZE_BYTES;
mem_params.unit_multiplier = 1024;
PerfettoTeCounterTrackRegister(&mem_track, "SocketBuffer",
                               PerfettoTeProcessTrackUuid(), mem_params);
```

`PerfettoTeCounterTrackParams` also supports `is_incremental = true` (each sample is a delta from the previous sequence value). You can also set `categories` and `num_categories` to categorize counters.

TAB: Java

The Java SDK creates counter tracks with default descriptors. Custom `unit_name`, `unit_multiplier`, `is_incremental`, and `y_axis_share_key` options are coming soon.

<!-- TODO(sashwinbalaji): add support for counter units, multipliers, incremental deltas, and y_axis_share_key in dev.perfetto.sdk. -->

TAB: Rust

In Rust, pass `CounterDescriptor` fields via `TrackEventProtoTrack`:

```rust
use perfetto_sdk::protos::trace::track_event::{
    counter_descriptor::CounterDescriptorFieldNumber,
    track_descriptor::TrackDescriptorFieldNumber,
};

let parent = TrackEventTrack::process_track_uuid();
track_event_counter!("net", |ctx: &mut EventContext| {
    ctx.set_proto_track(&TrackEventProtoTrack {
        uuid: TrackEventTrack::counter_track_uuid("Network Rx", parent),
        fields: &[
            TrackEventProtoField::VarInt(TrackDescriptorFieldNumber::ParentUuid as u32, parent),
            TrackEventProtoField::Cstr(TrackDescriptorFieldNumber::Name as u32, "Network Rx"),
            TrackEventProtoField::Nested(
                TrackDescriptorFieldNumber::Counter as u32,
                &[
                    TrackEventProtoField::Cstr(
                        CounterDescriptorFieldNumber::UnitName as u32,
                        "KB/s",
                    ),
                    TrackEventProtoField::Cstr(
                        CounterDescriptorFieldNumber::YAxisShareKey as u32,
                        "net_throughput",
                    ),
                ],
            ),
        ],
    });
    ctx.set_counter(TrackEventCounter::Double(240.5));
});
```

<!-- TODO(sashwinbalaji): add support for CounterTrackParams on TrackEventTrack::register_counter_track in contrib/rust-sdk. -->

</tabs?>

## {#state-tracks} Track named states over time

A state track (`TYPE_STATE`) records text states instead of numbers. Examples include `IDLE`, `CONNECTING`, `AUTHENTICATING`, `CONNECTED`, and `DISCONNECTING`.

Unlike paired `SLICE_BEGIN` and `SLICE_END` calls, record each new state only at the transition. Perfetto ends the previous state at that timestamp. Repeated emissions of the same state merge with their debug args into one interval. Passing `NULL` or `""` clears the track back to idle.

NOTE: State tracks emit packets only on state changes today. If a state began before tracing started and never changes, it does not appear in the trace. See [RFC-0023](https://github.com/google/perfetto/discussions/5549) for design background.

<?tabs>

TAB: C (registered state track)

```c
static struct PerfettoTeRegisteredTrack conn_state_track;

void InitStateTrack(void) {
  struct PerfettoTeStateTrackParams params =
      PerfettoTeStateTrackParamsDefault();
  params.track.is_name_static = true;
  PerfettoTeStateTrackRegister(&conn_state_track, "ConnectionState",
                               PerfettoTeProcessTrackUuid(), params);
}

void OnConnectionStateChanged(const char* new_state) {
  // Pass NULL or "" to clear back to idle.
  PERFETTO_TE(net, PERFETTO_TE_STATE(new_state),
              PERFETTO_TE_REGISTERED_TRACK(&conn_state_track));
}
```

<!-- TODO(sashwinbalaji): add support for PERFETTO_TE_NESTED_TRACK_STATE(NAME) in te_macros.h. -->

TAB: C (inline state track)

```c
PERFETTO_TE(net, PERFETTO_TE_STATE("CONNECTED"),
            PERFETTO_TE_STATE_TRACK("ConnectionState",
                                    PerfettoTeProcessTrackUuid()));
```

TAB: Java

```java
PerfettoTrace.state(NET, "CONNECTING", "ConnectionState").emit();
// ...
PerfettoTrace.state(NET, "CONNECTED", "ConnectionState").emit();
// Clear back to idle:
PerfettoTrace.state(NET, null, "ConnectionState").emit();
```

If the track name is computed at runtime, use `PerfettoTrace.stateWithDynamicName(...)`. For a non-process parent, use `.usingStateTrack(parentUuid, "ConnectionState")`.

TAB: Rust

State tracks (`PERFETTO_TE_TYPE_STATE`) are not yet wrapped in `perfetto-sdk`
high-level macros. Coming soon.

<!-- TODO(sashwinbalaji): add support for TrackEventType::State and state track registration in contrib/rust-sdk. -->

</tabs?>

In the Perfetto UI, state tracks render as color-coded contiguous bands. Counters with a matching `y_axis_share_key` share the same vertical scale (`450 KB/s` for `Network Rx` and `Network Tx`):

![Perfetto UI showing ConnectionState above Network Rx, Network Tx, and SocketBuffer](/docs/images/sdk/state-and-counters-ui.png)

Hover over a counter track to see the exact sample value and unit. Click any band on a state track to see its state value and duration in the selection panel:

![Animated GIF inspecting ConnectionState transitions and Network Rx samples](/docs/images/sdk/counters-and-states-hover.gif)

## {#verify-sql} Query counters and states in PerfettoSQL

Aggregate counter tracks (notice `SocketBuffer` samples emitted in KiB with `unit_multiplier = 1024` are automatically scaled to bytes):

```sql
SELECT
  t.name,
  t.unit,
  COUNT(*) AS samples,
  MIN(c.value) AS min_val,
  MAX(c.value) AS max_val
FROM counter c
JOIN counter_track t ON c.track_id = t.id
GROUP BY t.id
ORDER BY t.name;
```

Example output:

```text
name          unit   samples  min_val   max_val
Network Rx    KB/s   9        0.000000  410.200000
Network Tx    KB/s   9        0.000000  160.400000
SocketBuffer  bytes  9        65536.0   786432.0
```

Query state transitions from the `state` view:

```sql
SELECT
  t.name AS track_name,
  s.value AS state_val,
  ROUND(s.dur / 1e6, 2) AS dur_ms
FROM state s
JOIN track t ON s.track_id = t.id
WHERE t.name = 'ConnectionState'
ORDER BY s.ts;
```

Example output (consecutive `"CONNECTED"` emissions merged into a single `24.44 ms` interval, and `NULL` ended `"DISCONNECTING"`):

```text
track_name       state_val       dur_ms
ConnectionState  IDLE            8.23
ConnectionState  CONNECTING      8.13
ConnectionState  AUTHENTICATING  8.12
ConnectionState  CONNECTED       24.44
ConnectionState  RECONNECTING    8.13
ConnectionState  CONNECTED       8.16
ConnectionState  DISCONNECTING   8.12
```

## See also

- [Custom tracks, flows, and correlation IDs](/docs/instrumentation/tracks-flows-and-correlation.md)
- [TrackEvent config and SQL schema reference](/docs/reference/track-event-config.md)
- [C SDK API and macro reference](/docs/reference/c-sdk-api.md)
