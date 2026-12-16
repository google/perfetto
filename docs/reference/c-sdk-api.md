# C SDK API and macro reference

NOTE: The C SDK hides its runtime behind a C ABI in
`include/perfetto/public/abi/`. We try to avoid deliberate breakages. However,
occasional compile-time or ABI breakages can occur before full ABI stability at
the end of 27Q1.

## {#distribution} Distribution, build targets, and compile flags

### Ways to consume the C SDK

- Amalgamated release archive (recommended outside Perfetto). Download
  `perfetto-c-sdk-src.zip` from the latest
  [GitHub release](https://github.com/google/perfetto/releases/latest) or run
  `tools/gen_amalgamated --sdk c --output sdk/perfetto` from a checkout, add
  `perfetto_c.cc` to your build, and `#include "perfetto_c.h"`.
- GN (in-repo). Depend on `//src/shared_lib:libperfetto_c` and
  `//include/perfetto/public`, and include headers under `perfetto/public/`.
- Bazel. Depend on `//:libperfetto_c` (or `//:libperfetto_c_headers` for
  headers only) in the root `BUILD` file.
- Android Soong. Depend on `libperfetto_c` (shared or static) in `Android.bp`.

### Build and platform flags

- When compiling objects that build `libperfetto_c` for a shared library,
  define `PERFETTO_SDK_SHLIB_IMPLEMENTATION` (defining `PERFETTO_SDK_SHLIB`
  sets this automatically in amalgamated `perfetto_c.cc`). On callers that link
  dynamically, define `PERFETTO_SDK_SHLIB` so `PERFETTO_SDK_EXPORT` expands to
  `dllimport` on Windows.
- On Linux, pass `-std=gnu11` (or `-std=c11 -D_GNU_SOURCE`) for pure `.c` files
  so glibc `<unistd.h>` declares `syscall()` for PerfettoGetThreadId.
- On Windows, compile caller files as C++17 because MSVC lacks C11
  `<stdatomic.h>` for pure C compilation.
- For optional codecs, put `perfetto_sdk_config.h` on your include path
  defining `PERFETTO_SDK_ENABLE_ZLIB`, `PERFETTO_SDK_ENABLE_ZSTD`, or
  `PERFETTO_SDK_ENABLE_RE2`, and link `-lz`, `-lzstd`, or `-lre2`. See
  [Optional codecs](/docs/instrumentation/production-and-migration.md#packaging).

## {#producer} Producer API

Headers: `producer.h`, `abi/producer_abi.h`, `abi/backend_type.h`.

| Symbol | Details |
| --- | --- |
| `PERFETTO_BACKEND_IN_PROCESS` / `PERFETTO_BACKEND_SYSTEM` | Backend bitflags (`1 << 0` for in-process service, `1 << 1` for system `traced` daemon). Combine with bitwise OR. |
| `struct PerfettoProducerInitArgs` | Holds `backends` and `shmem_size_hint_kb` (multiple of 4 KiB, max 32 MiB). Initialize with `PERFETTO_PRODUCER_INIT_ARGS_INIT()`. |
| `PerfettoProducerInit` | Takes `args` and initializes the requested backends. Can be called again later to add another backend while leaving already-initialized backends unchanged and ignoring their args. |
| `PerfettoProducerActivateTrigger` | Takes `(name, ttl_ms)` and activates one named trigger on all initialized backends. Use `PerfettoProducerActivateTriggers` with `(names, ttl_ms)` for a NULL-terminated array. |
| `PerfettoProducerBackendInitArgs*` | Low-level ABI args (`Create`, `Destroy`, `SetShmemSizeHintKb`, `SetMachineId`) passed to `PerfettoProducerInProcessInit` or `PerfettoProducerSystemInit`. Each init call is a no-op for an already-initialized backend and still lets you add the other backend later. Set `machine_id` with `trace_all_machines: true` for multi-machine merges. |

<!-- TODO(sashwinbalaji): add support for machine_id directly on struct PerfettoProducerInitArgs in producer.h. -->

## {#categories} Categories

Headers: `te_category_macros.h`, `track_event.h`, `abi/track_event_abi.h`.

| Symbol | Details |
| --- | --- |
| `PerfettoTeInit()` | Registers the `track_event` data source. Idempotent and thread-safe. Call after PerfettoProducerInit. |
| `PERFETTO_TE_CATEGORIES_DECLARE` | Takes `(MACRO)`. Declares `extern struct PerfettoTeCategory` globals in a header for an X-macro list `C(var, "name", "desc"[, "tag1", ...])` (0 to 4 tags per category). |
| `PERFETTO_TE_CATEGORIES_DEFINE` | Takes `(MACRO)`. Defines the category structs. Place in one `.c` or `.cc` translation unit. |
| `PERFETTO_TE_REGISTER_CATEGORIES` | Takes `(MACRO)`. Registers all categories in `MACRO` and publishes metadata with PerfettoTePublishCategories. Call once after PerfettoTeInit. |
| `PERFETTO_TE_UNREGISTER_CATEGORIES` | Takes `(MACRO)`. Unregisters all categories and republishes. Stop all threads from calling `PERFETTO_TE` on a category first, because unregister destroys `cat->impl` before resetting `cat->enabled`. |
| `PERFETTO_TE_IS_CATEGORY_ENABLED` | Takes `(CAT)`. Relaxed atomic check. If any active session enables `CAT`, returns `true`. |
| `PERFETTO_TE_DYNAMIC_CATEGORY` | Pass as `CAT` in `PERFETTO_TE` alongside `PERFETTO_TE_DYNAMIC_CATEGORY_STRING` with the runtime category name. |
| `PerfettoTeCategoryRegister` / `Unregister` | Manual single-category registration. Call PerfettoTePublishCategories afterward. |
| `PerfettoTeCategorySetCallback` | Takes `(cat, cb, user_arg)`. When matching instances start or stop, fires `cb(impl, inst_id, created, global_state_changed, user_arg)` (also fires immediately for already-active sessions). |

<!-- TODO(sashwinbalaji): add support for exported visibility macros (PERFETTO_TE_CATEGORIES_DECLARE_EXPORTED / DEFINE_EXPORTED), more than 4 tags per category, and a PERFETTO_TE_DISABLE compile-out macro. -->

## {#te-macros} TrackEvent emission macros

Header: `te_macros.h`.

### Main macros and event types

| Macro | Details |
| --- | --- |
| `PERFETTO_TE(CAT, EVENT_TYPE, ...)` | C11 and C++17. If `CAT` is enabled, emits a track event. When disabled, skips evaluating arguments. |
| `PERFETTO_TE_SCOPED(CAT, PERFETTO_TE_SLICE(NAME), ...)` | C++17 only. Emits `SLICE_BEGIN` immediately and `SLICE_END` at scope exit. Do not pass track extras, because the destructor always closes on the default thread track. |
| `PERFETTO_TE_SLICE_BEGIN(NAME)` | Starts a slice named `const char* NAME` (`PERFETTO_TE_TYPE_SLICE_BEGIN = 1`). |
| `PERFETTO_TE_SLICE_END()` | Ends the innermost open slice on the target track (`PERFETTO_TE_TYPE_SLICE_END = 2`). |
| `PERFETTO_TE_INSTANT(NAME)` | Emits a zero-duration instant event (`PERFETTO_TE_TYPE_INSTANT = 3`). |
| `PERFETTO_TE_COUNTER()` | Emits a counter sample (`PERFETTO_TE_TYPE_COUNTER = 4`). Pair with a counter track extra and `INT_COUNTER` or `DOUBLE_COUNTER`. |
| `PERFETTO_TE_STATE(VALUE)` | Updates a state track to `const char* VALUE` (`PERFETTO_TE_TYPE_STATE = 5`). `NULL` or `""` clears back to idle. |

<!-- TODO(sashwinbalaji): add support for pure-C scoped slices, track-aware PERFETTO_TE_SCOPED, and PERFETTO_TE_SCOPED_FN(__func__) in te_macros.h. -->

### Debug annotations and counter values

| Macro | Details |
| --- | --- |
| `PERFETTO_TE_ARG_BOOL(NAME, VAL)` | Boolean (`bool`) debug annotation. |
| `PERFETTO_TE_ARG_INT64(NAME, VAL)` | Signed 64-bit integer (`int64_t`) debug annotation. |
| `PERFETTO_TE_ARG_UINT64(NAME, VAL)` | Unsigned 64-bit integer (`uint64_t`) debug annotation. |
| `PERFETTO_TE_ARG_DOUBLE(NAME, VAL)` | Floating-point (`double`) debug annotation. |
| `PERFETTO_TE_ARG_STRING(NAME, VAL)` | NUL-terminated string (`const char*`) debug annotation. |
| `PERFETTO_TE_ARG_POINTER(NAME, VAL)` | Pointer (`uintptr_t`) debug annotation. Cast pointers with `(uintptr_t)ptr`. |
| `PERFETTO_TE_INT_COUNTER(VAL)` | Signed `int64_t` value for `PERFETTO_TE_COUNTER()`. |
| `PERFETTO_TE_DOUBLE_COUNTER(VAL)` | Floating-point `double` value for `PERFETTO_TE_COUNTER()`. |

### Tracks and nested tracks

- `PERFETTO_TE_REGISTERED_TRACK(&track)` uses a track registered via
  PerfettoTeNamedTrackRegister, PerfettoTeCounterTrackRegister, or
  PerfettoTeStateTrackRegister.
- `PERFETTO_TE_NAMED_TRACK(NAME, ID, PARENT_UUID)` emits an inline named slice
  track (`is_name_static` is `false`).
- `PERFETTO_TE_COUNTER_TRACK(NAME, PARENT_UUID)` emits an inline counter track
  with a default CounterDescriptor.
- `PERFETTO_TE_STATE_TRACK(NAME, PARENT_UUID)` emits an inline state track with
  a default StateDescriptor.
- `PERFETTO_TE_PROTO_TRACK(UUID, ...)` emits an inline custom track described
  with `PERFETTO_TE_PROTO_FIELD_*` fields of TrackDescriptor.
- `PERFETTO_TE_NESTED_TRACKS(...)` defines a hierarchy of
  `PERFETTO_TE_NESTED_TRACK_*` items from outermost parent to innermost target.
  Chains start at global root `uuid = 0`, so put `PROCESS`, `THREAD`, or
  `REGISTERED` first unless you want a global track shared across processes:
  - `PERFETTO_TE_NESTED_TRACK_PROCESS()` / `_THREAD()` roots the chain at the
    process or current thread (must come first).
  - `PERFETTO_TE_NESTED_TRACK_REGISTERED(&track)` inserts an existing registered
    track inside a nested chain.
  - `PERFETTO_TE_NESTED_TRACK_NAMED(NAME, ID)` adds a named track level.
  - `PERFETTO_TE_NESTED_TRACK_NAMED_ORDERED(NAME, ID, RANK, ORDERING)` adds a
    named level with `sibling_order_rank` and `PERFETTO_TE_HL_CHILD_ORDERING_*`
    (`UNKNOWN`, `LEXICOGRAPHIC`, `CHRONOLOGICAL`, `EXPLICIT`).
  - `PERFETTO_TE_NESTED_TRACK_NAMED_MERGED(NAME, ID, BEHAVIOR, KEY_STR, KEY_INT)`
    adds a named level with `PERFETTO_TE_HL_SIBLING_MERGE_BEHAVIOR_*`
    (`UNSPECIFIED`, `BY_TRACK_NAME`, `NONE`, `BY_SIBLING_MERGE_KEY`) and a merge
    key.
  - `PERFETTO_TE_NESTED_TRACK_COUNTER(NAME)` adds a nested counter track level.
    Put `PERFETTO_TE_NESTED_TRACK_PROCESS()` or `_THREAD()` before it so
    counters do not merge globally across processes.
  - `PERFETTO_TE_NESTED_TRACK_PROTO(ID, ...)` adds a nested track level
    described by arbitrary TrackDescriptor proto fields.

<!-- TODO(sashwinbalaji): add support for PERFETTO_TE_NESTED_TRACK_STATE(NAME) and PERFETTO_TE_NESTED_TRACK_NAMED_EX (combining ordering and merging) in te_macros.h. -->

### Flows, correlation, timestamps, control, and proto fields

| Macro | Details |
| --- | --- |
| `PERFETTO_TE_FLOW` | Takes `(flow)`. Starts or continues a causal flow (`struct PerfettoTeFlow`). |
| `PERFETTO_TE_TERMINATING_FLOW` | Takes `(flow)`. Terminates a causal flow so the ID can be reused. |
| `PERFETTO_TE_CORRELATION_ID` | Takes `(uint64_val)`. Sets `TrackEvent.correlation_id` (formatted as `tp:#<uint64>` in SQL). |
| `PERFETTO_TE_CORRELATION_ID_STR` | Takes `(cstr_val)`. Sets `TrackEvent.correlation_id_str`. |
| `PERFETTO_TE_TIMESTAMP` | Takes `(ts)`. Overrides event timestamp with `struct PerfettoTeTimestamp`. |
| `PERFETTO_TE_FLUSH()` | Flushes the current thread's shared memory chunks immediately. |
| `PERFETTO_TE_NO_INTERN()` | Emits the event name inline without inserting it into InternMap. |
| `PERFETTO_TE_DYNAMIC_CATEGORY_STRING` | Takes `(name)`. Supplies runtime category name for `PERFETTO_TE_DYNAMIC_CATEGORY`. |
| `PERFETTO_TE_PROTO_FIELDS(...)` | Appends typed TrackEvent fields using `PERFETTO_TE_PROTO_FIELD_CSTR`, `BYTES`, `VARINT`, `ZIGZAG`, `FIXED32`, `FIXED64`, `FLOAT`, `DOUBLE`, and `NESTED`. |

<!-- TODO(sashwinbalaji): add support for PERFETTO_TE_PROTO_FIELD_CSTR_INTERNED in te_macros.h (ABI enum PERFETTO_TE_HL_PROTO_TYPE_CSTR_INTERNED already exists). -->

### Experimental raw-proto emit ABI

Headers: `abi/track_event_abi.h`, `abi/track_event_hl_abi.h`. Language bindings
such as the Java SDK use these experimental (non-ABI-stable) entry points to
pass pre-serialized TrackEvent protobuf bytes directly into `libperfetto_c`.

| Symbol | Details |
| --- | --- |
| `PerfettoTeCategoryImplGetEventFormats(cat)` | Returns the active `PERFETTO_TE_EVENT_FORMAT_*` bitmask for `cat`, or `0` for disabled or `NULL` categories. |
| `PERFETTO_TE_HL_MAX_RAW_PROTO_EVENT_SIZE` | `1024u * 1024u` (1 MiB) cap on `raw_proto_fields_size + name_size`. |
| `PerfettoTeHlEmitWithFormatsImpl(...)` | Checked multi-format emit path that checks inputs and writes to active sessions with one shared timestamp. |
| `PerfettoTeHlEmitRawProtoImpl(...)` | Fast path for trusted raw-proto callers. Skips release validation and does not support custom timestamps, flushes, or dynamic categories. |

## {#tracks-flows-time} Track registration, flows, and timestamps

Header: `track_event.h`. Registered track functions take a params struct
initialized with `*ParamsDefault()` (zero-initialization matches defaults):

- `struct PerfettoTeTrackParams` (`PerfettoTeTrackParamsDefault()`) holds
  `is_name_static`, `description`, `sibling_order_rank`, `child_ordering`,
  `sibling_merge_behavior`, `sibling_merge_key_str`, and
  `sibling_merge_key_int`.
- `struct PerfettoTeNamedTrackParams` and `struct PerfettoTeStateTrackParams`
  embed `struct PerfettoTeTrackParams track`.
- `struct PerfettoTeCounterTrackParams` embeds `struct PerfettoTeTrackParams track`
  plus `type` (BuiltinCounterType), `categories` / `num_categories`, `unit`
  (CounterDescriptor_Unit), `unit_name`, `unit_multiplier`, `is_incremental`,
  and `y_axis_share_key`.

| Function | Signature |
| --- | --- |
| `PerfettoTeGlobalTrackUuid` / `ProcessTrackUuid` / `ThreadTrackUuid` | `uint64_t ...(void)` |
| `PerfettoTeNamedTrackUuid` | `uint64_t ...(const char* name, uint64_t id, uint64_t parent_uuid)` |
| `PerfettoTeCounterTrackUuid` / `StateTrackUuid` | `uint64_t ...(const char* name, uint64_t parent_uuid)` |
| `PerfettoTeNamedTrackRegister` | `void ...(struct PerfettoTeRegisteredTrack* t, const char* name, uint64_t id, uint64_t parent_uuid, struct PerfettoTeNamedTrackParams params)` |
| `PerfettoTeCounterTrackRegister` | `void ...(struct PerfettoTeRegisteredTrack* t, const char* name, uint64_t parent_uuid, struct PerfettoTeCounterTrackParams params)` |
| `PerfettoTeStateTrackRegister` | `void ...(struct PerfettoTeRegisteredTrack* t, const char* name, uint64_t parent_uuid, struct PerfettoTeStateTrackParams params)` |
| `PerfettoTeRegisteredTrackUnregister` | `void ...(struct PerfettoTeRegisteredTrack* t)` (frees descriptor buffer) |
| `PerfettoTeGlobalFlow` / `ProcessScopedFlow` | `struct PerfettoTeFlow ...(uint64_t id)` |
| `PerfettoTeNamedGlobalFlow` / `NamedProcessScopedFlow` | `struct PerfettoTeFlow ...(uint64_t id, const char* named_scope)` |
| `PerfettoTeGetTimestamp` | `struct PerfettoTeTimestamp PerfettoTeGetTimestamp(void)` |

Clock IDs in `enum PerfettoTeTimestampType`: `MONOTONIC` (3), `BOOT` (6),
`INCREMENTAL` (64), `ABSOLUTE` (65).

## {#data-source} Custom data source API

Headers: `data_source.h`, `abi/data_source_abi.h`. Declare a
`static struct PerfettoDs my_ds = PERFETTO_DS_INIT();`, fill out
`struct PerfettoDsParams params = PerfettoDsParamsDefault();`, and register with
`PerfettoDsRegister(&my_ds, "name", params)`.

| `PerfettoDsParams` field | Details (default `NULL` / `0` unless noted) |
| --- | --- |
| `on_setup_cb` | `void* (*)(ds, inst_id, ds_config, ds_config_size, user_arg, args)` |
| `on_start_cb` | `void (*)(ds, inst_id, user_arg, inst_ctx, args)` |
| `on_stop_cb` | `void (*)(ds, inst_id, user_arg, inst_ctx, args)` (call PerfettoDsOnStopArgsPostpone and PerfettoDsStopDone for async stop) |
| `on_destroy_cb` | `void (*)(ds, user_arg, inst_ctx)` (no `inst_id` parameter) |
| `on_flush_cb` | `void (*)(ds, inst_id, user_arg, inst_ctx, args)` (supports Postpone/FlushDone, GetReason, GetCloneTarget) |
| `will_clear_incremental_state_cb` | `void (*)(ds, inst_id, user_arg, inst_ctx, args)` |
| `on_create_tls_cb` / `on_delete_tls_cb` | Per-thread custom state accessed with PerfettoDsGetCustomTls |
| `on_create_incr_cb` / `on_delete_incr_cb` / `on_clear_incr_cb` | Per-thread incremental state accessed with PerfettoDsGetIncrementalState |
| `user_arg` | Opaque pointer passed to every callback |
| `buffer_exhausted_policy` | Default `DROP` (0). Also `STALL_AND_ABORT` (1) and `STALL_AND_DROP` (2). Set `buffer_exhausted_policy_configurable = true` to let DataSourceConfig override it. |
| `will_notify_on_stop` | Default `true`. Advertises NotifyDataSourceStopped ack support. |
| `protovm_program` / `protovm_program_size` | Optional ProtoVM bytecode attached to the descriptor. |

Tracing loop helpers: `PERFETTO_DS_TRACE(ds, ctx)`,
`PERFETTO_DS_TRACE_BREAK(ds, ctx)`, `PerfettoDsTracerPacketBegin`,
`PerfettoDsTracerPacketEnd`, `PerfettoDsTracerFlush`,
`PerfettoDsTracerGetDropCount`, `PerfettoDsImplGetInstanceLocked` /
`ReleaseInstanceLocked`, `PerfettoDsGetDefaultClockId`, and
`PerfettoDsGetTimestamp`.

## {#tracing-session} Tracing session API

Headers: `tracing_session.h`, `abi/tracing_session_abi.h`.

| Function | Signature |
| --- | --- |
| `PerfettoTracingSessionCreate` | `struct PerfettoTracingSessionImpl* ...(PerfettoBackendTypes backend)` |
| `PerfettoTracingSessionSetup` | `void ...(session, void* cfg_begin, size_t cfg_len)` |
| `PerfettoTracingSessionSetStopCb` | `void ...(session, PerfettoTracingSessionStopCb cb, void* user_arg)` |
| `PerfettoTracingSessionStartAsync` / `StartBlocking` | `void ...(session)` |
| `PerfettoTracingSessionStopAsync` / `StopBlocking` | `void ...(session)` |
| `PerfettoTracingSessionFlushAsync` | `void ...(session, uint32_t timeout_ms, PerfettoTracingSessionFlushCb cb, void* user_arg)` |
| `PerfettoTracingSessionFlushBlocking` | `bool ...(session, uint32_t timeout_ms)` |
| `PerfettoTracingSessionReadTraceBlocking` | `void ...(session, PerfettoTracingSessionReadCb cb, void* user_arg)` |
| `PerfettoTracingSessionDestroy` | `void ...(session)` |

<!-- TODO(sashwinbalaji): add support for streaming in-process traces directly to an OS file descriptor in tracing_session_abi.h. -->

## {#ll-api} Low-level TrackEvent API

Headers: `track_event.h`, `abi/track_event_ll_abi.h`.

- Iteration: PerfettoTeLlBeginSlowPath, PerfettoTeLlNext, PerfettoTeLlBreak,
  PerfettoTeLlDynCatEnabled.
- Packet writing: PerfettoTeLlPacketBegin, PerfettoTeLlPacketEnd,
  PerfettoTeLlFlushPacket, PerfettoTeLlWriteTimestamp.
- Interning: PerfettoTeLlTrackSeen, PerfettoTeLlIntern,
  PerfettoTeLlInternContextInit / StartIfNeeded / Destroy,
  PerfettoTeLlInternRegisteredCat, PerfettoTeLlInternEventName,
  PerfettoTeLlInternDbgArgName, PerfettoTeLlWriteRegisteredCat,
  PerfettoTeLlWriteDynamicCat, PerfettoTeLlWriteEventName,
  PerfettoTeLlWriteInternedEventName.

## {#protozero} ProtoZero C, heap buffer, and bundled .pzc.h headers

Utility headers include `abi/heap_buffer.h` (PerfettoHeapBufferCreate,
CopyInto, Destroy), `pb_msg.h`, `pb_msg_writer.h`, and `pb_decoder.h`
(PerfettoPbDecoderParseField). Other helpers include `pb_packed.h`,
`pb_utils.h`, `pb_macros.h`, `thread_utils.h` (PerfettoGetThreadId), `fnv1a.h`
(PerfettoFnv1a), and `compiler.h`.

There are 20 generated `.pzc.h` proto headers under
`include/perfetto/public/protos/`. Nineteen are in
`include/perfetto/public/protos/BUILD.gn` and embedded automatically in
amalgamated `perfetto_c.h` (`trace/clock_snapshot.pzc.h` is repo-only today):

- `common/`: `builtin_clock.pzc.h`, `data_source_descriptor.pzc.h`,
  `semantic_type.pzc.h`.
- `config/`: `data_source_config.pzc.h`, `trace_config.pzc.h`,
  `protovm/protovm_config.pzc.h`, `track_event/track_event_config.pzc.h`.
- `trace/`: `trace.pzc.h`, `trace_packet.pzc.h`, `test_event.pzc.h`,
  `trigger.pzc.h`, `interned_data/interned_data.pzc.h`,
  `profiling/inline_callstack.pzc.h`, plus repo-only `clock_snapshot.pzc.h`.
- `trace/track_event/`: `counter_descriptor.pzc.h`, `debug_annotation.pzc.h`,
  `state_descriptor.pzc.h`, `track_descriptor.pzc.h`, `track_dimension.pzc.h`,
  `track_event.pzc.h`.

<!-- TODO(sashwinbalaji): add trace/clock_snapshot.pzc.h to include/perfetto/public/protos/BUILD.gn so it is embedded in amalgamated perfetto_c.h. -->
