# How the tracing SDKs work

## {#producers-and-backends} Producers, backends, and shared memory

Every instrumented process runs as a Perfetto producer, writing protobuf
`TracePacket` messages into a shared memory buffer (SMB) without a per-event
syscall or IPC. A background thread commits completed chunks to the tracing
service, which copies them into central trace buffers.

For the full producer/service/consumer protocol and buffer lifecycle, see
[Service-based model](/docs/concepts/service-model.md),
[Buffers and dataflow](/docs/concepts/buffers.md), and
[API and ABI surfaces](/docs/design-docs/api-and-abi.md).

From an SDK caller's point of view, the two backends emit the same wire format
and differ only in where the tracing service lives:

- **In-process mode** runs the service on an internal thread in your process, so
  your app controls sessions and reads trace bytes without a daemon or extra OS
  permissions.
- **System mode** connects to `traced` over a write-only producer socket (or TCP
  plus named shmem on Windows). Producers cannot read back trace data from
  `traced`, keeping processes isolated from each other.

## {#protocol-evolution} Protocol evolution: tracing v2 and TraceBufferV3

The classic v1 shared memory protocol works well for processes with few threads.
Scaling it to processes like Android's `system_server` (200 to 1,000 threads) hit
four limits:

1. Each thread claims a 4 KiB chunk per data source instance and holds it until
   the chunk fills or the thread exits. With a 256 KiB SMB, 64 threads writing
   one event each can exhaust the buffer while most of it is still empty.
2. All data sources in a process share one SMB. When `TraceConfig` routes
   snapshots to separate central buffers, a thread dumping a large snapshot
   can still starve other threads.
3. Ring-buffer wraparound can drop an earlier packet that defined an interned
   string ID, forcing configs to guess a periodic `clear_period_ms` interval.
4. Protobuf submessages are length-prefixed, so packets spanning multiple chunks
   require post-facto patch requests over IPC once the final length is known.

Recent protocol work addresses these limits across three layers:

- Tracing v2 (`src/tracing/v2/`, enabled per data source with
  `experimental_tracing_v2`) replaces fixed 4 KiB per-thread chunks with a
  lock-free shared ring buffer of smaller reclaimable chunks (256 B default, up
  to 64 KiB).
  - `TraceWriterV2Impl` claims and publishes fragments lock-free, encodes nested
    messages as protobuf groups (`SGROUP`/`EGROUP`) to avoid IPC length patches,
    and marks dropped chunks with `kFlagDataLoss`.
  - See [RFC-0046: Tracing v2 shared ring buffer ABI](https://github.com/google/perfetto/discussions/7120)
    and [RFC-0014](https://github.com/google/perfetto/discussions/4508).
- TraceBufferV3 (`src/tracing/service/trace_buffer_v3.h`, enabled via
  `BufferConfig.buffer_type.v3`) packs packets into zstd-compressed bundles in
  `traced`'s central ring buffer, shrinking repeated strings across threads
  without per-thread interning. See
  [RFC-0050: TBv3](https://github.com/google/perfetto/discussions/7838).
- Java-side raw proto encoding (`experimental_raw_proto_events`, soon the default
  wire format) writes `TrackEvent` bytes into reusable non-movable byte arrays.
  It crosses JNI once per event via `@CriticalNative` and pairs naturally with
  TraceBufferV3 compression.

## {#fast-path} Why disabled trace points are nearly free

When no session enables a category, a trace point must do almost no work. In the
C SDK, `PERFETTO_TE(cat, ...)` expands to a ternary guarded by one relaxed
atomic load:

```c
PERFETTO_UNLIKELY(
    PERFETTO_ATOMIC_LOAD_EXPLICIT((cat).enabled, PERFETTO_MEMORY_ORDER_RELAXED))
    ? (PerfettoTeHlEmitImpl((cat).impl, ...), 0)
    : 0
```

When the category is off, the false branch skips argument evaluation completely.
Expressions inside `PERFETTO_TE` never run. On the native side, per-thread
`TracingTLS` allocates lazily on the first active event. `libperfetto_c` keeps
one cached root TLS pointer per thread instead of a 32-slot static TLS array.

## {#benchmarks} Benchmarks

Coming soon. We are still optimizing the C and Java SDK hot paths and will add
reproducible microbenchmark tables here once those numbers settle.

Android `TracePerfTest` runs compare the Java SDK against `atrace` on Pixel 8,
Pixel 9 Pro XL, and Pixel 10 Pro (67% to 75% lower latency). See
[Android Java tracing APIs compared](/docs/instrumentation/choosing-an-sdk.md#android-java-options).

<!-- TODO(sashwinbalaji): add verified C SDK vs C++ SDK (perfetto_benchmarks) and Java SDK (PerfettoTraceBenchmark) microbenchmark tables after hot-path optimizations land. -->

## {#c-sdk-layers} The three layers of the C SDK and ABI boundary

The C SDK splits header-only inline wrappers in `include/perfetto/public/*.h`
(compiled into the caller) from `PERFETTO_SDK_EXPORT` functions in
`include/perfetto/public/abi/*.h` (exported by `libperfetto_c`). Full C ABI
stability is targeted for the end of 27Q1.

```mermaid
flowchart TB
    Callers["App code / Rust SDK / Java JNI"]
    subgraph Headers["Header-only inline wrappers (include/perfetto/public/*.h)"]
      HL["High-level macros (te_macros.h, te_category_macros.h)"]
      LL["Low-level TrackEvent helpers (track_event.h)"]
      DS["Custom DataSource & ProtoZero C (data_source.h, pb_msg.h, *.pzc.h)"]
    end
    subgraph ABI["C ABI boundary (include/perfetto/public/abi/*.h -> libperfetto_c, stability targeted end of 27Q1)"]
      HLABI["PerfettoTeHlEmitImpl / PerfettoTeHlEmitRawProtoImpl"]
      LLABI["PerfettoTeLlImplBegin / Next / Intern"]
      DSABI["PerfettoDsImpl* / PerfettoProducer* / PerfettoTracingSession*"]
    end
    Callers --> HL & LL & DS
    HL --> HLABI
    LL --> LLABI
    DS --> DSABI
```

1. The high-level TrackEvent API (`te_macros.h`) is what most app code and
   language bindings call. It packs event parameters into stack structs and
   calls `PerfettoTeHlEmitImpl`. That function reads the clock once, scans extras
   once, emits track descriptors, and writes packets to matching sessions.
2. When you need custom interning or manual packet layout, use the low-level
   TrackEvent API (`PerfettoTeLl*`). It exposes the per-session iterator,
   `InternContext`, and raw ProtoZero C `TracePacket` writer.
3. Custom DataSource and ProtoZero C (`data_source.h`, `pb_msg.h`, `*.pzc.h`)
   expose data source lifecycle callbacks, thread-local and incremental state,
   and zero-allocation protobuf encoding and decoding.

## {#track-uuids} Track hierarchy and deterministic UUID derivation

Every track in Perfetto has a 64-bit UUID. Descriptors can be emitted from any
thread in any order. Therefore, the C, Java, and Rust SDKs derive child UUIDs
deterministically from the parent UUID and track identity with XOR and 64-bit
FNV-1a:

| Track type | UUID formula |
| --- | --- |
| Global root | `0` |
| Process track | Random 64-bit value generated at `PerfettoTeInit()` (`perfetto_te_process_track_uuid`) |
| Thread track | `process_uuid ^ (uint64_t)tid` |
| Named track | `parent_uuid ^ fnv1a(name) ^ id` |
| Counter track | `0xb1a4a67d7970839e ^ parent_uuid ^ fnv1a(name)` |
| State track | `0x9b6c5d2f1e3a47c8 ^ parent_uuid ^ fnv1a(name)` |
| Process-scoped flow | `flow_id ^ process_uuid` (`^ fnv1a(scope)` for named-scope flows) |

Each thread records already-described UUIDs in its incremental state. It emits a
`TrackDescriptor` once per sequence (or again after an incremental state
clear). If multiple track extras appear on one event in `PerfettoTeHlEmitImpl`,
the last track extra wins, and `PERFETTO_TE_PROTO_FIELDS` serialize last.

## {#category-defaults} Why C, Java, and Rust disable unmatched categories by default

The C++ SDK inherited Chromium's default where an empty `TrackEventConfig {}`
enables every category except `"slow"` and `"debug"`. Forgetting
`disabled_categories: "*"` often flooded traces with unrelated categories.

The C SDK (and Java and Rust) flips that default:

- Categories that do not match an explicit rule in `enabled_categories` or
  `enabled_tags` stay disabled.
- When `disabled_tags` is left empty, it defaults to `["slow", "debug"]` (per
  `track_event_config.proto`), so `enabled_categories: "*"` still keeps `"slow"`
  and `"debug"` categories off unless you enable those tags explicitly.
- Wildcard matching (`src/shared_lib/track_event/category_utils.cc`) finds the
  first `'*'` and compares only the prefix before it, ignoring anything after
  `'*'`. Trailing globs like `"net.*"` match `"net.http"`, whereas `"*net*"`
  matches everything like `"*"` and `"a.*.b"` behaves like `"a.*"`.

## {#java-internals} Inside the Java / Android SDK

The Java SDK (`src/android_sdk/`) builds four layers on top of `libperfetto_c`
for Android ART and host JVMs:

```mermaid
flowchart LR
    Java["Java / Kotlin caller"] --> Builder["PerfettoTrackEventBuilder (ThreadLocal pool, depth 2)"]
    Builder -- "disabled" --> NoOp["NO_OP_BUILDER singleton (0 alloc, ART inlined)"]
    Builder -- "enabled" --> Raw["PerfettoRawProtoEvent (NonMovableByteArrays, @CriticalNative)"]
    Raw --> CSDK["libperfetto_c (C ABI)"]
```

- When a category is disabled, `begin`, `instant`, `counter`, and `state`
  return a static `NO_OP_BUILDER` singleton. Every public setter on
  `PerfettoTrackEventBuilder` stays under ART's 32-dex-unit inlining limit so
  ART inlines disabled call chains with zero allocations.
- Active calls reuse a per-thread pool of up to 2 root builders, a 16-entry
  `RingBuffer` cache for recent track and arg names, and fixed-capacity pools
  for flows and fields. When objects are collected, `PerfettoNativeMemoryCleaner`
  (`SystemCleaner`) frees native handles.
- `PerfettoRawProtoEvent` (`experimental_raw_proto_events`) encodes TrackEvent
  bytes directly in Java:
  - Uses a 256 B initial buffer, retaining up to a 16 KiB non-movable array via
    `VMRuntime` on the Android bootclasspath (1 MiB max event, depth 64).
  - Non-movable buffers cross JNI once per event via `@CriticalNative` with zero
    array copy.
  - Strings use a Latin-1 fast path (`<= U+00FF` as single bytes, `> U+00FF`
    replaced with `'?'`, truncated at `'\0'`).
- One source tree compiles and jarjar-repackages into standalone
  (`dev.perfetto.sdk`), Android framework
  (`com.android.internal.dev.perfetto.sdk`), and libcore
  (`dalvik.system.dev.perfetto.sdk`):
  - `PerfettoNativeLibrary.isAvailable()` tracks only whether JNI natives bound
    successfully, not whether a backend was initialized.
  - If JNI fails to load, `register(...)`, `Category.register()`, `Session`,
    and `activateTrigger(...)` all no-op safely.
  - If JNI loads in framework or libcore builds but
    [`TracingPolicy`](https://github.com/google/perfetto/blob/main/src/android_sdk/java/main/dev/perfetto/sdk/TracingPolicy.java)
    denies system access, `register(false)` returns `false` while
    `libperfetto_c` stays uninitialized. Callers must skip `Category.register()`,
    `new Session(...)`, and `activateTrigger(...)` so they do not abort with
    `SIGILL` in `FailUninitialized()`.

## Further reading

- [API and ABI surfaces and stability](/docs/design-docs/api-and-abi.md)
- [Life of a tracing session](/docs/design-docs/life-of-a-tracing-session.md)
- [Trace Buffer V2](/docs/design-docs/trace-buffer.md)
