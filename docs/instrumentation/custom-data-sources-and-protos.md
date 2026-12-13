# Typed protobuf fields and custom data sources

Start with the simplest tier that fits your data:

| Tier | When to use it | Trace Processor support |
| --- | --- | --- |
| Typed proto fields on `TrackEvent` | Structured fields or out-of-tree extensions on slices/instants | Automatic once descriptors are loaded (see [TrackEvent extensions](/docs/instrumentation/extensions.md)) |
| Low-level TrackEvent API (`PerfettoTeLl*`) | Custom interning types or manual packet layout on track events | Standard `track_event` importer |
| Custom data source (`PerfettoDs`, Android `DataSource`, Rust `DataSource`, or C++ `perfetto::DataSource`) | High-volume binary telemetry, state dumps, or non-timeline schemas | Requires custom Trace Processor parser or raw proto queries |

## {#typed-proto-fields} Emit typed protobuf fields on TrackEvent

Typed protobuf fields encode directly into `TrackEvent` without string-keyed `DebugAnnotation` overhead. Define your schema as a protobuf extension (see [Extending TrackEvent with custom protos](/docs/instrumentation/extensions.md)). Then emit the extension field numbers from C, Java, or Rust.

<?tabs>

TAB: C

Use `PERFETTO_TE_PROTO_FIELDS(...)` with `PERFETTO_TE_PROTO_FIELD_*` helpers. Supported types are `CSTR`, `BYTES`, `VARINT`, `ZIGZAG`, `FIXED32`, `FIXED64`, `FLOAT`, `DOUBLE`, and `NESTED`:

```c
// Example extension field numbers on perfetto.protos.TrackEvent:
//   9900: optional string request_id
//   9902: optional AcmeRequestMetadata { 1: string endpoint, 2: uint32 priority }
PERFETTO_TE(
    net, PERFETTO_TE_SLICE_BEGIN("HandleRpc"),
    PERFETTO_TE_PROTO_FIELDS(
        PERFETTO_TE_PROTO_FIELD_CSTR(9900, "req-42"),
        PERFETTO_TE_PROTO_FIELD_NESTED(
            9902,
            PERFETTO_TE_PROTO_FIELD_CSTR(1, "/v1/items"),
            PERFETTO_TE_PROTO_FIELD_VARINT(2, 1))));
```

<!-- TODO(sashwinbalaji): add support for PERFETTO_TE_PROTO_FIELD_CSTR_INTERNED in te_macros.h (already implemented in abi/track_event_hl_abi.h). -->

TAB: Java

Wrap typed fields inside `.beginProto()` and `.endProto()`. Use `.beginNested(fieldId)` and `.endNested()` for submessages. Field IDs accept plain protobuf field numbers or Android `ProtoStream` 64-bit constants (the lower 32 bits carry the field number).

```java
PerfettoTrace.instant(NET, "HandleRpc")
    .beginProto()
    .addField(9900L, "req-42")
    .beginNested(9902L)
    .addField(1L, "/v1/items")
    .addField(2L, 1L)
    .endNested()
    .endProto()
    .emit();
```

<!-- TODO(sashwinbalaji): add support for float, fixed32, fixed64, sint32, and sint64 proto field writers in PerfettoRawProtoEvent.java. -->

TAB: Rust

Pass `TrackEventProtoFields` to `ctx.set_proto_fields(...)`. For GPU events, `perfetto-sdk-protos-gpu` provides generated field numbers and enums:

```rust
use perfetto_sdk::track_event::*;

track_event_instant!("net", "HandleRpc", |ctx: &mut EventContext| {
    ctx.set_proto_fields(&TrackEventProtoFields {
        fields: &[
            TrackEventProtoField::Cstr(9900, "req-42"),
            TrackEventProtoField::Nested(
                9902,
                &[
                    TrackEventProtoField::Cstr(1, "/v1/items"),
                    TrackEventProtoField::VarInt(2, 1),
                ],
            ),
        ],
    });
});
```

</tabs?>

## {#custom-ds} Implement a custom data source

If your data does not fit on a slice or counter timeline, use a custom data source. If you need lifecycle callbacks (`OnSetup`, `OnStart`, `OnStop`, `OnFlush`, `OnDestroy`, `WillClearIncrementalState`) or custom payloads, use one.

<?tabs>

TAB: C

Declare a `static struct PerfettoDs` and register lifecycle callbacks with `PerfettoDsParams`. Decode `DataSourceConfig` bytes using `PerfettoPbDecoder`, then emit packets inside `PERFETTO_DS_TRACE`:

```c
#include <stdint.h>
#include <stdlib.h>

#include "perfetto_c.h"

static struct PerfettoDs custom_ds = PERFETTO_DS_INIT();

struct CustomInstState {
  uint32_t sample_rate_hz;
};

static void* OnSetup(struct PerfettoDsImpl* ds,
                     PerfettoDsInstanceIndex inst_id,
                     void* ds_config,
                     size_t ds_config_size,
                     void* user_arg,
                     struct PerfettoDsOnSetupArgs* args) {
  (void)ds; (void)inst_id; (void)user_arg; (void)args;
  struct CustomInstState* st =
      (struct CustomInstState*)calloc(1, sizeof(struct CustomInstState));
  st->sample_rate_hz = 60;

  // Decode DataSourceConfig with the ProtoZero C decoder.
  struct PerfettoPbDecoder dec = {
      (const uint8_t*)ds_config,
      (const uint8_t*)ds_config + ds_config_size,
  };
  while (dec.read_ptr < dec.end_ptr) {
    struct PerfettoPbDecoderField f = PerfettoPbDecoderParseField(&dec);
    if (f.status != PERFETTO_PB_DECODER_OK) break;
    // Inspect f.id and f.wire_type here.
  }
  return st;
}

static void OnDestroy(struct PerfettoDsImpl* ds,
                      void* user_arg,
                      void* inst_ctx) {
  (void)ds; (void)user_arg;
  free(inst_ctx);
}

static void OnStop(struct PerfettoDsImpl* ds,
                   PerfettoDsInstanceIndex inst_id,
                   void* user_arg,
                   void* inst_ctx,
                   struct PerfettoDsOnStopArgs* args) {
  (void)ds; (void)inst_id; (void)user_arg; (void)inst_ctx;
  // Postpone stop until asynchronous cleanup finishes:
  struct PerfettoDsAsyncStopper* stopper = PerfettoDsOnStopArgsPostpone(args);
  // ... finalize work (may run on another thread) ...
  PerfettoDsStopDone(stopper);
}

static void OnFlush(struct PerfettoDsImpl* ds,
                    PerfettoDsInstanceIndex inst_id,
                    void* user_arg,
                    void* inst_ctx,
                    struct PerfettoDsOnFlushArgs* args) {
  (void)ds; (void)inst_id; (void)user_arg; (void)inst_ctx;
  struct PerfettoDsAsyncFlusher* flusher = PerfettoDsOnFlushArgsPostpone(args);
  // ... flush pending state ...
  PerfettoDsFlushDone(flusher);
}

void RegisterCustomDataSource(void) {
  struct PerfettoDsParams params = PerfettoDsParamsDefault();
  params.on_setup_cb = OnSetup;
  params.on_stop_cb = OnStop;
  params.on_flush_cb = OnFlush;
  params.on_destroy_cb = OnDestroy;
  params.buffer_exhausted_policy = PERFETTO_DS_BUFFER_EXHAUSTED_POLICY_DROP;
  PerfettoDsRegister(&custom_ds, "com.example.custom_telemetry", params);
}

void EmitCustomPacket(void) {
  PERFETTO_DS_TRACE(custom_ds, ctx) {
    // Access per-instance state safely under the instance lock.
    struct CustomInstState* st =
        (struct CustomInstState*)PerfettoDsImplGetInstanceLocked(
            custom_ds.impl, ctx.impl.inst_id);
    uint32_t hz = st ? st->sample_rate_hz : 0;
    if (st) {
      PerfettoDsImplReleaseInstanceLocked(custom_ds.impl, ctx.impl.inst_id);
    }

    uint64_t drop_count = PerfettoDsTracerGetDropCount(&ctx);

    struct PerfettoDsRootTracePacket root;
    PerfettoDsTracerPacketBegin(&ctx, &root);
    perfetto_protos_TracePacket_set_timestamp(
        &root.msg, PerfettoTeGetTimestamp().value);
    {
      struct perfetto_protos_TestEvent te;
      perfetto_protos_TracePacket_begin_for_testing(&root.msg, &te);
      perfetto_protos_TestEvent_set_cstr_str(&te, "custom_ds_ok");
      perfetto_protos_TestEvent_set_counter(&te, hz + drop_count);
      perfetto_protos_TracePacket_end_for_testing(&root.msg, &te);
    }
    PerfettoDsTracerPacketEnd(&ctx, &root);

    // If exiting the loop early, ALWAYS use PERFETTO_DS_TRACE_BREAK.
    PERFETTO_DS_TRACE_BREAK(custom_ds, ctx);
  }
}
```

WARNING: Never use a bare C `break` or `return` inside `PERFETTO_DS_TRACE(ds, ctx)`. The loop holds a thread-local lock on the data source instance, so use `PERFETTO_DS_TRACE_BREAK(ds, ctx)` to release it before breaking out.

TAB: Java (Android platform)

In Android platform code, subclass [`android.tracing.perfetto.DataSource`](https://cs.android.com/android/platform/superproject/main/+/main:frameworks/base/core/java/android/tracing/perfetto/DataSource.java) in `frameworks/base` (backed by JNI over `libperfetto_c`). Register the producer once. Override `createInstance(...)` to parse the configuration and return a `DataSourceInstance`. Write `TracePacket` fields with `ProtoOutputStream`:

```java
import static android.internal.perfetto.protos.TestEventOuterClass.TestEvent.PAYLOAD;
import static android.internal.perfetto.protos.TestEventOuterClass.TestEvent.TestPayload.SINGLE_INT;
import static android.internal.perfetto.protos.TracePacketOuterClass.TracePacket.FOR_TESTING;

import android.tracing.perfetto.DataSource;
import android.tracing.perfetto.DataSourceInstance;
import android.tracing.perfetto.DataSourceParams;
import android.tracing.perfetto.InitArguments;
import android.tracing.perfetto.Producer;
import android.tracing.perfetto.StartCallbackArguments;
import android.tracing.perfetto.StopCallbackArguments;
import android.util.proto.ProtoInputStream;
import android.util.proto.ProtoOutputStream;

public class CustomDataSource extends DataSource<DataSourceInstance, Void, Void> {
  public CustomDataSource() {
    super("com.example.custom_telemetry");
  }

  @Override
  public DataSourceInstance createInstance(
      ProtoInputStream configStream, int instanceIndex) {
    return new DataSourceInstance(this, instanceIndex) {
      @Override
      protected void onStart(StartCallbackArguments args) {}

      @Override
      protected void onStop(StopCallbackArguments args) {}
    };
  }
}

// Initialize producer and register the data source once:
Producer.init(InitArguments.DEFAULTS);
CustomDataSource ds = new CustomDataSource();
ds.register(DataSourceParams.DEFAULTS);

// Emit packets when active:
ds.trace(ctx -> {
  ProtoOutputStream os = ctx.newTracePacket();
  long forTesting = os.start(FOR_TESTING);
  long payload = os.start(PAYLOAD);
  os.write(SINGLE_INT, 10);
  os.end(payload);
  os.end(forTesting);
});
```

NOTE: `android.tracing.perfetto.DataSource` currently lives in Android
`frameworks/base`. Migration into the Perfetto GitHub repository alongside
`dev.perfetto.sdk` is coming soon so non-Android Java projects can use it too.

<!-- TODO(sashwinbalaji): migrate android.tracing.perfetto.DataSource from Android frameworks/base into the GitHub Perfetto repository and update this example to the unified package. -->

TAB: Rust

Create a `DataSource`, register callbacks via `DataSourceArgsBuilder`, and emit packets inside `data_source.trace(...)`:

```rust
use perfetto_sdk::{
    data_source::*,
    protos::trace::{test_event::TestEvent, trace_packet::TracePacket},
};

let mut data_source = DataSource::new();
let ds_args = DataSourceArgsBuilder::new()
    .on_setup(|inst_id, _config, _| {
        println!("OnSetup instance {}", inst_id);
    })
    .on_stop(|_inst_id, args| {
        let stop_guard = args.postpone();
        // Dropping stop_guard signals asynchronous stop completion.
        drop(stop_guard);
    })
    .build();

data_source.register("com.example.custom_telemetry", ds_args)?;

data_source.trace(|ctx: &mut TraceContext| {
    ctx.with_incremental_state(|ctx: &mut TraceContext, state| {
        if state.was_cleared {
            // Re-emit any descriptors or interned tables needed by this sequence.
            state.was_cleared = false;
        }
    });
    ctx.add_packet(|packet: &mut TracePacket| {
        packet
            .set_timestamp(DataSourceTimestamp::now().timestamp())
            .set_for_testing(|te: &mut TestEvent| {
                te.set_str("custom_ds_ok");
            });
    });
});
```

See [/contrib/rust-sdk/perfetto/examples/data_source.rs](/contrib/rust-sdk/perfetto/examples/data_source.rs) and [/contrib/rust-sdk/perfetto-protos-gpu/examples/gpu_counters.rs](/contrib/rust-sdk/perfetto-protos-gpu/examples/gpu_counters.rs) for full working programs.

TAB: C++

For existing codebases on the C++ SDK (maintenance mode), subclass `perfetto::DataSource<T>` and declare its static storage. Register a `DataSourceDescriptor` and emit packets inside `Trace()`:

```cpp
class CustomDataSource : public perfetto::DataSource<CustomDataSource> {
 public:
  void OnSetup(const SetupArgs&) override {}
  void OnStart(const StartArgs&) override {}
  void OnStop(const StopArgs&) override {}

  int my_custom_state = 0;
};

PERFETTO_DECLARE_DATA_SOURCE_STATIC_MEMBERS(CustomDataSource);
// In one .cc file:
PERFETTO_DEFINE_DATA_SOURCE_STATIC_MEMBERS(CustomDataSource);

// Registration (after perfetto::Tracing::Initialize):
perfetto::DataSourceDescriptor dsd;
dsd.set_name("com.example.custom_telemetry");
CustomDataSource::Register(dsd);

// Emission (optional RAII lock for per-instance state):
CustomDataSource::Trace([](CustomDataSource::TraceContext ctx) {
  auto handle = ctx.GetDataSourceLocked();
  auto packet = ctx.NewTracePacket();
  packet->set_timestamp(perfetto::TrackEvent::GetTraceTimeNs());
  packet->set_for_testing()->set_counter(handle->my_custom_state);
});
```

</tabs?>

## {#custom-tls-incr} Attach thread-local and incremental state (C SDK)

A custom data source can store per-thread state (persisted for the session lifetime). When the tracing service clears interning tables periodically, it also resets per-thread incremental state:

```c
static void* OnCreateTls(struct PerfettoDsImpl* ds,
                         PerfettoDsInstanceIndex inst_id,
                         struct PerfettoDsTracerImpl* tracer,
                         void* user_arg) {
  (void)ds; (void)inst_id; (void)tracer; (void)user_arg;
  return calloc(1, sizeof(uint64_t));
}

static void OnDeleteTls(void* tls) { free(tls); }

static bool OnClearIncr(void* incr, void* user_arg) {
  (void)user_arg;
  *(uint64_t*)incr = 0;
  return true;
}

// Wire callbacks in PerfettoDsParams before PerfettoDsRegister():
params.on_create_tls_cb = OnCreateTls;
params.on_delete_tls_cb = OnDeleteTls;
params.on_create_incr_cb = OnCreateTls;
params.on_delete_incr_cb = OnDeleteTls;
params.on_clear_incr_cb = OnClearIncr;

// Inside PERFETTO_DS_TRACE(custom_ds, ctx):
uint64_t* tls = (uint64_t*)PerfettoDsGetCustomTls(&custom_ds, &ctx);
uint64_t* incr = (uint64_t*)PerfettoDsGetIncrementalState(&custom_ds, &ctx);
```

## {#ll-api} Use the low-level TrackEvent API (C SDK)

Sometimes you need to construct `TrackEvent` packets directly with ProtoZero C while reusing category filtering and interning tables. Iterate active instances with `PerfettoTeLlBeginSlowPath` and `PerfettoTeLlNext`:

```c
if (PERFETTO_TE_IS_CATEGORY_ENABLED(app)) {
  struct PerfettoTeTimestamp ts = PerfettoTeGetTimestamp();
  for (struct PerfettoTeLlIterator ctx = PerfettoTeLlBeginSlowPath(&app, ts);
       ctx.impl.ds.tracer != NULL; PerfettoTeLlNext(&app, ts, &ctx)) {
    struct PerfettoDsRootTracePacket root;
    PerfettoTeLlPacketBegin(&ctx, &root);
    PerfettoTeLlWriteTimestamp(&root.msg, &ts);
    perfetto_protos_TracePacket_set_sequence_flags(
        &root.msg, perfetto_protos_TracePacket_SEQ_NEEDS_INCREMENTAL_STATE);

    uint64_t name_iid, arg_iid;
    {
      struct PerfettoTeLlInternContext ictx;
      PerfettoTeLlInternContextInit(&ictx, ctx.impl.incr, &root.msg);
      PerfettoTeLlInternRegisteredCat(&ictx, &app);
      name_iid = PerfettoTeLlInternEventName(&ictx, "LowLevelEvent");
      arg_iid = PerfettoTeLlInternDbgArgName(&ictx, "ll_key");
      PerfettoTeLlInternContextDestroy(&ictx);
    }
    {
      struct perfetto_protos_TrackEvent te;
      perfetto_protos_TracePacket_begin_track_event(&root.msg, &te);
      perfetto_protos_TrackEvent_set_type(
          &te, perfetto_protos_TrackEvent_TYPE_INSTANT);
      PerfettoTeLlWriteRegisteredCat(&te, &app);
      PerfettoTeLlWriteInternedEventName(&te, name_iid);
      {
        struct perfetto_protos_DebugAnnotation da;
        perfetto_protos_TrackEvent_begin_debug_annotations(&te, &da);
        perfetto_protos_DebugAnnotation_set_name_iid(&da, arg_iid);
        perfetto_protos_DebugAnnotation_set_int_value(&da, 777);
        perfetto_protos_TrackEvent_end_debug_annotations(&te, &da);
      }
      perfetto_protos_TracePacket_end_track_event(&root.msg, &te);
    }
    PerfettoTeLlPacketEnd(&ctx, &root);
  }
}
```

If you break out of the `PerfettoTeLl*` loop early, call `PerfettoTeLlBreak(&app, &ctx)` before `break`.

## {#reporting-many-similar-things} Reporting many similar entities (for example, multiple GPUs)

When emitting telemetry for multiple similar instances (such as one counter stream per GPU):

1. Register a single data source (preferred). Tag each entity with a track UUID or ID field in the packet. Select active entities from `DataSourceConfig` in `OnSetup`. This scales to a runtime count.
2. In the C SDK, you can also register distinct `struct PerfettoDs` variables with separate names (up to `kMaxDataSources = 32`). In the legacy C++ SDK, `perfetto::DataSource<T>` identifies data sources by C++ type `T`. Registering one C++ class twice drops the second one. Instead, instantiate distinct template types (`GpuDataSource<0>`, `GpuDataSource<1>`).

## {#android-java-ds} Custom Java data sources on Android

`dev.perfetto.sdk` covers TrackEvents (slices, instants, counters, state tracks, flows, callstacks, and typed proto fields). Android platform services use [`android.tracing.perfetto.DataSource`](https://cs.android.com/android/platform/superproject/main/+/main:frameworks/base/core/java/android/tracing/perfetto/DataSource.java) for standalone non-TrackEvent schemas in Java, such as WindowManager or SurfaceFlinger dumps. See the Java (Android platform) tab under [Implement a custom data source](#custom-ds) above.

We plan to move `android.tracing.perfetto.DataSource` from Android
`frameworks/base` into the Perfetto GitHub repository alongside
`dev.perfetto.sdk` (coming soon).

<!-- TODO(sashwinbalaji): migrate android.tracing.perfetto.DataSource from Android frameworks/base into the GitHub Perfetto repository for wider use. -->

## See also

- [Extending TrackEvent with custom protos](/docs/instrumentation/extensions.md)
- [C SDK API and macro reference](/docs/reference/c-sdk-api.md)
- [Rust SDK API reference](/docs/reference/rust-sdk-api.md)
